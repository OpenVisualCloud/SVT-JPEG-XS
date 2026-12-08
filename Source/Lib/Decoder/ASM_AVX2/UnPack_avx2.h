/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __UNPACK_AVX2_H__
#define __UNPACK_AVX2_H__

#include "SvtJpegxsDec.h"
#include <immintrin.h>
#include "Codestream.h"
#include "BitstreamReader.h"
#include "UnpackShared.h"

#ifdef __cplusplus
extern "C" {
#endif

SvtJxsErrorType_t unpack_data_common(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                     uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                     int32_t* precinct_bits_left, unpack_groups_fn groups_sign, unpack_groups_fn groups_nosign);

void unpack_n_groups(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups, uint32_t safe_bytes);
void unpack_n_groups_nosign(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                            uint32_t safe_bytes);

SvtJxsErrorType_t unpack_data_avx2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis, uint32_t group_size,
                                   uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num, int32_t* precinct_bits_left);

/* Same as unpack_data_avx2 but spreads a group's planes with PEXT instead of a
 * nibble-split-and-movemask sequence and counts active groups with POPCNT. Needs
 * BMI2 and POPCNT on top of AVX2 - callers must check CPU_FLAGS_BMI2 and
 * CPU_FLAGS_POPCNT on the host before selecting this. */
void unpack_n_groups_bmi2(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                          uint32_t safe_bytes);
void unpack_n_groups_nosign_bmi2(uint8_t* gclis, uint8_t gtli, reader_short_t* r, uint16_t* buf, uint32_t n_groups,
                                 uint32_t safe_bytes);
SvtJxsErrorType_t unpack_data_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                        uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                        int32_t* precinct_bits_left);
SvtJxsErrorType_t unpack_data_dequant_inv_sign_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                         uint8_t* gclis, uint32_t group_size, uint8_t gtli,
                                                         int32_t* precinct_bits_left);
/* Four-group inverse bit-transpose using 256-bit VEX GFNI on top of AVX2+BMI2+POPCNT.
 * Callers must check host_has_gfni(), CPU_FLAGS_BMI2, and CPU_FLAGS_POPCNT. */
SvtJxsErrorType_t unpack_data_avx2_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint8_t* gclis,
                                        uint32_t group_size, uint8_t gtli, uint8_t sign_flag, uint8_t* leftover_signs_num,
                                        int32_t* precinct_bits_left);
SvtJxsErrorType_t unpack_data_dequant_inv_sign_avx2_gfni(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                         uint8_t* gclis, uint32_t group_size, uint8_t gtli,
                                                         int32_t* precinct_bits_left);

/* unpack_sign_c with thirty-two coefficients per step. Needs BMI2 (PDEP) and POPCNT on top of AVX2;
 * callers must check both on the host before selecting this. */
SvtJxsErrorType_t unpack_sign_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w, uint32_t group_size,
                                        uint8_t leftover_signs_num, int32_t* precinct_bits_left);
SvtJxsErrorType_t unpack_sign_dequant_inv_sign_avx2_bmi2(bitstream_reader_t* bitstream, uint16_t* buf, uint32_t w,
                                                         uint32_t group_size, uint8_t gtli, uint8_t leftover_signs_num,
                                                         int32_t* precinct_bits_left);
/* The run decoder of the AVX2 tier, and of the AVX-512 one on a host without AVX512_VBMI2. AVX2 only. */
uint32_t unpack_gclis_unary_run_avx2(const uint8_t* mem, uint32_t* bit_pos, uint32_t byte_limit, uint8_t* out, uint32_t count,
                                     int8_t gtli, int32_t* error);

void unpack_raw_gclis_bytes_avx2(const uint8_t* mem, uint8_t* gclis, uint32_t bytes);
void unpack_gclis_sig_scatter_avx2(uint8_t* gclis, const uint8_t* significances, uint32_t group_num, uint32_t src_bytes,
                                   uint8_t gtli);
#ifdef __cplusplus
}
#endif

#endif //__UNPACK_AVX2_H__
