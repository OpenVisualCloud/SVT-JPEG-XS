/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "gtest/gtest.h"
#include "random.h"
#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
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
#include "encoder_dsp_rtcd.h"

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

TEST(svt_log2_32_c, matches_boundary_values) {
    EXPECT_EQ(svt_log2_32_fast(0u), 0u);
    EXPECT_EQ(log2_32_c(0u), 0u);
    EXPECT_EQ(svt_log2_32_fast(1u), 0u);
    EXPECT_EQ(log2_32_c(1u), 0u);
    for (uint32_t k = 1; k < 32; ++k) {
        const uint32_t pow2 = 1u << k;
        EXPECT_EQ(svt_log2_32_fast(pow2 - 1u), k - 1u) << "k=" << k;
        EXPECT_EQ(log2_32_c(pow2 - 1u), k - 1u) << "k=" << k;
        EXPECT_EQ(svt_log2_32_fast(pow2), k) << "k=" << k;
        EXPECT_EQ(log2_32_c(pow2), k) << "k=" << k;
        EXPECT_EQ(svt_log2_32_fast(pow2 | 1u), k) << "k=" << k;
        EXPECT_EQ(log2_32_c(pow2 | 1u), k) << "k=" << k;
    }
    EXPECT_EQ(svt_log2_32_fast(0xFFFFFFFFu), 31u);
    EXPECT_EQ(log2_32_c(0xFFFFFFFFu), 31u);
}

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

