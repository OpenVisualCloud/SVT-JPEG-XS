/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __PACK_AVX2_H__
#define __PACK_AVX2_H__

#include "Definitions.h"
#include "BitstreamWriter.h"

#ifdef __cplusplus
extern "C" {
#endif

void pack_data_groups_avx2(bitstream_writer_t* bitstream, uint16_t* buf_16bit, uint8_t* gclis, uint32_t groups, uint8_t gtli,
                           uint8_t sign_flag);

/* Same as pack_data_groups_avx2 but packs a group's planes with PDEP instead of
 * a per-plane loop. Needs BMI2 on top of AVX2 - callers must check
 * CPU_FLAGS_BMI2 on the host before selecting this, since PDEP is microcoded
 * and slow on some older CPUs even though it is a single fast instruction on
 * most current ones. */
void pack_data_groups_avx2_bmi2(bitstream_writer_t* bitstream, uint16_t* buf_16bit, uint8_t* gclis, uint32_t groups,
                                uint8_t gtli, uint8_t sign_flag);

/* The bit transpose of four groups at once with GF2P8AFFINEQB (see Pack_avx2.c). Needs GFNI
 * and BMI2 on top of AVX2: callers must check host_has_gfni() and CPU_FLAGS_BMI2. */
void pack_data_groups_avx2_gfni(bitstream_writer_t* bitstream, uint16_t* buf_16bit, uint8_t* gclis, uint32_t groups, uint8_t gtli,
                                uint8_t sign_flag);
void pack_data_groups_deadzone_avx2_bmi2(bitstream_writer_t* bitstream, uint16_t* buf_16bit, uint8_t* gclis, uint32_t groups,
                                         uint8_t gtli);
void pack_data_groups_deadzone_avx2_gfni(bitstream_writer_t* bitstream, uint16_t* buf_16bit, uint8_t* gclis, uint32_t groups,
                                         uint8_t gtli);

void pack_data_single_group_avx2(bitstream_writer_t* bitstream, uint16_t* buf, uint8_t gcli, uint8_t gtli);
void pack_raw_gclis_bytes_avx2(const uint8_t* gclis, uint8_t* mem, uint32_t bytes);
void pack_significance_avx2(bitstream_writer_t* bitstream, uint8_t gtli, uint8_t* significance_data_max_ptr, uint32_t width);
void pack_bitplane_count_significance_avx2(bitstream_writer_t* bitstream, uint8_t* bitplane, uint32_t width, int8_t gtli,
                                           uint8_t* significance_data_max_ptr, int32_t group_size);
void pack_bitplane_count_no_significance_avx2(bitstream_writer_t* bitstream, uint8_t* bitplane, uint32_t width, int8_t gtli);
uint32_t pack_sign_avx2_bmi2(bitstream_writer_t* bitstream, uint16_t* buf_16bit, int32_t width, uint8_t* gclis,
                             int32_t group_size, uint8_t gtli);

#ifdef __cplusplus
}
#endif

#endif /*__PACK_AVX2_H__*/
