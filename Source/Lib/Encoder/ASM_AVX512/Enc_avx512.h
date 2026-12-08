/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef _ENCODER_AVX512_H_
#define _ENCODER_AVX512_H_

#include "Definitions.h"
#include "SvtType.h"

#ifdef __cplusplus
extern "C" {
#endif

void dwt_horizontal_line_avx512(int32_t* out_lf, int32_t* out_hf, const int32_t* in, uint32_t len);
void dwt_horizontal_line_out16_both_avx512(uint16_t* out_lf_16, uint16_t* out_hf_16, const int32_t* in, uint32_t len,
                                           int32_t shift, int32_t offset);
void dwt_horizontal_line_out16_hf_avx512(int32_t* out_lf, uint16_t* out_hf_16, const int32_t* in, uint32_t len, int32_t shift,
                                         int32_t offset);
void linear_input_scaling_line_8bit_avx512(const uint8_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset);
void linear_input_scaling_line_16bit_avx512(const uint16_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset,
                                            uint8_t bit_depth);
void linear_input_scaling_line_16bit_msb_avx512(const uint16_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset,
                                                uint8_t bit_depth);
void image_shift_avx512(uint16_t* out_coeff_16bit, int32_t* in_coeff_32bit, uint32_t width, int32_t shift, int32_t offset);

/*Optimization Vertical lines loops to AVX*/
void transform_vertical_loop_hf_line_0_avx512(uint32_t width, int32_t* out_hf, const int32_t* line_0, const int32_t* line_1);
void transform_vertical_loop_lf_line_0_avx512(uint32_t width, int32_t* out_lf, const int32_t* in_hf, const int32_t* line_0);
void transform_vertical_loop_lf_hf_line_0_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_0,
                                                 const int32_t* line_1, const int32_t* line_2);
void transform_vertical_loop_lf_hf_line_x_prev_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_p6,
                                                      const int32_t* line_p5, const int32_t* line_p4, const int32_t* line_p3,
                                                      const int32_t* line_p2);
void transform_vertical_loop_lf_hf_hf_line_x_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* in_hf_prev,
                                                    const int32_t* line_0, const int32_t* line_1, const int32_t* line_2);
void transform_vertical_loop_lf_hf_hf_line_x_input_8bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                               const int32_t* in_hf_prev, const uint8_t* line_0,
                                                               const uint8_t* line_1, const uint8_t* line_2, uint8_t shift,
                                                               int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                const int32_t* in_hf_prev, const uint16_t* line_0,
                                                                const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                                int32_t offset, uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                    const int32_t* in_hf_prev, const uint16_t* line_0,
                                                                    const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                                    int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                               const int32_t* in_hf_prev, const uint8_t* r0, const uint8_t* g0,
                                                               const uint8_t* b0, const uint8_t* r1, const uint8_t* g1,
                                                               const uint8_t* b1, const uint8_t* r2, const uint8_t* g2,
                                                               const uint8_t* b2, uint8_t shift, int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                  const int32_t* in_hf_prev, const uint8_t* a0, const uint8_t* g0,
                                                                  const uint8_t* a1, const uint8_t* g1, const uint8_t* a2,
                                                                  const uint8_t* g2, uint8_t shift);
void transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                const int32_t* in_hf_prev, const uint16_t* r0, const uint16_t* g0,
                                                                const uint16_t* b0, const uint16_t* r1, const uint16_t* g1,
                                                                const uint16_t* b1, const uint16_t* r2, const uint16_t* g2,
                                                                const uint16_t* b2, uint8_t shift, int32_t offset,
                                                                uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                                   const int32_t* in_hf_prev, const uint16_t* a0,
                                                                   const uint16_t* g0, const uint16_t* a1, const uint16_t* g1,
                                                                   const uint16_t* a2, const uint16_t* g2, uint8_t shift,
                                                                   uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_last_even_avx512(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                            const int32_t* in_hf_prev, const int32_t* line_0,
                                                            const int32_t* line_1);
void transform_V1_Hx_precinct_recalc_HF_prev_avx512(uint32_t width, int32_t* out_tmp_line_HF_next, const int32_t* line_0,
                                                    const int32_t* line_1, const int32_t* line_2);
void convert_packed_to_planar_rgb_8bit_avx512(const void* in_rgb, void* out_comp1, void* out_comp2, void* out_comp3,
                                              uint32_t line_width);
void convert_packed_to_planar_rgb_16bit_avx512(const void* in_rgb, void* out_comp1, void* out_comp2, void* out_comp3,
                                               uint32_t line_width);

void gc_histogram_16_avx512(const uint8_t* data, uint32_t width, uint16_t* hist);

void gc_precinct_stage_scalar_avx512(uint8_t* gcli_data_ptr, uint16_t* coeff_data_ptr_16bit, uint32_t group_size, uint32_t width);
void gc_precinct_sigflags_max_avx512(uint8_t* significance_data_max_ptr, uint8_t* gcli_data_ptr, uint32_t group_sign_size,
                                     uint32_t gcli_width);
void gc_precinct_stage_scalar_sigflags_avx512(uint8_t* gcli_data_ptr, uint8_t* significance_data_max_ptr,
                                              uint16_t* coeff_data_ptr_16bit, uint32_t width);
void forward_rct_line_avx512(int32_t* comp0, int32_t* comp1, int32_t* comp2, uint32_t width);
void linear_input_scaling_rct_8bit_avx512(const uint8_t* src0, const uint8_t* src1, const uint8_t* src2, int32_t* dst0,
                                          int32_t* dst1, int32_t* dst2, uint32_t width, uint8_t shift, int32_t offset);
void gc_lossless_stats_gtli0_avx512(const uint8_t* data, uint32_t width, uint32_t* out_sum, uint16_t* out_zero);
void rc_lut_derive_avx512(uint16_t* gc_hist, uint32_t* no_sign_tbl, uint32_t* sign_tbl, uint16_t* sig_hist);
uint32_t count_nonzero_coeffs_deadzone_avx512(const uint16_t* coeffs, uint32_t width, uint8_t gtli);
#ifdef __cplusplus
}
#endif

#endif /*_ENCODER_AVX512_H_*/