TEST(rct8_v2_vertical_dwt_c, matches_separate_rct_and_dwt) {
    svt_jxs_test_tool::SVTRandom rnd8(0, 255);
    svt_jxs_test_tool::SVTRandom rnd32(-200000, 200000);
    const uint32_t widths[] = {1, 2, 3, 15, 16, 17, 32, 33, 65};
    const uint32_t guard = 16;

    for (uint32_t w : widths) {
        std::vector<uint8_t> r0(w), g0(w), b0(w), r1(w), g1(w), b1(w), r2(w), g2(w), b2(w);
        std::vector<int32_t> prev(w);
        for (uint32_t i = 0; i < w; ++i) {
            r0[i] = static_cast<uint8_t>(rnd8.random());
            g0[i] = static_cast<uint8_t>(rnd8.random());
            b0[i] = static_cast<uint8_t>(rnd8.random());
            r1[i] = static_cast<uint8_t>(rnd8.random());
            g1[i] = static_cast<uint8_t>(rnd8.random());
            b1[i] = static_cast<uint8_t>(rnd8.random());
            r2[i] = static_cast<uint8_t>(rnd8.random());
            g2[i] = static_cast<uint8_t>(rnd8.random());
            b2[i] = static_cast<uint8_t>(rnd8.random());
            prev[i] = rnd32.random();
        }
        for (uint8_t shift : {uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(10), uint8_t(12)}) {
            const int32_t offset = 1 << (shift + 7);
            std::vector<int32_t> y0(w), u0(w), v0(w), y1(w), u1(w), v1(w), y2(w), u2(w), v2(w);
            linear_input_scaling_rct_8bit_c(r0.data(), g0.data(), b0.data(), y0.data(), u0.data(), v0.data(), w, shift, offset);
            linear_input_scaling_rct_8bit_c(r1.data(), g1.data(), b1.data(), y1.data(), u1.data(), v1.data(), w, shift, offset);
            linear_input_scaling_rct_8bit_c(r2.data(), g2.data(), b2.data(), y2.data(), u2.data(), v2.data(), w, shift, offset);

            std::vector<int32_t> r_lf(w + guard, 0x112233), r_hf(w + guard, 0x445566);
            std::vector<int32_t> c_lf(w + guard, 0x112233), c_hf(w + guard, 0x445566);
            transform_vertical_loop_lf_hf_hf_line_x_c(w, r_lf.data(), r_hf.data(), prev.data(), y0.data(), y1.data(), y2.data());
            transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_c(w,
                                                                 c_lf.data(),
                                                                 c_hf.data(),
                                                                 prev.data(),
                                                                 r0.data(),
                                                                 g0.data(),
                                                                 b0.data(),
                                                                 r1.data(),
                                                                 g1.data(),
                                                                 b1.data(),
                                                                 r2.data(),
                                                                 g2.data(),
                                                                 b2.data(),
                                                                 shift,
                                                                 offset);
            ASSERT_EQ(c_lf, r_lf) << "rct_y c lf w=" << w << " shift=" << (int)shift;
            ASSERT_EQ(c_hf, r_hf) << "rct_y c hf w=" << w << " shift=" << (int)shift;

            std::fill(r_lf.begin(), r_lf.end(), 0x112233);
            std::fill(r_hf.begin(), r_hf.end(), 0x445566);
            std::fill(c_lf.begin(), c_lf.end(), 0x112233);
            std::fill(c_hf.begin(), c_hf.end(), 0x445566);
            transform_vertical_loop_lf_hf_hf_line_x_c(w, r_lf.data(), r_hf.data(), prev.data(), u0.data(), u1.data(), u2.data());
            transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_c(w,
                                                                    c_lf.data(),
                                                                    c_hf.data(),
                                                                    prev.data(),
                                                                    b0.data(),
                                                                    g0.data(),
                                                                    b1.data(),
                                                                    g1.data(),
                                                                    b2.data(),
                                                                    g2.data(),
                                                                    shift);
            ASSERT_EQ(c_lf, r_lf) << "rct_diff c lf w=" << w << " shift=" << (int)shift;
            ASSERT_EQ(c_hf, r_hf) << "rct_diff c hf w=" << w << " shift=" << (int)shift;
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

    for (uint32_t w : widths) {
        std::vector<int32_t> hf_prev(w);
        for (uint32_t i = 0; i < w; ++i) {
            hf_prev[i] = static_cast<int32_t>(rnd.random()) - 32768;
        }

        /* 8-bit fused V2 vertical DWT + input scaling & RCT */
        for (uint32_t bw : {8u, 20u}) {
            const uint8_t shift = (uint8_t)(bw - 8);
            std::vector<uint8_t> l0(w), l1(w), l2(w);
            for (uint32_t i = 0; i < w; ++i) {
                l0[i] = static_cast<uint8_t>(rnd.random() & 0xFF);
                l1[i] = static_cast<uint8_t>(rnd.random() & 0xFF);
                l2[i] = static_cast<uint8_t>(rnd.random() & 0xFF);
            }
            for (int32_t offset : {-(1 << (bw - 1)), 1 << (bw - 1)}) {
                std::vector<int32_t> s0(w), s1(w), s2(w);
                linear_input_scaling_line_8bit_c(l0.data(), s0.data(), w, shift, offset);
                linear_input_scaling_line_8bit_c(l1.data(), s1.data(), w, shift, offset);
                linear_input_scaling_line_8bit_c(l2.data(), s2.data(), w, shift, offset);
                std::vector<int32_t> r_lf(w + guard, 0x112233), r_hf(w + guard, 0x445566);
                std::vector<int32_t> t_lf(w + guard, 0x112233), t_hf(w + guard, 0x445566);
                transform_vertical_loop_lf_hf_hf_line_x_c(
                    w, r_lf.data(), r_hf.data(), hf_prev.data(), s0.data(), s1.data(), s2.data());
                transform_vertical_loop_lf_hf_hf_line_x_input_8bit_avx512(
                    w, t_lf.data(), t_hf.data(), hf_prev.data(), l0.data(), l1.data(), l2.data(), shift, offset);
                ASSERT_EQ(t_lf, r_lf) << "8bit avx512 lf w=" << w << " bw=" << bw << " off=" << offset;
                ASSERT_EQ(t_hf, r_hf) << "8bit avx512 hf w=" << w << " bw=" << bw << " off=" << offset;

                std::vector<int32_t> r0 = s0, r1 = s1, r2 = s2;
                forward_rct_line(r0.data(), r1.data(), r2.data(), w);
                r0.insert(r0.end(), guard, 0x778899);
                r1.insert(r1.end(), guard, 0x778899);
                r2.insert(r2.end(), guard, 0x778899);
                std::vector<int32_t> rt0(w + guard, 0x778899), rt1(w + guard, 0x778899), rt2(w + guard, 0x778899);
                linear_input_scaling_rct_8bit_avx512(
                    l0.data(), l1.data(), l2.data(), rt0.data(), rt1.data(), rt2.data(), w, shift, offset);
                ASSERT_EQ(rt0, r0) << "rct avx512 0 w=" << w << " bw=" << bw << " off=" << offset;
                ASSERT_EQ(rt1, r1) << "rct avx512 1 w=" << w << " bw=" << bw << " off=" << offset;
                ASSERT_EQ(rt2, r2) << "rct avx512 2 w=" << w << " bw=" << bw << " off=" << offset;
            }
        }

        for (uint8_t depth : {uint8_t(10), uint8_t(12)}) {
            std::vector<uint16_t> l0(w), l1(w), l2(w);
            for (uint32_t i = 0; i < w; ++i) {
                l0[i] = static_cast<uint16_t>(rnd.random());
                l1[i] = static_cast<uint16_t>(rnd.random());
                l2[i] = static_cast<uint16_t>(rnd.random());
            }
            for (uint32_t bw : {uint32_t(depth), 20u}) {
                const uint8_t shift = (uint8_t)(bw - depth);
                for (int32_t offset : {-(1 << (bw - 1)), 1 << (bw - 1)}) {
                    std::vector<int32_t> s0(w), s1(w), s2(w);
                    linear_input_scaling_line_16bit_c(l0.data(), s0.data(), w, shift, offset, depth);
                    linear_input_scaling_line_16bit_c(l1.data(), s1.data(), w, shift, offset, depth);
                    linear_input_scaling_line_16bit_c(l2.data(), s2.data(), w, shift, offset, depth);
                    std::vector<int32_t> r_lf(w + guard, 0x112233), r_hf(w + guard, 0x445566);
                    std::vector<int32_t> t_lf(w + guard, 0x112233), t_hf(w + guard, 0x445566);
                    transform_vertical_loop_lf_hf_hf_line_x_c(
                        w, r_lf.data(), r_hf.data(), hf_prev.data(), s0.data(), s1.data(), s2.data());
                    transform_vertical_loop_lf_hf_hf_line_x_input_16bit_avx512(
                        w, t_lf.data(), t_hf.data(), hf_prev.data(), l0.data(), l1.data(), l2.data(), shift, offset, depth);
                    ASSERT_EQ(t_lf, r_lf) << "16bit avx512 lf w=" << w << " depth=" << (int)depth << " bw=" << bw;
                    ASSERT_EQ(t_hf, r_hf) << "16bit avx512 hf w=" << w << " depth=" << (int)depth << " bw=" << bw;
                }
            }
            for (uint32_t bw : {16u, 20u}) {
                const uint8_t shift_msb = (uint8_t)(bw - 16);
                for (int32_t offset : {-(1 << (bw - 1)), 1 << (bw - 1)}) {
                    std::vector<int32_t> s0(w), s1(w), s2(w);
                    linear_input_scaling_line_16bit_msb_c(l0.data(), s0.data(), w, shift_msb, offset, depth);
                    linear_input_scaling_line_16bit_msb_c(l1.data(), s1.data(), w, shift_msb, offset, depth);
                    linear_input_scaling_line_16bit_msb_c(l2.data(), s2.data(), w, shift_msb, offset, depth);
                    std::vector<int32_t> r_lf(w + guard, 0x112233), r_hf(w + guard, 0x445566);
                    std::vector<int32_t> t_lf(w + guard, 0x112233), t_hf(w + guard, 0x445566);
                    transform_vertical_loop_lf_hf_hf_line_x_c(
                        w, r_lf.data(), r_hf.data(), hf_prev.data(), s0.data(), s1.data(), s2.data());
                    transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_avx512(
                        w, t_lf.data(), t_hf.data(), hf_prev.data(), l0.data(), l1.data(), l2.data(), shift_msb, offset);
                    ASSERT_EQ(t_lf, r_lf) << "16bit_msb avx512 lf w=" << w << " depth=" << (int)depth << " bw=" << bw;
                    ASSERT_EQ(t_hf, r_hf) << "16bit_msb avx512 hf w=" << w << " depth=" << (int)depth << " bw=" << bw;
                }
            }
        }
    }
}

TEST(avx512_kernels, pack_sign_and_count_nonzero_deadzone) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    setup_encoder_rtcd_internal(CPU_FLAGS_ALL);
    svt_jxs_test_tool::SVTRandom rnd(0, 0xFFFF);
    const uint32_t widths[] = {0, 1, 2, 3, 4, 5, 15, 16, 31, 32, 33, 63, 64, 65, 255, 256, 257, 480, 960};

    for (uint32_t w : widths) {
        const uint32_t ng = (w + GROUP_SIZE - 1) / GROUP_SIZE;
        std::vector<uint16_t> coeffs(w);
        std::vector<uint8_t> gclis(ng, 0);
        for (int pat = 0; pat < 3; ++pat) {
            for (uint32_t i = 0; i < w; ++i) {
                if (pat == 0) {
                    coeffs[i] = 0;
                }
                else if (pat == 1) {
                    uint32_t r = static_cast<uint32_t>(rnd.random());
                    uint16_t mag = static_cast<uint16_t>((r & 0x7FFF) | 1u);
                    uint16_t sgn = (r & 0x8000) ? BITSTREAM_MASK_SIGN : 0;
                    coeffs[i] = static_cast<uint16_t>(mag | sgn);
                }
                else {
                    uint32_t r = static_cast<uint32_t>(rnd.random());
                    uint16_t mag = (r & 3) ? static_cast<uint16_t>(r & 0x7FFF) : 0;
                    uint16_t sgn = (mag && (r & 0x8000)) ? BITSTREAM_MASK_SIGN : 0;
                    coeffs[i] = static_cast<uint16_t>(mag | sgn);
                }
            }
            if (w > 0) {
                gc_precinct_stage_scalar_c(gclis.data(), coeffs.data(), GROUP_SIZE, w);
            }

            for (uint8_t gtli : {uint8_t(0), uint8_t(1), uint8_t(5), uint8_t(14), uint8_t(15)}) {
                const uint32_t ref_cnt = count_nonzero_coeffs_deadzone_c(coeffs.data(), w, gtli);
                const uint32_t tst_cnt = count_nonzero_coeffs_deadzone_avx512(coeffs.data(), w, gtli);
                ASSERT_EQ(tst_cnt, ref_cnt) << "count w=" << w << " pat=" << pat << " gtli=" << (int)gtli;

                if (w == 0) {
                    continue;
                }
                for (uint32_t pre_bits : {0u, 3u, 7u}) {
                    for (int sz_mode = 0; sz_mode < 3; ++sz_mode) {
                        const size_t guard_sz = 16;
                        const size_t buf_sz = (sz_mode == 0) ? (w / 8 + 64)
                                                             : (sz_mode == 1 ? ((w + 7) / 8 + 8) : ((w + 7) / 8 + 2));
                        std::vector<uint8_t> ref_buf(buf_sz + guard_sz, 0), tst_buf(buf_sz + guard_sz, 0);
                        std::fill(ref_buf.begin() + buf_sz, ref_buf.end(), 0xAA);
                        std::fill(tst_buf.begin() + buf_sz, tst_buf.end(), 0xAA);
                        bitstream_writer_t bw_ref, bw_tst;
                        bitstream_writer_init(&bw_ref, ref_buf.data(), buf_sz);
                        bitstream_writer_init(&bw_tst, tst_buf.data(), buf_sz);
                        if (pre_bits) {
                            write_N_bits(&bw_ref, 0x5, pre_bits);
                            write_N_bits(&bw_tst, 0x5, pre_bits);
                        }
                        const uint32_t ref_bits = pack_sign_c(&bw_ref, coeffs.data(), (int32_t)w, gclis.data(), GROUP_SIZE, gtli);
                        const uint32_t tst_bits = pack_sign_avx512(
                            &bw_tst, coeffs.data(), (int32_t)w, gclis.data(), GROUP_SIZE, gtli);
                        ASSERT_EQ(tst_bits, ref_bits) << "pack_sign w=" << w << " pat=" << pat << " gtli=" << (int)gtli;
                        expect_bitstream_eq(bw_tst, bw_ref);
                        ASSERT_EQ(0, memcmp(tst_buf.data() + buf_sz, ref_buf.data() + buf_sz, guard_sz))
                            << "guard overwrite w=" << w << " sz_mode=" << sz_mode;
                    }
                }
            }
        }
    }
}

TEST(avx512_kernels, idwt_horiz_lf32_hf16_vert_output) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-200000, 200000);
    svt_jxs_test_tool::SVTRandom rnd16(-2000, 2000);
    const uint32_t lens[] = {2, 3, 4, 15, 16, 17, 32, 33, 34, 35, 64, 65, 66, 97, 1920, 1922};
    const uint32_t guard = 16;

    for (uint32_t len : lens) {
        const uint32_t lf_len = (len + 1) / 2;
        const uint32_t hf_len = len / 2;
        std::vector<int32_t> lf_in(lf_len), hf0(len), hf1(len), out0(len);
        std::vector<int16_t> hf_in(hf_len);
        for (uint32_t i = 0; i < lf_len; ++i) {
            lf_in[i] = rnd.random();
        }
        for (uint32_t i = 0; i < hf_len; ++i) {
            hf_in[i] = static_cast<int16_t>(rnd16.random());
        }
        for (uint32_t i = 0; i < len; ++i) {
            hf0[i] = rnd.random();
            hf1[i] = rnd.random();
            out0[i] = rnd.random();
        }

        for (uint8_t shift : {uint8_t(0), uint8_t(1), uint8_t(4), uint8_t(8)}) {
            std::vector<int32_t> h_out(len);
            idwt_horizontal_line_lf32_hf16_c(lf_in.data(), hf_in.data(), h_out.data(), len, shift);

            for (uint32_t bw : {8u, 18u, 20u}) {
                std::vector<int32_t> r_out2(len + guard, 0x112233), t_out2(len + guard, 0x112233);
                std::vector<uint8_t> r_o8(len + guard, 0x5A), r_e8(len + guard, 0xA5);
                std::vector<uint8_t> t_o8(len + guard, 0x5A), t_e8(len + guard, 0xA5);
                idwt_vertical_line_output_8bit_c(
                    h_out.data(), hf0.data(), hf1.data(), out0.data(), r_out2.data(), r_o8.data(), r_e8.data(), len, bw, 8);
                idwt_horiz_lf32_hf16_vert_output_8bit_avx512(lf_in.data(),
                                                             hf_in.data(),
                                                             hf0.data(),
                                                             hf1.data(),
                                                             out0.data(),
                                                             t_out2.data(),
                                                             t_o8.data(),
                                                             t_e8.data(),
                                                             len,
                                                             shift,
                                                             bw,
                                                             8);
                ASSERT_EQ(t_out2, r_out2) << "8bit out2 len=" << len << " shift=" << (int)shift << " bw=" << bw;
                ASSERT_EQ(t_o8, r_o8) << "8bit odd len=" << len << " shift=" << (int)shift << " bw=" << bw;
                ASSERT_EQ(t_e8, r_e8) << "8bit even len=" << len << " shift=" << (int)shift << " bw=" << bw;
            }

            for (uint32_t depth : {10u, 12u, 14u, 16u}) {
                for (uint32_t bw : {depth, 20u}) {
                    for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                        std::vector<int32_t> r_out2(len + guard, 0x112233), t_out2(len + guard, 0x112233);
                        std::vector<uint16_t> r_o16(len + guard, 0x5A5A), r_e16(len + guard, 0xA5A5);
                        std::vector<uint16_t> t_o16(len + guard, 0x5A5A), t_e16(len + guard, 0xA5A5);
                        idwt_vertical_line_output_16bit_c(h_out.data(),
                                                          hf0.data(),
                                                          hf1.data(),
                                                          out0.data(),
                                                          r_out2.data(),
                                                          r_o16.data(),
                                                          r_e16.data(),
                                                          len,
                                                          bw,
                                                          depth,
                                                          msb);
                        idwt_horiz_lf32_hf16_vert_output_16bit_avx512(lf_in.data(),
                                                                      hf_in.data(),
                                                                      hf0.data(),
                                                                      hf1.data(),
                                                                      out0.data(),
                                                                      t_out2.data(),
                                                                      t_o16.data(),
                                                                      t_e16.data(),
                                                                      len,
                                                                      shift,
                                                                      bw,
                                                                      depth,
                                                                      msb);
                        ASSERT_EQ(t_out2, r_out2) << "16bit out2 len=" << len << " shift=" << (int)shift << " bw=" << bw
                                                  << " d=" << depth << " msb=" << (int)msb;
                        ASSERT_EQ(t_o16, r_o16) << "16bit odd len=" << len << " shift=" << (int)shift << " bw=" << bw
                                                << " d=" << depth << " msb=" << (int)msb;
                        ASSERT_EQ(t_e16, r_e16) << "16bit even len=" << len << " shift=" << (int)shift << " bw=" << bw
                                                << " d=" << depth << " msb=" << (int)msb;
                    }
                }
            }
        }
    }
}

