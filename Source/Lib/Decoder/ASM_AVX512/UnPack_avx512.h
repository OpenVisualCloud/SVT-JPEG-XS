/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __UNPACK_AVX512_H__
#define __UNPACK_AVX512_H__

#include "SvtJpegxsDec.h"
#include "BitstreamReader.h"
#include "UnPack_avx2.h" /* reader_short_t, shared with the AVX2 parser */

#ifdef __cplusplus
extern "C" {
#endif

void unpack_n_groups_avx512(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                            uint32_t safe_bytes);
void unpack_n_groups_nosign_avx512(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                                   uint32_t safe_bytes);

SvtJxsErrorType_t unpack_data_avx512(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                     uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                     int32_t* precinct_bits_left);
/* Needs GFNI, AVX512_VBMI, BMI2, and POPCNT on top of the AVX-512 tier, see host_has_gfni() and host_has_avx512_vbmi2(). */
SvtJxsErrorType_t unpack_data_avx512_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                          uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                          int32_t* precinct_bits_left);
/* Fused unpack + deadzone dequant + inv_sign for Fs == 0, Qpih == DEADZONE.
 * Needs GFNI, AVX512_VBMI, BMI2, and POPCNT on top of the AVX-512 tier. */
SvtJxsErrorType_t unpack_data_dequant_inv_sign_avx512_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                           uint8_t* gclis, uint32_t group_size, uint8_t gtli,
                                                           int32_t* precinct_bits_left);

/* Needs AVX512_VBMI and AVX512_VBMI2 on top of the AVX-512 tier, see host_has_avx512_vbmi2() */
uint32_t unpack_gclis_unary_run_avx512_vbmi2(const uint8_t* mem, uint32_t* bit_pos, uint32_t byte_limit, uint8_t* out,
                                             uint32_t count, int8_t gtli, int32_t* error);

/* unpack_sign_c with thirty-two coefficients per step. Needs BMI2 (PDEP) and POPCNT on top of the AVX-512
 * tier, as the dispatch checks. */
SvtJxsErrorType_t unpack_sign_avx512(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint32_t group_size,
                                     uint8_t leftover_signs_num, int32_t* precinct_bits_left);
SvtJxsErrorType_t unpack_sign_dequant_inv_sign_avx512(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                      uint32_t group_size, uint8_t gtli, uint8_t leftover_signs_num,
                                                      int32_t* precinct_bits_left);

void unpack_raw_gclis_bytes_avx512(const uint8_t* mem, uint8_t* gclis, uint32_t bytes);
void unpack_gclis_sig_scatter_avx512(uint8_t* gclis, const uint8_t* significances, uint32_t group_num, uint32_t src_bytes,
                                     uint8_t gtli);

#ifdef __cplusplus
}
#endif

#endif //__UNPACK_AVX512_H__
