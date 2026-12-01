/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __ENCODER_NLT_AVX2_H__
#define __ENCODER_NLT_AVX2_H__

#include "Definitions.h"

#ifdef __cplusplus
extern "C" {
#endif

void image_shift_avx2(uint16_t* out_coeff_16bit, int32_t* in_coeff_32bit, uint32_t width, int32_t shift, int32_t offset);
void linear_input_scaling_line_8bit_avx2(const uint8_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset);
void linear_input_scaling_line_16bit_avx2(const uint16_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset,
                                          uint8_t bit_depth);
void linear_input_scaling_line_16bit_msb_avx2(const uint16_t* src, int32_t* dst, uint32_t w, uint8_t shift, int32_t offset,
                                              uint8_t bit_depth);
void linear_input_scaling_rct_8bit_avx2(const uint8_t* src0, const uint8_t* src1, const uint8_t* src2, int32_t* dst0,
                                        int32_t* dst1, int32_t* dst2, uint32_t width, uint8_t shift, int32_t offset);

#ifdef __cplusplus
}
#endif

#endif /*__ENCODER_NLT_AVX2_H__*/