TEST(avx512_kernels, idwt_horiz_lf32_hf16_vert_rct_output_8bit) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-200000, 200000);
    svt_jxs_test_tool::SVTRandom rnd16(-2000, 2000);
    const uint32_t lens[] = {2, 3, 4, 15, 16, 17, 32, 33, 34, 64, 65, 97, 1920, 1922};
    const uint32_t guard = 16;

    for (uint32_t len : lens) {
        const uint32_t lf_len = (len + 1) / 2;
        const uint32_t hf_len = len / 2;
        std::vector<int32_t> lf_in[3], hf0[3], hf1[3], out0[3], h_out[3];
        std::vector<int16_t> hf_in[3];
        for (int c = 0; c < 3; ++c) {
            lf_in[c].resize(lf_len);
            hf_in[c].resize(hf_len);
            hf0[c].resize(len);
            hf1[c].resize(len);
            out0[c].resize(len);
            h_out[c].resize(len);
            for (uint32_t i = 0; i < lf_len; ++i) {
                lf_in[c][i] = rnd.random();
            }
            for (uint32_t i = 0; i < hf_len; ++i) {
                hf_in[c][i] = static_cast<int16_t>(rnd16.random());
            }
            for (uint32_t i = 0; i < len; ++i) {
                hf0[c][i] = rnd.random();
                hf1[c][i] = rnd.random();
                out0[c][i] = rnd.random();
            }
        }

        for (uint32_t bw : {8u, 20u})
            for (uint8_t shift : {uint8_t(0), uint8_t(1), uint8_t(4), uint8_t(8)})
                for (int sparse_mode = 0; sparse_mode < 3; ++sparse_mode) {
                    const std::vector<int16_t> zero16(hf_len, 0);
                    const std::vector<int32_t> zero32(len, 0);
                    const int32_t* p_lf[3];
                    const int16_t* p_hf[3];
                    const int32_t* p_hf0[3];
                    const int32_t* p_hf1[3];
                    const int32_t* p_out0[3];
                    std::vector<int32_t> ref_out1[3], dummy3[3], r_out2[3], t_out2[3];
                    std::vector<uint8_t> r_o8[3], r_e8[3], t_o8[3], t_e8[3];
                    int32_t* pt_out2[3];
                    uint8_t *pt_o8[3], *pt_e8[3];
                    for (int c = 0; c < 3; ++c) {
                        const bool z_hhf = (sparse_mode == 1) || (sparse_mode == 2 && (c == 1 || c == 2));
                        const bool z_vhf = (sparse_mode == 1) || (sparse_mode == 2 && (c == 0 || c == 2));
                        const int16_t* ref_hhf = z_hhf ? zero16.data() : hf_in[c].data();
                        const int32_t* ref_vhf0 = z_vhf ? zero32.data() : hf0[c].data();
                        const int32_t* ref_vhf1 = z_vhf ? zero32.data() : hf1[c].data();
                        idwt_horizontal_line_lf32_hf16_c(lf_in[c].data(), ref_hhf, h_out[c].data(), len, shift);
                        p_lf[c] = lf_in[c].data();
                        p_hf[c] = z_hhf ? NULL : hf_in[c].data();
                        p_hf0[c] = z_vhf ? NULL : hf0[c].data();
                        p_hf1[c] = z_vhf ? NULL : hf1[c].data();
                        p_out0[c] = out0[c].data();
                        ref_out1[c].assign(len, 0);
                        dummy3[c].assign(len, 0);
                        r_out2[c].assign(len + guard, 0x112233);
                        t_out2[c].assign(len + guard, 0x112233);
                        r_o8[c].assign(len + guard, 0x5A);
                        r_e8[c].assign(len + guard, 0xA5);
                        t_o8[c].assign(len + guard, 0x5A);
                        t_e8[c].assign(len + guard, 0xA5);
                        int32_t* v_ptrs[4] = {out0[c].data(), ref_out1[c].data(), r_out2[c].data(), dummy3[c].data()};
                        idwt_vertical_line_c(h_out[c].data(), ref_vhf0, ref_vhf1, v_ptrs, len, 0, 0, 16);
                        pt_out2[c] = t_out2[c].data();
                        pt_o8[c] = t_o8[c].data();
                        pt_e8[c] = t_e8[c].data();
                    }
                    inverse_rct_output_8bit_line_c(ref_out1[0].data(),
                                                   ref_out1[1].data(),
                                                   ref_out1[2].data(),
                                                   bw,
                                                   8,
                                                   r_o8[0].data(),
                                                   r_o8[1].data(),
                                                   r_o8[2].data(),
                                                   len);
                    inverse_rct_output_8bit_line_c(r_out2[0].data(),
                                                   r_out2[1].data(),
                                                   r_out2[2].data(),
                                                   bw,
                                                   8,
                                                   r_e8[0].data(),
                                                   r_e8[1].data(),
                                                   r_e8[2].data(),
                                                   len);
                    idwt_horiz_lf32_hf16_vert_rct_output_8bit_avx512(
                        p_lf, p_hf, p_hf0, p_hf1, p_out0, pt_out2, pt_o8, pt_e8, len, shift, bw, 8);
                    for (int c = 0; c < 3; ++c) {
                        ASSERT_EQ(t_out2[c], r_out2[c])
                            << "rct8 out2 c=" << c << " len=" << len << " shift=" << (int)shift << " sp=" << sparse_mode;
                        ASSERT_EQ(t_o8[c], r_o8[c])
                            << "rct8 odd c=" << c << " len=" << len << " shift=" << (int)shift << " sp=" << sparse_mode;
                        ASSERT_EQ(t_e8[c], r_e8[c])
                            << "rct8 even c=" << c << " len=" << len << " shift=" << (int)shift << " sp=" << sparse_mode;
                    }
                }
    }
}

