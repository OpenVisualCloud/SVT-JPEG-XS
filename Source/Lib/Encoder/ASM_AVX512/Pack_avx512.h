/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __PACK_AVX512_H__
#define __PACK_AVX512_H__
#include "BitstreamWriter.h"
#include "Codestream.h"

#ifdef __cplusplus
extern "C" {
#endif

void pack_data_single_group_avx512(bitstream_writer_t *bitstream, uint16_t *buf, uint8_t gcli, uint8_t gtli);
void pack_raw_gclis_bytes_avx512(const uint8_t *gclis, uint8_t *mem, uint32_t bytes);
void pack_significance_avx512(bitstream_writer_t *bitstream, uint8_t gtli, uint8_t *significance_data_max_ptr, uint32_t width);
void pack_bitplane_count_significance_avx512(bitstream_writer_t *bitstream, uint8_t *bitplane, uint32_t width, int8_t gtli,
                                             uint8_t *significance_data_max_ptr, int32_t group_size);
void pack_bitplane_count_no_significance_avx512(bitstream_writer_t *bitstream, uint8_t *bitplane, uint32_t width, int8_t gtli);
uint32_t pack_sign_avx512(bitstream_writer_t *bitstream, uint16_t *buf_16bit, int32_t width, uint8_t *gclis, int32_t group_size,
                          uint8_t gtli);
void pack_data_groups_avx512_gfni(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis, uint32_t groups,
                                  uint8_t gtli, uint8_t sign_flag);
void pack_data_groups_avx512(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis, uint32_t groups, uint8_t gtli,
                             uint8_t sign_flag);
void pack_data_groups_deadzone_avx512_gfni(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis, uint32_t groups,
                                           uint8_t gtli);
void pack_data_groups_deadzone_avx512(bitstream_writer_t *bitstream, uint16_t *buf_16bit, uint8_t *gclis, uint32_t groups,
                                      uint8_t gtli);
uint32_t rate_control_calc_vpred_cost_nosigf_avx512(uint32_t gcli_width, uint8_t *gcli_data_top_ptr, uint8_t *gcli_data_ptr,
                                                    uint8_t *vpred_bits_pack, uint8_t gtli, uint8_t gtli_max);
void rate_control_calc_vpred_cost_sigf_nosigf_avx512(uint32_t significance_width, uint32_t gcli_width, uint8_t hdr_Rm,
                                                     uint32_t significance_group_size, uint8_t *gcli_data_top_ptr,
                                                     uint8_t *gcli_data_ptr, uint8_t *vpred_bits_pack,
                                                     uint8_t *vpred_significance, uint8_t gtli, uint8_t gtli_max,
                                                     uint32_t *pack_size_gcli_sigf_reduction, uint32_t *pack_size_gcli_no_sigf);
#ifdef __cplusplus
}
#endif

#endif /*__PACK_AVX512_H__*/
