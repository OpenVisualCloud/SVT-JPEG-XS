/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __ENCODER_DWT_AVX2_H__
#define __ENCODER_DWT_AVX2_H__

#include "Definitions.h"

#ifdef __cplusplus
extern "C" {
#endif

void dwt_horizontal_line_avx2(int32_t* out_lf, int32_t* out_hf, const int32_t* in, uint32_t len);
void dwt_horizontal_line_out16_both_avx2(uint16_t* out_lf, uint16_t* out_hf, const int32_t* in, uint32_t len, int32_t shift,
                                         int32_t offset);
void dwt_horizontal_line_out16_hf_avx2(int32_t* out_lf, uint16_t* out_hf, const int32_t* in, uint32_t len, int32_t shift,
                                       int32_t offset);

/*Optimization Vertical lines loops to AVX*/
void transform_vertical_loop_hf_line_0_avx2(uint32_t width, int32_t* out_hf, const int32_t* line_0, const int32_t* line_1);
void transform_vertical_loop_lf_line_0_avx2(uint32_t width, int32_t* out_lf, const int32_t* in_hf, const int32_t* line_0);
void transform_vertical_loop_lf_hf_line_0_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_0,
                                               const int32_t* line_1, const int32_t* line_2);
void transform_vertical_loop_lf_hf_line_x_prev_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_p6,
                                                    const int32_t* line_p5, const int32_t* line_p4, const int32_t* line_p3,
                                                    const int32_t* line_p2);
void transform_vertical_loop_lf_hf_hf_line_x_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* in_hf_prev,
                                                  const int32_t* line_0, const int32_t* line_1, const int32_t* line_2);
void transform_vertical_loop_lf_hf_hf_line_x_input_8bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                             const int32_t* in_hf_prev, const uint8_t* line_0,
                                                             const uint8_t* line_1, const uint8_t* line_2, uint8_t shift,
                                                             int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                              const int32_t* in_hf_prev, const uint16_t* line_0,
                                                              const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                              int32_t offset, uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                  const int32_t* in_hf_prev, const uint16_t* line_0,
                                                                  const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                                  int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                             const int32_t* in_hf_prev, const uint8_t* r0, const uint8_t* g0,
                                                             const uint8_t* b0, const uint8_t* r1, const uint8_t* g1,
                                                             const uint8_t* b1, const uint8_t* r2, const uint8_t* g2,
                                                             const uint8_t* b2, uint8_t shift, int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                const int32_t* in_hf_prev, const uint8_t* a0, const uint8_t* g0,
                                                                const uint8_t* a1, const uint8_t* g1, const uint8_t* a2,
                                                                const uint8_t* g2, uint8_t shift);
void transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                              const int32_t* in_hf_prev, const uint16_t* r0, const uint16_t* g0,
                                                              const uint16_t* b0, const uint16_t* r1, const uint16_t* g1,
                                                              const uint16_t* b1, const uint16_t* r2, const uint16_t* g2,
                                                              const uint16_t* b2, uint8_t shift, int32_t offset,
                                                              uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                 const int32_t* in_hf_prev, const uint16_t* a0,
                                                                 const uint16_t* g0, const uint16_t* a1, const uint16_t* g1,
                                                                 const uint16_t* a2, const uint16_t* g2, uint8_t shift,
                                                                 uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_last_even_avx2(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                          const int32_t* in_hf_prev, const int32_t* line_0,
                                                          const int32_t* line_1);
void transform_V1_Hx_precinct_recalc_HF_prev_avx2(uint32_t width, int32_t* out_tmp_line_HF_next, const int32_t* line_0,
                                                  const int32_t* line_1, const int32_t* line_2);

#ifdef __cplusplus
}
#endif

#endif /*__ENCODER_DWT_AVX2_H__*/