TEST(avx512_kernels, gc_histogram_16) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, TRUNCATION_MAX);
    const uint32_t widths[] = {0, 1, 7, 8, 9, 31, 32, 33, 63, 64, 65, 131};

    for (uint32_t w : widths) {
        for (int max_val : {0, 7, TRUNCATION_MAX}) {
            std::vector<uint8_t> data(w);
            for (uint32_t i = 0; i < w; ++i) {
                data[i] = max_val ? static_cast<uint8_t>(rnd.random() % (max_val + 1)) : 0;
            }
            uint16_t ref[TRUNCATION_MAX + 1];
            uint16_t tst[TRUNCATION_MAX + 1];
            memset(ref, 0xAA, sizeof(ref));
            memset(tst, 0x55, sizeof(tst));
            gc_histogram_16_c(data.data(), w, ref);
            gc_histogram_16_avx512(data.data(), w, tst);
            ASSERT_EQ(0, memcmp(tst, ref, sizeof(ref))) << "w=" << w << " max=" << max_val;
        }
    }
}

TEST(avx512_kernels, image_shift_lossless_and_lossy) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-32767, 32767);
    const uint32_t widths[] = {0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 67};
    const uint32_t guard = 16;
    const int32_t edge_vals[] = {0, -1, 1, -32767, 32767, -16384, 16384};

    for (uint32_t w : widths) {
        for (int32_t shift : {0, 1, 4, 8}) {
            const int32_t offset = shift ? (1 << (shift - 1)) : 0;
            const int32_t scale = shift ? (1 << (shift - 1)) : 1;
            const int32_t near_max = 32767 * (1 << shift) - offset;
            const int32_t lossy_edges[] = {
                0, -1, 1, -(offset > 1 ? offset - 1 : 1), offset > 1 ? offset - 1 : 1, -offset, offset, -near_max, near_max};
            std::vector<int32_t> in(w);
            for (uint32_t i = 0; i < w; ++i) {
                if (shift == 0) {
                    in[i] = (i < 7) ? edge_vals[i] : rnd.random();
                }
                else if (i < 9) {
                    in[i] = lossy_edges[i];
                }
                else {
                    in[i] = rnd.random() * scale;
                }
            }
            std::vector<uint16_t> ref(w + guard, 0xBEEF), tst(w + guard, 0xBEEF);
            image_shift_c(ref.data(), in.data(), w, shift, offset);
            image_shift_avx512(tst.data(), in.data(), w, shift, offset);
            ASSERT_EQ(tst, ref) << "w=" << w << " shift=" << shift;
        }
    }
}

TEST(avx512_kernels, idwt_horizontal_line_lf16_and_lf32) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd32(-200000, 200000);
    svt_jxs_test_tool::SVTRandom rnd16(-2000, 2000);
    const uint32_t lens[] = {2, 3, 4, 15, 16, 17, 18, 19, 32, 33, 34, 35, 64, 65, 97};
    const uint32_t guard = 16;

    for (uint32_t len : lens) {
        const uint32_t lf_len = (len + 1) / 2;
        const uint32_t hf_len = len / 2;
        std::vector<int16_t> lf16(lf_len), hf16(hf_len);
        std::vector<int32_t> lf32(lf_len);
        for (uint32_t i = 0; i < lf_len; ++i) {
            lf16[i] = static_cast<int16_t>(rnd16.random());
            lf32[i] = rnd32.random();
        }
        for (uint32_t i = 0; i < hf_len; ++i) {
            hf16[i] = static_cast<int16_t>(rnd16.random());
        }
        for (uint8_t shift : {uint8_t(0), uint8_t(1), uint8_t(4), uint8_t(8)}) {
            std::vector<int32_t> ref(len + guard, 0x112233), tst(len + guard, 0x112233);
            idwt_horizontal_line_lf16_hf16_c(lf16.data(), hf16.data(), ref.data(), len, shift);
            idwt_horizontal_line_lf16_hf16_avx512(lf16.data(), hf16.data(), tst.data(), len, shift);
            ASSERT_EQ(tst, ref) << "lf16 len=" << len << " shift=" << (int)shift;

            std::fill(ref.begin(), ref.end(), 0x112233);
            std::fill(tst.begin(), tst.end(), 0x112233);
            idwt_horizontal_line_lf32_hf16_c(lf32.data(), hf16.data(), ref.data(), len, shift);
            idwt_horizontal_line_lf32_hf16_avx512(lf32.data(), hf16.data(), tst.data(), len, shift);
            ASSERT_EQ(tst, ref) << "lf32 len=" << len << " shift=" << (int)shift;
        }
    }
}

TEST(avx512_kernels, rct8_v2_vertical_dwt) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd8(0, 255);
    svt_jxs_test_tool::SVTRandom rnd32(-200000, 200000);
    const uint32_t widths[] = {1, 2, 3, 15, 16, 17, 31, 32, 33, 63, 64, 65, 97, 1920, 1922};
    const uint32_t guard = 16;

    for (uint32_t w : widths) {
        std::vector<uint8_t> r0(w), g0(w), b0(w), r1(w), g1(w), b1(w), r2(w), g2(w), b2(w);
        std::vector<int32_t> prev(w);
        for (uint32_t i = 0; i < w; ++i) {
            r0[i] = static_cast<uint8_t>(rnd8.random());
            g0[i] = static_cast<uint8_t>(rnd8.random());
            b0[i] = static_cast<uint8_t>(rnd8.random());
            r1[i] = static_cast<uint8_t>(rnd8.random());
            g1[i] = static_cast<uint8_t>(rnd8.random());
            b1[i] = static_cast<uint8_t>(rnd8.random());
            r2[i] = static_cast<uint8_t>(rnd8.random());
            g2[i] = static_cast<uint8_t>(rnd8.random());
            b2[i] = static_cast<uint8_t>(rnd8.random());
            prev[i] = rnd32.random();
        }
        for (uint8_t shift : {uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(10), uint8_t(12)}) {
            const int32_t offset = 1 << (shift + 7);
            std::vector<int32_t> y0(w), u0(w), v0(w), y1(w), u1(w), v1(w), y2(w), u2(w), v2(w);
            linear_input_scaling_rct_8bit_c(r0.data(), g0.data(), b0.data(), y0.data(), u0.data(), v0.data(), w, shift, offset);
            linear_input_scaling_rct_8bit_c(r1.data(), g1.data(), b1.data(), y1.data(), u1.data(), v1.data(), w, shift, offset);
            linear_input_scaling_rct_8bit_c(r2.data(), g2.data(), b2.data(), y2.data(), u2.data(), v2.data(), w, shift, offset);

            std::vector<int32_t> r_lf(w + guard, 0x112233), r_hf(w + guard, 0x445566);
            std::vector<int32_t> t_lf(w + guard, 0x112233), t_hf(w + guard, 0x445566);
            transform_vertical_loop_lf_hf_hf_line_x_c(w, r_lf.data(), r_hf.data(), prev.data(), y0.data(), y1.data(), y2.data());
            transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_avx512(w,
                                                                      t_lf.data(),
                                                                      t_hf.data(),
                                                                      prev.data(),
                                                                      r0.data(),
                                                                      g0.data(),
                                                                      b0.data(),
                                                                      r1.data(),
                                                                      g1.data(),
                                                                      b1.data(),
                                                                      r2.data(),
                                                                      g2.data(),
                                                                      b2.data(),
                                                                      shift,
                                                                      offset);
            ASSERT_EQ(t_lf, r_lf) << "rct_y lf w=" << w << " shift=" << (int)shift;
            ASSERT_EQ(t_hf, r_hf) << "rct_y hf w=" << w << " shift=" << (int)shift;

            std::fill(r_lf.begin(), r_lf.end(), 0x112233);
            std::fill(r_hf.begin(), r_hf.end(), 0x445566);
            std::fill(t_lf.begin(), t_lf.end(), 0x112233);
            std::fill(t_hf.begin(), t_hf.end(), 0x445566);
            transform_vertical_loop_lf_hf_hf_line_x_c(w, r_lf.data(), r_hf.data(), prev.data(), u0.data(), u1.data(), u2.data());
            transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_avx512(w,
                                                                         t_lf.data(),
                                                                         t_hf.data(),
                                                                         prev.data(),
                                                                         b0.data(),
                                                                         g0.data(),
                                                                         b1.data(),
                                                                         g1.data(),
                                                                         b2.data(),
                                                                         g2.data(),
                                                                         shift);
            ASSERT_EQ(t_lf, r_lf) << "rct_diff lf w=" << w << " shift=" << (int)shift;
            ASSERT_EQ(t_hf, r_hf) << "rct_diff hf w=" << w << " shift=" << (int)shift;
        }
    }
}

