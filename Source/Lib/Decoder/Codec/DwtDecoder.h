/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef __DWT_DECODER_H__
#define __DWT_DECODER_H__
#include <stddef.h>
#include <stdint.h>
#include "Pi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct transform_lines {
    //buffer_out indexing [line_start .. line_stop]
    uint32_t line_start;
    uint32_t line_stop;
    int32_t offset;
    int32_t* buffer_out[8];
} transform_lines_t;

typedef struct idwt_output_cfg {
    void* out_buf;
    uint32_t stride;
    uint32_t first_line;
    uint32_t bw;
    uint8_t bit_depth;
    uint8_t msb_aligned;
} idwt_output_cfg_t;

typedef struct idwt_rct_output_cfg {
    void* out_buf[3];
    uint32_t stride[3];
    uint32_t first_line;
    uint32_t bw;
    uint8_t bit_depth;
    uint8_t msb_aligned;
} idwt_rct_output_cfg_t;

typedef struct idwt_v210_output_cfg {
    void* out_buf;
    size_t row_bytes;
    uint32_t first_line;
    uint32_t bw;
} idwt_v210_output_cfg_t;

/* Note: The *_masked functions skip HF ring-buffer writes when the corresponding band-line bit in
 * nz_cur is 0, relying on subsequent precincts receiving the matching bit == 0 in nz_prev. Callers
 * must not mix masked calls (nz != ~0ULL) with unmasked wrappers on the same buffer_tmp sequence. */
void new_transform_component_line(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                  int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                  uint32_t line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint8_t shift);

void new_transform_component_line_masked(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                         int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                         uint32_t line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint8_t shift,
                                         uint64_t nz_cur, uint64_t nz_prev);

void new_transform_component_line_output(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                         int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                         uint32_t line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint8_t shift,
                                         const idwt_output_cfg_t* out_cfg);

void new_transform_component_line_output_masked(const pi_component_t* const component,
                                                int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                                int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                                uint32_t line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint8_t shift,
                                                const idwt_output_cfg_t* out_cfg, uint64_t nz_cur, uint64_t nz_prev);

void new_transform_component_line_rct_output_V2(const pi_component_t* const component,
                                                int16_t* buffer_in[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                int16_t* buffer_in_prev[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                int32_t* buffer_out[3][8], uint32_t precinct_line_idx, int32_t* buffer_tmp[3],
                                                uint32_t precinct_num, uint8_t shift, const idwt_rct_output_cfg_t* out_cfg);

void new_transform_component_line_rct_output_V2_masked(const pi_component_t* const component,
                                                       int16_t* buffer_in[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                       int16_t* buffer_in_prev[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                       int32_t* buffer_out[3][8], uint32_t precinct_line_idx,
                                                       int32_t* buffer_tmp[3], uint32_t precinct_num, uint8_t shift,
                                                       const idwt_rct_output_cfg_t* out_cfg, const uint64_t nz_cur[3],
                                                       const uint64_t nz_prev[3]);

void new_transform_component_line_v210_output_V2_masked(const pi_component_t components[3],
                                                        int16_t* buffer_in[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                        int16_t* buffer_in_prev[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                        int32_t* buffer_out[3][8], uint32_t precinct_line_idx,
                                                        int32_t* buffer_tmp[3], uint32_t precinct_num, uint8_t shift,
                                                        const idwt_v210_output_cfg_t* out_cfg, uint16_t* tmp_u16,
                                                        const uint64_t nz_cur[3], const uint64_t nz_prev[3]);

void new_transform_component_line_recalc(const pi_component_t* const component,
                                         int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                         int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM], int32_t** buffer_out,
                                         uint32_t precinct_line_idx, int32_t* buffer_tmp, uint8_t shift);

void new_transform_component_line_recalc_masked(const pi_component_t* const component,
                                                int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                                int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM], int32_t** buffer_out,
                                                uint32_t precinct_line_idx, int32_t* buffer_tmp, uint8_t shift,
                                                uint64_t nz_prev_2, uint64_t nz_prev_1);

#ifdef __cplusplus
} // extern "C"
#endif

#endif /*__DWT_DECODER_H__*/
