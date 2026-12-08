/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __DWT_ENCODER_H__
#define __DWT_ENCODER_H__

#include <stdint.h>
#include "Pi.h"
#include "PiEnc.h"

#ifdef __cplusplus
extern "C" {
#endif

void dwt_horizontal_line_c(int32_t* out_lf, int32_t* out_hf, const int32_t* in, uint32_t len);
void dwt_horizontal_line_out16_both_c(uint16_t* out_lf_16, uint16_t* out_hf_16, const int32_t* in, uint32_t len, int32_t shift,
                                      int32_t offset);
void dwt_horizontal_line_out16_hf_c(int32_t* out_lf, uint16_t* out_hf_16, const int32_t* in, uint32_t len, int32_t shift,
                                    int32_t offset);

/*DWT transform_V0_H[1,2,3,4,5]() calculate precinct with 1 line.
* When (input_bit_depth == 0) do not convert input.
* buffer_tmp - Need size: (width *3/2)
*/
typedef void (*transform_V0_ptr_t)(const pi_component_t* const component, const pi_enc_component_t* const component_enc,
                                   const int32_t* buff_in, uint8_t input_bit_depth, picture_header_dynamic_t* picture_hdr,
                                   uint16_t* buffer_out_16bit, uint8_t param_out_Fq, uint32_t width, int32_t* buffer_tmp);

transform_V0_ptr_t transform_V0_get_function_ptr(uint8_t decom_h);

void transform_V0_H1(const pi_component_t* const component, const pi_enc_component_t* const component_enc, const int32_t* buff_in,
                     uint8_t input_bit_depth, picture_header_dynamic_t* picture_hdr, uint16_t* buffer_out_16bit,
                     uint8_t param_out_Fq, uint32_t width, int32_t* buffer_tmp);

void transform_V0_H2(const pi_component_t* const component, const pi_enc_component_t* const component_enc, const int32_t* buff_in,
                     uint8_t input_bit_depth, picture_header_dynamic_t* picture_hdr, uint16_t* buffer_out_16bit,
                     uint8_t param_out_Fq, uint32_t width, int32_t* buffer_tmp);

void transform_V0_H3(const pi_component_t* const component, const pi_enc_component_t* const component_enc, const int32_t* buff_in,
                     uint8_t input_bit_depth, picture_header_dynamic_t* picture_hdr, uint16_t* buffer_out_16bit,
                     uint8_t param_out_Fq, uint32_t width, int32_t* buffer_tmp);

void transform_V0_H4(const pi_component_t* const component, const pi_enc_component_t* const component_enc, const int32_t* buff_in,
                     uint8_t input_bit_depth, picture_header_dynamic_t* picture_hdr, uint16_t* buffer_out_16bit,
                     uint8_t param_out_Fq, uint32_t width, int32_t* buffer_tmp);

void transform_V0_H5(const pi_component_t* const component, const pi_enc_component_t* const component_enc, const int32_t* buff_in,
                     uint8_t input_bit_depth, picture_header_dynamic_t* picture_hdr, uint16_t* buffer_out_16bit,
                     uint8_t param_out_Fq, uint32_t width, int32_t* buffer_tmp);

void transform_V1_Hx_precinct_recalc_HF_prev_c(uint32_t width, int32_t* out_tmp_line_HF_next, const int32_t* line_0,
                                               const int32_t* line_1, const int32_t* line_2);

void transform_V1_Hx_precinct(const pi_component_t* const component, const pi_enc_component_t* const component_enc,
                              transform_V0_ptr_t transform_v0_hx, uint8_t decom_h, uint32_t line_idx, uint32_t width,
                              uint32_t height, const int32_t* line_0, const int32_t* line_1, const int32_t* line_2,
                              uint16_t* buffer_out_16bit, uint8_t param_out_Fq, int32_t* in_tmp_line_HF_prev,
                              int32_t* out_tmp_line_HF_next, int32_t* buffer_tmp);

void transform_V2_Hx_precinct_recalc_prec_0(uint32_t width, const int32_t* line_0, const int32_t* line_1, const int32_t* line_2,
                                            int32_t* buffer_next, int32_t* buffer_on_place, int32_t* buffer_tmp);

void transform_V2_Hx_precinct_recalc(const pi_component_t* const component, uint8_t decom_h, uint32_t line_idx, uint32_t width,
                                     uint32_t height, const int32_t* line_p6, const int32_t* line_p5, const int32_t* line_p4,
                                     const int32_t* line_p3, const int32_t* line_p2, const int32_t* line_p1,
                                     const int32_t* line_0, const int32_t* line_1, const int32_t* line_2, int32_t* buffer_next,
                                     int32_t* buffer_on_place, int32_t* buffer_tmp);

void transform_V2_Hx_precinct(const pi_component_t* const component, const pi_enc_component_t* const component_enc,
                              transform_V0_ptr_t transform_V0_Hn_sub_1, uint8_t decom_h, uint32_t line_idx, uint32_t width,
                              uint32_t height, const int32_t* line_2, const int32_t* line_3, const int32_t* line_4,
                              const int32_t* line_5, const int32_t* line_6, uint16_t* buffer_out_16bit, uint8_t param_out_Fq,
                              int32_t* buffer_prev, int32_t* buffer_next, int32_t* buffer_on_place, int32_t* buffer_tmp);
void transform_V2_Hx_precinct_input(const pi_component_t* const component, const pi_enc_component_t* const component_enc,
                                    transform_V0_ptr_t transform_V0_Hn_sub_1, uint8_t decom_h, uint32_t line_idx, uint32_t width,
                                    uint32_t height, const void* raw_2, const void* raw_3, const void* raw_4, const void* raw_5,
                                    const void* raw_6, uint8_t input_bit_depth, uint8_t shift_in, int32_t offset_in,
                                    uint8_t msb_aligned, uint16_t* buffer_out_16bit, uint8_t param_out_Fq, int32_t* buffer_prev,
                                    int32_t* buffer_next, int32_t* buffer_on_place, int32_t* buffer_tmp);
void transform_V2_Hx_precinct_input_rct8(const pi_component_t* const component, const pi_enc_component_t* const component_enc,
                                         transform_V0_ptr_t transform_V0_Hn_sub_1, uint8_t decom_h, uint32_t line_idx,
                                         uint32_t width, uint32_t height, uint32_t comp_id, const uint8_t* raw_r[5],
                                         const uint8_t* raw_g[5], const uint8_t* raw_b[5], uint8_t shift_in, int32_t offset_in,
                                         uint16_t* buffer_out_16bit, uint8_t param_out_Fq, int32_t* buffer_prev,
                                         int32_t* buffer_next, int32_t* buffer_on_place, int32_t* buffer_tmp);
void transform_V2_Hx_precinct_input_rct16(const pi_component_t* const component, const pi_enc_component_t* const component_enc,
                                          transform_V0_ptr_t transform_V0_Hn_sub_1, uint8_t decom_h, uint32_t line_idx,
                                          uint32_t width, uint32_t height, uint32_t comp_id, const uint16_t* raw_r[5],
                                          const uint16_t* raw_g[5], const uint16_t* raw_b[5], uint8_t shift_in, int32_t offset_in,
                                          uint8_t bit_depth, uint16_t* buffer_out_16bit, uint8_t param_out_Fq, int32_t* buffer_prev,
                                          int32_t* buffer_next, int32_t* buffer_on_place, int32_t* buffer_tmp);

/*Optimization Vertical lines loops to AVX*/
void transform_vertical_loop_hf_line_0_c(uint32_t width, int32_t* out_hf, const int32_t* line_0, const int32_t* line_1);
void transform_vertical_loop_lf_line_0_c(uint32_t width, int32_t* out_lf, const int32_t* in_hf, const int32_t* line_0);
void transform_vertical_loop_lf_hf_line_0_c(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_0,
                                            const int32_t* line_1, const int32_t* line_2);
void transform_vertical_loop_lf_hf_line_x_prev_c(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* line_p6,
                                                 const int32_t* line_p5, const int32_t* line_p4, const int32_t* line_p3,
                                                 const int32_t* line_p2);
void transform_vertical_loop_lf_hf_hf_line_x_c(uint32_t width, int32_t* out_lf, int32_t* out_hf, const int32_t* in_hf_prev,
                                               const int32_t* line_0, const int32_t* line_1, const int32_t* line_2);
void transform_vertical_loop_lf_hf_hf_line_x_input_8bit_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                          const int32_t* in_hf_prev, const uint8_t* line_0, const uint8_t* line_1,
                                                          const uint8_t* line_2, uint8_t shift, int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                           const int32_t* in_hf_prev, const uint16_t* line_0,
                                                           const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                           int32_t offset, uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                               const int32_t* in_hf_prev, const uint16_t* line_0,
                                                               const uint16_t* line_1, const uint16_t* line_2, uint8_t shift,
                                                               int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                          const int32_t* in_hf_prev, const uint8_t* r0, const uint8_t* g0,
                                                          const uint8_t* b0, const uint8_t* r1, const uint8_t* g1,
                                                          const uint8_t* b1, const uint8_t* r2, const uint8_t* g2,
                                                          const uint8_t* b2, uint8_t shift, int32_t offset);
void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                             const int32_t* in_hf_prev, const uint8_t* a0, const uint8_t* g0,
                                                             const uint8_t* a1, const uint8_t* g1, const uint8_t* a2,
                                                             const uint8_t* g2, uint8_t shift);
void transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                           const int32_t* in_hf_prev, const uint16_t* r0, const uint16_t* g0,
                                                           const uint16_t* b0, const uint16_t* r1, const uint16_t* g1,
                                                           const uint16_t* b1, const uint16_t* r2, const uint16_t* g2,
                                                           const uint16_t* b2, uint8_t shift, int32_t offset, uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                              const int32_t* in_hf_prev, const uint16_t* a0, const uint16_t* g0,
                                                              const uint16_t* a1, const uint16_t* g1, const uint16_t* a2,
                                                              const uint16_t* g2, uint8_t shift, uint8_t bit_depth);
void transform_vertical_loop_lf_hf_hf_line_last_even_c(uint32_t width, int32_t* out_lf, int32_t* out_hf,
                                                       const int32_t* in_hf_prev, const int32_t* line_0, const int32_t* line_1);

#ifdef __cplusplus
}
#endif

#endif /*__DWT_ENCODER_H__*/