TEST(avx512_kernels, idwt_null_hf_fast_paths) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-200000, 200000);
    svt_jxs_test_tool::SVTRandom rnd16(-2000, 2000);
    const uint32_t lens[] = {2, 3, 4, 7, 15, 16, 17, 18, 19, 31, 32, 33, 34, 35, 63, 64, 65, 97, 130};
    const uint32_t guard = 16;

    for (uint32_t len : lens) {
        const uint32_t lf_len = (len + 1) / 2;
        const uint32_t hf_len = len / 2;
        std::vector<int32_t> lf_in(lf_len), hf0(len), hf1(len), out0(len), zero32(len, 0);
        std::vector<int16_t> hf_in(hf_len), zero16(hf_len, 0);
        for (uint32_t i = 0; i < lf_len; ++i) {
            lf_in[i] = rnd.random();
        }
        for (uint32_t i = 0; i < hf_len; ++i) {
            hf_in[i] = static_cast<int16_t>(rnd16.random());
        }
        for (uint32_t i = 0; i < len; ++i) {
            hf0[i] = rnd.random();
            hf1[i] = rnd.random();
            out0[i] = rnd.random();
        }

        for (uint8_t shift : {uint8_t(0), uint8_t(1), uint8_t(4), uint8_t(8)}) {
            /* idwt_horizontal_line_lf16_hf16 NULL HF */
            std::vector<int16_t> lf16_in(lf_len);
            for (uint32_t i = 0; i < lf_len; ++i) {
                lf16_in[i] = static_cast<int16_t>(rnd16.random());
            }
            std::vector<int32_t> h16_ref(len + guard, 0x123456), h16_c(len + guard, 0x123456), h16_v(len + guard, 0x123456);
            idwt_horizontal_line_lf16_hf16_c(lf16_in.data(), hf_len ? zero16.data() : NULL, h16_ref.data(), len, shift);
            idwt_horizontal_line_lf16_hf16_c(lf16_in.data(), NULL, h16_c.data(), len, shift);
            idwt_horizontal_line_lf16_hf16_avx512(lf16_in.data(), NULL, h16_v.data(), len, shift);
            ASSERT_EQ(h16_c, h16_ref) << "h_lf16_c null len=" << len << " shift=" << (int)shift;
            ASSERT_EQ(h16_v, h16_ref) << "h_lf16_avx512 null len=" << len << " shift=" << (int)shift;

            /* idwt_horizontal_line_lf32_hf16 NULL HF */
            std::vector<int32_t> h_ref(len + guard, 0x123456), h_c(len + guard, 0x123456), h_v(len + guard, 0x123456);
            idwt_horizontal_line_lf32_hf16_c(lf_in.data(), hf_len ? zero16.data() : NULL, h_ref.data(), len, shift);
            idwt_horizontal_line_lf32_hf16_c(lf_in.data(), NULL, h_c.data(), len, shift);
            idwt_horizontal_line_lf32_hf16_avx512(lf_in.data(), NULL, h_v.data(), len, shift);
            ASSERT_EQ(h_c, h_ref) << "h_lf32_c null len=" << len << " shift=" << (int)shift;
            ASSERT_EQ(h_v, h_ref) << "h_lf32_avx512 null len=" << len << " shift=" << (int)shift;

            /* idwt_vertical_line NULL HF pair (interior precinct) */
            std::vector<int32_t> v_ref0(len + guard, 0x111), v_ref1(len + guard, 0x222), v_ref2(len + guard, 0x333);
            std::vector<int32_t> v_c0 = v_ref0, v_c1 = v_ref1, v_c2 = v_ref2;
            std::vector<int32_t> v_a0 = v_ref0, v_a1 = v_ref1, v_a2 = v_ref2;
            std::copy(out0.begin(), out0.end(), v_ref0.begin());
            std::copy(out0.begin(), out0.end(), v_c0.begin());
            std::copy(out0.begin(), out0.end(), v_a0.begin());
            int32_t* ref_o[4] = {v_ref0.data(), v_ref1.data(), v_ref2.data(), NULL};
            int32_t* c_o[4] = {v_c0.data(), v_c1.data(), v_c2.data(), NULL};
            int32_t* a_o[4] = {v_a0.data(), v_a1.data(), v_a2.data(), NULL};
            idwt_vertical_line_c(h_ref.data(), zero32.data(), zero32.data(), ref_o, len, 0, 0, 16);
            idwt_vertical_line_c(h_ref.data(), NULL, NULL, c_o, len, 0, 0, 16);
            idwt_vertical_line_avx512(h_ref.data(), NULL, NULL, a_o, len, 0, 0, 16);
            ASSERT_EQ(v_c1, v_ref1) << "vert_c null o1 len=" << len;
            ASSERT_EQ(v_c2, v_ref2) << "vert_c null o2 len=" << len;
            ASSERT_EQ(v_a1, v_ref1) << "vert_avx512 null o1 len=" << len;
            ASSERT_EQ(v_a2, v_ref2) << "vert_avx512 null o2 len=" << len;

            /* idwt_vertical_line_output_{8,16}bit NULL HF pair */
            for (uint32_t depth8 : {6u, 8u}) {
                for (uint32_t bw : {depth8, 20u}) {
                    std::vector<int32_t> r_o2(len + guard, 0x55), c_o2(len + guard, 0x55), a_o2(len + guard, 0x55);
                    std::vector<uint8_t> r_odd(len + guard, 0x5A), r_ev(len + guard, 0xA5);
                    std::vector<uint8_t> c_odd = r_odd, c_ev = r_ev, a_odd = r_odd, a_ev = r_ev;
                    idwt_vertical_line_output_8bit_c(h_ref.data(),
                                                     zero32.data(),
                                                     zero32.data(),
                                                     out0.data(),
                                                     r_o2.data(),
                                                     r_odd.data(),
                                                     r_ev.data(),
                                                     len,
                                                     bw,
                                                     depth8);
                    idwt_vertical_line_output_8bit_c(
                        h_ref.data(), NULL, NULL, out0.data(), c_o2.data(), c_odd.data(), c_ev.data(), len, bw, depth8);
                    idwt_vertical_line_output_8bit_avx512(
                        h_ref.data(), NULL, NULL, out0.data(), a_o2.data(), a_odd.data(), a_ev.data(), len, bw, depth8);
                    ASSERT_EQ(c_o2, r_o2);
                    ASSERT_EQ(c_odd, r_odd);
                    ASSERT_EQ(c_ev, r_ev);
                    ASSERT_EQ(a_o2, r_o2);
                    ASSERT_EQ(a_odd, r_odd);
                    ASSERT_EQ(a_ev, r_ev);
                }
            }
            for (uint32_t depth : {10u, 14u}) {
                for (uint32_t bw : {depth, 20u}) {
                    for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                        std::vector<int32_t> r_o2(len + guard, 0x55), c_o2(len + guard, 0x55), a_o2(len + guard, 0x55);
                        std::vector<uint16_t> r_odd(len + guard, 0x5A5A), r_ev(len + guard, 0xA5A5);
                        std::vector<uint16_t> c_odd = r_odd, c_ev = r_ev, a_odd = r_odd, a_ev = r_ev;
                        idwt_vertical_line_output_16bit_c(h_ref.data(),
                                                          zero32.data(),
                                                          zero32.data(),
                                                          out0.data(),
                                                          r_o2.data(),
                                                          r_odd.data(),
                                                          r_ev.data(),
                                                          len,
                                                          bw,
                                                          depth,
                                                          msb);
                        idwt_vertical_line_output_16bit_c(
                            h_ref.data(), NULL, NULL, out0.data(), c_o2.data(), c_odd.data(), c_ev.data(), len, bw, depth, msb);
                        idwt_vertical_line_output_16bit_avx512(
                            h_ref.data(), NULL, NULL, out0.data(), a_o2.data(), a_odd.data(), a_ev.data(), len, bw, depth, msb);
                        ASSERT_EQ(c_o2, r_o2);
                        ASSERT_EQ(c_odd, r_odd);
                        ASSERT_EQ(c_ev, r_ev);
                        ASSERT_EQ(a_o2, r_o2);
                        ASSERT_EQ(a_odd, r_odd);
                        ASSERT_EQ(a_ev, r_ev);
                    }
                }
            }

            /* Fused idwt_horiz_lf32_hf16_vert_output_{8,16}bit_avx512 all 4 (zero_hhf, zero_vhf) combos */
            for (int z_hhf = 0; z_hhf <= 1; ++z_hhf) {
                for (int z_vhf = 0; z_vhf <= 1; ++z_vhf) {
                    const int16_t* ref_hhf = z_hhf ? zero16.data() : hf_in.data();
                    const int16_t* tst_hhf = z_hhf ? NULL : hf_in.data();
                    const int32_t* ref_vhf0 = z_vhf ? zero32.data() : hf0.data();
                    const int32_t* ref_vhf1 = z_vhf ? zero32.data() : hf1.data();
                    const int32_t* tst_vhf0 = z_vhf ? NULL : hf0.data();
                    const int32_t* tst_vhf1 = z_vhf ? NULL : hf1.data();
                    std::vector<int32_t> h_tmp(len);
                    idwt_horizontal_line_lf32_hf16_c(lf_in.data(), ref_hhf, h_tmp.data(), len, shift);

                    for (uint32_t bw : {8u, 20u}) {
                        std::vector<int32_t> r_o2(len + guard, 0x55), t_o2(len + guard, 0x55);
                        std::vector<uint8_t> r_odd(len + guard, 0x5A), r_ev(len + guard, 0xA5);
                        std::vector<uint8_t> t_odd = r_odd, t_ev = r_ev;
                        idwt_vertical_line_output_8bit_c(
                            h_tmp.data(), ref_vhf0, ref_vhf1, out0.data(), r_o2.data(), r_odd.data(), r_ev.data(), len, bw, 8);
                        idwt_horiz_lf32_hf16_vert_output_8bit_avx512(lf_in.data(),
                                                                     tst_hhf,
                                                                     tst_vhf0,
                                                                     tst_vhf1,
                                                                     out0.data(),
                                                                     t_o2.data(),
                                                                     t_odd.data(),
                                                                     t_ev.data(),
                                                                     len,
                                                                     shift,
                                                                     bw,
                                                                     8);
                        ASSERT_EQ(t_o2, r_o2) << "fused8 o2 len=" << len << " z=" << z_hhf << z_vhf;
                        ASSERT_EQ(t_odd, r_odd) << "fused8 odd len=" << len << " z=" << z_hhf << z_vhf;
                        ASSERT_EQ(t_ev, r_ev) << "fused8 ev len=" << len << " z=" << z_hhf << z_vhf;
                    }
                    for (uint32_t depth : {10u, 14u}) {
                        for (uint8_t msb : {uint8_t(0), uint8_t(1)}) {
                            for (uint32_t bw : {depth, 20u}) {
                                std::vector<int32_t> r_o2(len + guard, 0x55), t_o2(len + guard, 0x55);
                                std::vector<uint16_t> r_odd(len + guard, 0x5A5A), r_ev(len + guard, 0xA5A5);
                                std::vector<uint16_t> t_odd = r_odd, t_ev = r_ev;
                                idwt_vertical_line_output_16bit_c(h_tmp.data(),
                                                                  ref_vhf0,
                                                                  ref_vhf1,
                                                                  out0.data(),
                                                                  r_o2.data(),
                                                                  r_odd.data(),
                                                                  r_ev.data(),
                                                                  len,
                                                                  bw,
                                                                  depth,
                                                                  msb);
                                idwt_horiz_lf32_hf16_vert_output_16bit_avx512(lf_in.data(),
                                                                              tst_hhf,
                                                                              tst_vhf0,
                                                                              tst_vhf1,
                                                                              out0.data(),
                                                                              t_o2.data(),
                                                                              t_odd.data(),
                                                                              t_ev.data(),
                                                                              len,
                                                                              shift,
                                                                              bw,
                                                                              depth,
                                                                              msb);
                                ASSERT_EQ(t_o2, r_o2) << "fused16 o2 len=" << len << " z=" << z_hhf << z_vhf;
                                ASSERT_EQ(t_odd, r_odd) << "fused16 odd len=" << len << " z=" << z_hhf << z_vhf;
                                ASSERT_EQ(t_ev, r_ev) << "fused16 ev len=" << len << " z=" << z_hhf << z_vhf;
                            }
                        }
                    }
                }
            }
        }
    }
}

TEST(avx512_kernels, dwt_horizontal_line_out16_both_and_hf) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    const uint32_t lens[] = {2, 3, 4, 15, 16, 17, 31, 32, 33, 34, 48, 63, 64, 65, 96, 120, 129, 240, 256};
    const std::pair<int32_t, int32_t> shift_offsets[] = {{8, 128}, {8, 0}, {0, 0}, {6, 32}, {4, 8}};
    const uint32_t guard = 16;

    for (auto so : shift_offsets) {
        const int32_t shift = so.first;
        const int32_t offset = so.second;
        const int32_t max_in = (shift == 0) ? 10000 : (16000 << (shift - 1));
        svt_jxs_test_tool::SVTRandom rnd_in(-max_in, max_in);
        svt_jxs_test_tool::SVTRandom rnd_small(-300, 300);
        for (int pass = 0; pass < 2; ++pass) {
            for (uint32_t len : lens) {
                std::vector<int32_t> in(len);
                for (uint32_t i = 0; i < len; ++i) {
                    in[i] = (pass == 0) ? rnd_in.random() : rnd_small.random();
                }
                const uint32_t lf_len = (len + 1) / 2;
                const uint32_t hf_len = len / 2;

                std::vector<uint16_t> ref_lf16(lf_len + guard, 0xA5A5), tst_lf16(lf_len + guard, 0xA5A5);
                std::vector<uint16_t> ref_hf16(hf_len + guard, 0x5A5A), tst_hf16(hf_len + guard, 0x5A5A);
                dwt_horizontal_line_out16_both_c(ref_lf16.data(), ref_hf16.data(), in.data(), len, shift, offset);
                dwt_horizontal_line_out16_both_avx512(tst_lf16.data(), tst_hf16.data(), in.data(), len, shift, offset);
                ASSERT_EQ(tst_lf16, ref_lf16) << "both lf len=" << len << " shift=" << shift << " off=" << offset;
                ASSERT_EQ(tst_hf16, ref_hf16) << "both hf len=" << len << " shift=" << shift << " off=" << offset;

                std::vector<int32_t> ref_lf32(lf_len + guard, 0x55AA55), tst_lf32(lf_len + guard, 0x55AA55);
                std::fill(ref_hf16.begin(), ref_hf16.end(), (uint16_t)0x5A5A);
                std::fill(tst_hf16.begin(), tst_hf16.end(), (uint16_t)0x5A5A);
                dwt_horizontal_line_out16_hf_c(ref_lf32.data(), ref_hf16.data(), in.data(), len, shift, offset);
                dwt_horizontal_line_out16_hf_avx512(tst_lf32.data(), tst_hf16.data(), in.data(), len, shift, offset);
                ASSERT_EQ(tst_lf32, ref_lf32) << "hf lf32 len=" << len << " shift=" << shift << " off=" << offset;
                ASSERT_EQ(tst_hf16, ref_hf16) << "hf hf16 len=" << len << " shift=" << shift << " off=" << offset;

                /* In-place aliasing check (out_lf == in), matching production Dwt.c usage. */
                std::vector<int32_t> ref_inplace = in, tst_inplace = in;
                std::fill(ref_hf16.begin(), ref_hf16.end(), (uint16_t)0x5A5A);
                std::fill(tst_hf16.begin(), tst_hf16.end(), (uint16_t)0x5A5A);
                dwt_horizontal_line_out16_hf_c(ref_inplace.data(), ref_hf16.data(), ref_inplace.data(), len, shift, offset);
                dwt_horizontal_line_out16_hf_avx512(tst_inplace.data(), tst_hf16.data(), tst_inplace.data(), len, shift, offset);
                ASSERT_EQ(tst_inplace, ref_inplace) << "hf inplace lf32 len=" << len << " shift=" << shift << " off=" << offset;
                ASSERT_EQ(tst_hf16, ref_hf16) << "hf inplace hf16 len=" << len << " shift=" << shift << " off=" << offset;
            }
        }
    }
}

TEST(avx512_kernels, transform_vertical_rct_16bit) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd16(0, 0xFFFF);
    svt_jxs_test_tool::SVTRandom rnd_prev(-200000, 200000);
    const uint32_t widths[] = {1, 7, 15, 16, 17, 31, 32, 33, 64, 129};
    const uint8_t depths[] = {9, 10, 12, 14};
    const uint8_t shifts[] = {0, 2, 8, 10, 11};
    const uint32_t guard = 16;

    for (uint8_t bd : depths) {
        for (uint8_t shift : shifts) {
            const int32_t offset = (int32_t)(1u << (bd + shift - 1));
            for (uint32_t w : widths) {
                std::vector<uint16_t> r0(w), g0(w), b0(w), r1(w), g1(w), b1(w), r2(w), g2(w), b2(w);
                std::vector<int32_t> prev(w);
                for (uint32_t i = 0; i < w; ++i) {
                    r0[i] = (uint16_t)rnd16.random();
                    g0[i] = (uint16_t)rnd16.random();
                    b0[i] = (uint16_t)rnd16.random();
                    r1[i] = (uint16_t)rnd16.random();
                    g1[i] = (uint16_t)rnd16.random();
                    b1[i] = (uint16_t)rnd16.random();
                    r2[i] = (uint16_t)rnd16.random();
                    g2[i] = (uint16_t)rnd16.random();
                    b2[i] = (uint16_t)rnd16.random();
                    prev[i] = rnd_prev.random();
                }
                std::vector<int32_t> r_lf(w + guard, 0x55), t_lf(w + guard, 0x55);
                std::vector<int32_t> r_hf(w + guard, 0xAA), t_hf(w + guard, 0xAA);
                transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_c(w, r_lf.data(), r_hf.data(), prev.data(), r0.data(),
                                                                      g0.data(), b0.data(), r1.data(), g1.data(), b1.data(),
                                                                      r2.data(), g2.data(), b2.data(), shift, offset, bd);
                transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_avx512(w, t_lf.data(), t_hf.data(), prev.data(), r0.data(),
                                                                           g0.data(), b0.data(), r1.data(), g1.data(), b1.data(),
                                                                           r2.data(), g2.data(), b2.data(), shift, offset, bd);
                ASSERT_EQ(t_lf, r_lf) << "rct_y16 lf w=" << w << " bd=" << (int)bd << " s=" << (int)shift;
                ASSERT_EQ(t_hf, r_hf) << "rct_y16 hf w=" << w << " bd=" << (int)bd << " s=" << (int)shift;

                std::fill(r_lf.begin(), r_lf.end(), 0x55);
                std::fill(t_lf.begin(), t_lf.end(), 0x55);
                std::fill(r_hf.begin(), r_hf.end(), 0xAA);
                std::fill(t_hf.begin(), t_hf.end(), 0xAA);
                transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_c(
                    w, r_lf.data(), r_hf.data(), prev.data(), b0.data(), g0.data(), b1.data(), g1.data(), b2.data(), g2.data(),
                    shift, bd);
                transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_avx512(
                    w, t_lf.data(), t_hf.data(), prev.data(), b0.data(), g0.data(), b1.data(), g1.data(), b2.data(), g2.data(),
                    shift, bd);
                ASSERT_EQ(t_lf, r_lf) << "rct_diff16 lf w=" << w << " bd=" << (int)bd << " s=" << (int)shift;
                ASSERT_EQ(t_hf, r_hf) << "rct_diff16 hf w=" << w << " bd=" << (int)bd << " s=" << (int)shift;
            }
        }
    }
}

TEST(avx512_kernels, gc_precinct_stage_scalar_sigflags) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    setup_encoder_rtcd_internal(CPU_FLAGS_ALL);
    svt_jxs_test_tool::SVTRandom rnd16(0, 0xFFFF);
    const uint32_t widths[] = {1, 3, 4, 5, 31, 32, 33, 63, 64, 65, 127, 128, 129, 191, 192, 193, 256, 480, 960};
    const uint32_t guard = 16;

    for (uint32_t w : widths) {
        std::vector<uint16_t> coeffs(w);
        for (uint32_t i = 0; i < w; ++i) {
            coeffs[i] = (i % 7 == 0) ? 0 : (uint16_t)rnd16.random();
        }
        const uint32_t gcli_w = (w + GROUP_SIZE - 1) / GROUP_SIZE;
        const uint32_t sig_w = (gcli_w + SIGNIFICANCE_GROUP_SIZE - 1) / SIGNIFICANCE_GROUP_SIZE;
        std::vector<uint8_t> ref_g(gcli_w + guard, 0x5A), tst_g(gcli_w + guard, 0x5A);
        std::vector<uint8_t> ref_s(sig_w + guard, 0xA5), tst_s(sig_w + guard, 0xA5);

        gc_precinct_stage_scalar_sigflags_c(ref_g.data(), ref_s.data(), coeffs.data(), w);
        gc_precinct_stage_scalar_sigflags_avx512(tst_g.data(), tst_s.data(), coeffs.data(), w);
        ASSERT_EQ(tst_g, ref_g) << "gcli w=" << w;
        ASSERT_EQ(tst_s, ref_s) << "sig w=" << w;
    }
}

TEST(avx512_kernels, idwt_horiz_lf32_hf16_vert_rct_output_16bit) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(-200000, 200000);
    svt_jxs_test_tool::SVTRandom rnd16(-2000, 2000);
    const uint32_t lens[] = {2, 3, 4, 15, 16, 17, 18, 31, 32, 33, 34, 64, 65, 129};
    const uint32_t guard = 16;

    for (uint32_t len : lens) {
        const uint32_t lf_len = (len + 1) / 2;
        const uint32_t hf_len = len / 2;
        std::vector<int32_t> lf_in[3], hf0[3], hf1[3], out0[3], h_out[3];
        std::vector<int16_t> hf_in[3];
        const std::vector<int16_t> zero16(hf_len, 0);
        const std::vector<int32_t> zero32(len, 0);
        for (int c = 0; c < 3; ++c) {
            lf_in[c].resize(lf_len);
            hf_in[c].resize(hf_len);
            hf0[c].resize(len);
            hf1[c].resize(len);
            out0[c].resize(len);
            h_out[c].resize(len);
            for (uint32_t i = 0; i < lf_len; ++i) {
                lf_in[c][i] = rnd.random();
            }
            for (uint32_t i = 0; i < hf_len; ++i) {
                hf_in[c][i] = static_cast<int16_t>(rnd16.random());
            }
            for (uint32_t i = 0; i < len; ++i) {
                hf0[c][i] = rnd.random();
                hf1[c][i] = rnd.random();
                out0[c][i] = rnd.random();
            }
        }

        for (uint32_t depth : {9u, 10u, 12u, 14u, 16u})
            for (uint32_t bw : {depth, 20u})
                for (uint8_t msb : {uint8_t(0), uint8_t(1)})
                    for (uint8_t shift : {uint8_t(0), uint8_t(1), uint8_t(2), uint8_t(8)})
                        for (int sparse_mode = 0; sparse_mode < 3; ++sparse_mode) {
                            const int32_t* p_lf[3];
                            const int16_t* p_hf[3];
                            const int32_t* p_hf0[3];
                            const int32_t* p_hf1[3];
                            const int32_t* p_out0[3];
                            std::vector<int32_t> ref_out1[3], dummy3[3], r_out2[3], t_out2[3];
                            std::vector<uint16_t> r_o16[3], r_e16[3], t_o16[3], t_e16[3];
                            int32_t* pt_out2[3];
                            uint16_t *pt_o16[3], *pt_e16[3];
                            for (int c = 0; c < 3; ++c) {
                                const bool z_hhf = (sparse_mode == 1) || (sparse_mode == 2 && (c == 0 || c == 2));
                                const bool z_vhf = (sparse_mode == 1) || (sparse_mode == 2 && (c == 1 || c == 2));
                                const int16_t* ref_hhf = z_hhf ? zero16.data() : hf_in[c].data();
                                const int32_t* ref_vhf0 = z_vhf ? zero32.data() : hf0[c].data();
                                const int32_t* ref_vhf1 = z_vhf ? zero32.data() : hf1[c].data();
                                idwt_horizontal_line_lf32_hf16_c(lf_in[c].data(), ref_hhf, h_out[c].data(), len, shift);
                                p_lf[c] = lf_in[c].data();
                                p_hf[c] = z_hhf ? NULL : hf_in[c].data();
                                p_hf0[c] = z_vhf ? NULL : hf0[c].data();
                                p_hf1[c] = z_vhf ? NULL : hf1[c].data();
                                p_out0[c] = out0[c].data();
                                ref_out1[c].assign(len, 0);
                                dummy3[c].assign(len, 0);
                                r_out2[c].assign(len + guard, 0x112233);
                                t_out2[c].assign(len + guard, 0x112233);
                                r_o16[c].assign(len + guard, 0x5A5A);
                                r_e16[c].assign(len + guard, 0xA5A5);
                                t_o16[c].assign(len + guard, 0x5A5A);
                                t_e16[c].assign(len + guard, 0xA5A5);
                                int32_t* v_ptrs[4] = {out0[c].data(), ref_out1[c].data(), r_out2[c].data(), dummy3[c].data()};
                                idwt_vertical_line_c(h_out[c].data(), ref_vhf0, ref_vhf1, v_ptrs, len, 0, 0, 16);
                                pt_out2[c] = t_out2[c].data();
                                pt_o16[c] = t_o16[c].data();
                                pt_e16[c] = t_e16[c].data();
                            }
                            inverse_rct_output_16bit_line_c(ref_out1[0].data(),
                                                            ref_out1[1].data(),
                                                            ref_out1[2].data(),
                                                            bw,
                                                            depth,
                                                            r_o16[0].data(),
                                                            r_o16[1].data(),
                                                            r_o16[2].data(),
                                                            len,
                                                            msb);
                            inverse_rct_output_16bit_line_c(r_out2[0].data(),
                                                            r_out2[1].data(),
                                                            r_out2[2].data(),
                                                            bw,
                                                            depth,
                                                            r_e16[0].data(),
                                                            r_e16[1].data(),
                                                            r_e16[2].data(),
                                                            len,
                                                            msb);
                            idwt_horiz_lf32_hf16_vert_rct_output_16bit_avx512(
                                p_lf, p_hf, p_hf0, p_hf1, p_out0, pt_out2, pt_o16, pt_e16, len, shift, bw, depth, msb);
                            for (int c = 0; c < 3; ++c) {
                                ASSERT_EQ(t_out2[c], r_out2[c])
                                    << "rct16 out2 c=" << c << " len=" << len << " d=" << depth << " msb=" << (int)msb
                                    << " s=" << (int)shift << " sp=" << sparse_mode;
                                ASSERT_EQ(t_o16[c], r_o16[c])
                                    << "rct16 odd c=" << c << " len=" << len << " d=" << depth << " msb=" << (int)msb
                                    << " s=" << (int)shift << " sp=" << sparse_mode;
                                ASSERT_EQ(t_e16[c], r_e16[c])
                                    << "rct16 even c=" << c << " len=" << len << " d=" << depth << " msb=" << (int)msb
                                    << " s=" << (int)shift << " sp=" << sparse_mode;
                            }
                        }
    }
}

TEST(avx512_kernels, unpack_sign_dequant_inv_sign) {
    if (!has_avx512_bmi2()) {
        GTEST_SKIP();
    }
    svt_jxs_test_tool::SVTRandom rnd(0, 0xFFFF);
    const uint32_t widths[] = {1, 3, 4, 15, 16, 17, 31, 32, 33, 63, 64, 65, 128, 257};
    const uint32_t guard = 16;

    std::vector<uint8_t> raw_bits(256);
    for (size_t i = 0; i < raw_bits.size(); ++i) {
        raw_bits[i] = static_cast<uint8_t>(rnd.random() & 0xFFu);
    }

    for (uint8_t gtli : {uint8_t(0), uint8_t(1), uint8_t(5), uint8_t(11), uint8_t(15)}) {
        for (uint32_t w : widths) {
            const uint32_t n_groups = (w + GROUP_SIZE - 1) / GROUP_SIZE;
            std::vector<uint8_t> gclis(n_groups, 15);
            for (uint8_t init_bits : {uint8_t(0), uint8_t(3), uint8_t(7)}) {
                for (uint8_t leftover : {uint8_t(0), uint8_t(1), uint8_t(3)}) {
                    std::vector<uint16_t> ref(w + guard, 0xBEEF), tst(w + guard, 0xBEEF);
                    const uint16_t clear_low = (gtli > 0) ? static_cast<uint16_t>(0xFFFFu << gtli) : 0xFFFFu;
                    uint32_t nz_count = 0;
                    for (uint32_t i = 0; i < w; ++i) {
                        uint16_t v = 0;
                        if ((rnd.random() & 3) != 0) {
                            v = static_cast<uint16_t>(rnd.random() & 0x7FFFu) & clear_low;
                        }
                        if (v) {
                            nz_count++;
                        }
                        ref[i] = tst[i] = v;
                    }
                    bitstream_reader_t bs_ref, bs_tst;
                    bitstream_reader_init(&bs_ref, raw_bits.data(), raw_bits.size());
                    bitstream_reader_init(&bs_tst, raw_bits.data(), raw_bits.size());
                    bs_ref.bits_used = init_bits;
                    bs_tst.bits_used = init_bits;
                    int32_t left_ref = 10000, left_tst = 10000;

                    SvtJxsErrorType_t e_ref = unpack_sign_c(&bs_ref, ref.data(), w, GROUP_SIZE, leftover, &left_ref);
                    ASSERT_EQ(e_ref, SvtJxsErrorNone);
                    dequant_c(ref.data(), w, gclis.data(), GROUP_SIZE, gtli, QUANT_TYPE_DEADZONE);
                    inv_sign_c(ref.data(), w);

                    SvtJxsErrorType_t e_tst =
                        unpack_sign_dequant_inv_sign_avx512(&bs_tst, tst.data(), w, GROUP_SIZE, gtli, leftover, &left_tst);
                    ASSERT_EQ(e_tst, SvtJxsErrorNone);
                    ASSERT_EQ(tst, ref) << "gtli=" << (int)gtli << " w=" << w << " ib=" << (int)init_bits
                                        << " lo=" << (int)leftover;
                    ASSERT_EQ(bs_tst.offset, bs_ref.offset);
                    ASSERT_EQ(bs_tst.bits_used, bs_ref.bits_used);
                    ASSERT_EQ(left_tst, left_ref);

                    if (nz_count > 0) {
                        bitstream_reader_t bs_short;
                        bitstream_reader_init(&bs_short, raw_bits.data(), raw_bits.size());
                        bs_short.bits_used = init_bits;
                        int32_t left_short = static_cast<int32_t>(nz_count) - 1;
                        std::vector<uint16_t> tmp(w + guard, 0xBEEF);
                        for (uint32_t i = 0; i < w; ++i) {
                            tmp[i] = (ref[i] != 0) ? 0x0100u : 0u;
                        }
                        SvtJxsErrorType_t e_short = unpack_sign_dequant_inv_sign_avx512(
                            &bs_short, tmp.data(), w, GROUP_SIZE, gtli, leftover, &left_short);
                        ASSERT_EQ(e_short, SvtJxsErrorDecoderInvalidBitstream);
                    }
                }
            }
        }
    }
}

#endif /* ARCH_X86_64 */
