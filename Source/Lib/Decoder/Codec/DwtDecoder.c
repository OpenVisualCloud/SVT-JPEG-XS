/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include <stdio.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "DwtDecoder.h"
#include <assert.h>
#include "SvtUtility.h"

/* Left-shift that avoids undefined behavior for negative values (C11 §6.5.7). */

#include "decoder_dsp_rtcd.h"
#include "common_dsp_rtcd.h"
#include "Idwt.h"

inv_transform_V0_ptr_t inv_transform_V0_get_function_ptr(uint8_t decom_h) {
    inv_transform_V0_ptr_t ptrs[] = {
        NULL, inv_transform_V0_H1, inv_transform_V0_H2, inv_transform_V0_H3, inv_transform_V0_H4, inv_transform_V0_H5};
    if (decom_h < sizeof(ptrs) / sizeof(ptrs[0])) {
        return ptrs[decom_h];
    }
    return NULL;
}

/*
  * n- max band number
                                                STAGE 1               STAGE 2
    |-|-|--|----|---------|----------------------|  |------------------|  |------------------|
 l0 |0| |  |    |         |        decom_h       |  |        lf        |  |      line_0      |
    |-|-|--|----|---------|----------------------|=>|------------------|=>|                  |
 l1 |    decom_h + 1      |      decom_h + 2     |  |        hf        |  |      line_1      |
    |---------------------|----------------------|  |------------------|  |------------------|


xxx-filled after previous call
yyy-filled after this call
               START             After 1st FUNCTION CALL   After 2nd FUNCTION CALL   After 3rd FUNCTION CALL   After last FUNCTION CALL
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_0      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|
prec-0  |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_1      |      |      line_1      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_2      |      |      line_2      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|
prec-1  |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_3      |      |      line_3      |      |      line_3      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_4      |  =>  |      line_4      |  =>  |      line_4      |  =>  |yyyyyyyyyyyyyyyyyy|  =>  |xxxxxxxxxxxxxxxxxx|
prec-2  |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_5      |      |      line_5      |      |      line_5      |      |      line_5      |      |xxxxxxxxxxxxxxxxxx|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_6      |      |      line_6      |      |      line_6      |      |      line_6      |      |xxxxxxxxxxxxxxxxxx|
::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::
        |    line 2*n-2    |      |    line 2*n-2    |      |    line 2*n-2    |      |    line 2*n-2    |      |yyyyyyyyyyyyyyyyyy|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |    line 2*n-1    |      |    line 2*n-1    |      |    line 2*n-1    |      |    line 2*n-1    |      |yyyyyyyyyyyyyyyyyy|
prec-n  |                  |      |                  |      |                  |      |                  |      |                  |
last    |    line 2*n      |      |    line 2*n      |      |    line 2*n      |      |    line 2*n      |      |yyyyyyyyyyyyyyyyyy|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|

buffer_tmp Required size: 3 * component->width
*/
static void transform_component_line_V1_Hx_impl(const pi_component_t* const component,
                                                int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM], int32_t* buffer_out[4],
                                                uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t precinct_num,
                                                uint32_t idwt_idx, uint32_t len, uint8_t shift, uint64_t nz_cur,
                                                uint64_t nz_prev) {
    inv_transform_V0_ptr_t inv_transform_V0_Hn = inv_transform_V0_get_function_ptr(idwt_idx);
    int32_t height = component->bands[0].height + component->bands[idwt_idx + 1].height;
    uint32_t if_first_precinct = (precinct_line_idx == 0);
    uint32_t if_last_precinct = (precinct_line_idx == (precinct_num - 1));
    int16_t* buf_hf_1 = buffer_in[idwt_idx + 1];
    int16_t* buf_hf_2 = buffer_in[idwt_idx + 2];

    int32_t* hf_0 = buffer_tmp + (precinct_line_idx % 2) * len;
    int32_t* hf_1 = buffer_tmp + ((precinct_line_idx + 1) % 2) * len;
    int32_t* lf = buffer_tmp + 2 * len;
    int32_t* lf_buff_tmp = hf_1;

    const uint32_t hf0_nz = if_first_precinct
        ? 1u
        : (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev, idwt_idx + 1, 0) | PRECINCT_BAND_LINE_NZ(nz_prev, idwt_idx + 2, 0));
    const uint32_t hf1_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_cur, idwt_idx + 1, 0) |
                                       PRECINCT_BAND_LINE_NZ(nz_cur, idwt_idx + 2, 0));

    //STAGE 1 lf
    inv_transform_V0_Hn(component, buffer_in, lf, lf_buff_tmp, shift);
    //STAGE 1 hf
    const uint32_t need_hf1 = !((height & 1) && if_last_precinct);
    if (need_hf1 && hf1_nz) {
        idwt_horizontal_line_lf16_hf16(
            buf_hf_1, PRECINCT_BAND_LINE_NZ(nz_cur, idwt_idx + 2, 0) ? buf_hf_2 : NULL, hf_1, len, shift);
    }
    //STAGE 2
    if (!if_first_precinct && !if_last_precinct && height != 2 && !hf0_nz && !hf1_nz) {
        idwt_vertical_line(lf, NULL, NULL, buffer_out, len, 0, 0, height);
    }
    else {
        if (!if_first_precinct && height != 2 && !hf0_nz) {
            memset(hf_0, 0, (size_t)len * sizeof(int32_t));
        }
        if (need_hf1 && !hf1_nz) {
            memset(hf_1, 0, (size_t)len * sizeof(int32_t));
        }
        idwt_vertical_line(lf, hf_0, hf_1, buffer_out, len, if_first_precinct, if_last_precinct, height);
    }
}

void transform_component_line_V1_Hx(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                    int32_t* buffer_out[4], uint32_t precinct_line_idx, int32_t* buffer_tmp,
                                    uint32_t precinct_num, uint32_t idwt_idx, uint32_t len, uint8_t shift) {
    transform_component_line_V1_Hx_impl(
        component, buffer_in, buffer_out, precinct_line_idx, buffer_tmp, precinct_num, idwt_idx, len, shift, ~(uint64_t)0, ~(uint64_t)0);
}

static void transform_component_line_V1_Hx_output(const pi_component_t* const component,
                                                  int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM], int32_t* buffer_out[4],
                                                  uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t idwt_idx,
                                                  uint32_t len, uint8_t shift, const idwt_output_cfg_t* out_cfg,
                                                  uint64_t nz_cur, uint64_t nz_prev) {
    inv_transform_V0_ptr_t inv_transform_V0_Hn = inv_transform_V0_get_function_ptr(idwt_idx);
    int16_t* buf_hf_1 = buffer_in[idwt_idx + 1];
    int16_t* buf_hf_2 = buffer_in[idwt_idx + 2];

    int32_t* hf_0 = buffer_tmp + (precinct_line_idx % 2) * len;
    int32_t* hf_1 = buffer_tmp + ((precinct_line_idx + 1) % 2) * len;
    int32_t* lf = buffer_tmp + 2 * len;
    int32_t* lf_buff_tmp = hf_1;

    const uint32_t hf0_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev, idwt_idx + 1, 0) |
                                       PRECINCT_BAND_LINE_NZ(nz_prev, idwt_idx + 2, 0));
    const uint32_t hf1_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_cur, idwt_idx + 1, 0) |
                                       PRECINCT_BAND_LINE_NZ(nz_cur, idwt_idx + 2, 0));

    inv_transform_V0_Hn(component, buffer_in, lf, lf_buff_tmp, shift);
    if (hf1_nz) {
        idwt_horizontal_line_lf16_hf16(
            buf_hf_1, PRECINCT_BAND_LINE_NZ(nz_cur, idwt_idx + 2, 0) ? buf_hf_2 : NULL, hf_1, len, shift);
    }

    const int32_t* vhf0 = hf_0;
    const int32_t* vhf1 = hf_1;
    if (!hf0_nz && !hf1_nz) {
        vhf0 = NULL;
        vhf1 = NULL;
    }
    else {
        if (!hf0_nz) {
            memset(hf_0, 0, (size_t)len * sizeof(int32_t));
        }
        if (!hf1_nz) {
            memset(hf_1, 0, (size_t)len * sizeof(int32_t));
        }
    }

    if (out_cfg->bit_depth == 8) {
        uint8_t* dst_odd = ((uint8_t*)out_cfg->out_buf) + (size_t)out_cfg->first_line * out_cfg->stride;
        uint8_t* dst_even = dst_odd + out_cfg->stride;
        idwt_vertical_line_output_8bit(
            lf, vhf0, vhf1, buffer_out[0], buffer_out[2], dst_odd, dst_even, len, out_cfg->bw, out_cfg->bit_depth);
    }
    else {
        uint16_t* dst_odd = ((uint16_t*)out_cfg->out_buf) + (size_t)out_cfg->first_line * out_cfg->stride;
        uint16_t* dst_even = dst_odd + out_cfg->stride;
        idwt_vertical_line_output_16bit(lf,
                                        vhf0,
                                        vhf1,
                                        buffer_out[0],
                                        buffer_out[2],
                                        dst_odd,
                                        dst_even,
                                        len,
                                        out_cfg->bw,
                                        out_cfg->bit_depth,
                                        out_cfg->msb_aligned);
    }
}

/*
xxx-filled after previous call
yyy-filled after this call
               START             After 1st FUNCTION CALL   After 2nd FUNCTION CALL   After 3rd FUNCTION CALL   After last FUNCTION CALL
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_0      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_1      |      |      line_1      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|
prec-0  |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_2      |      |      line_2      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_3      |      |      line_3      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|      |xxxxxxxxxxxxxxxxxx|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_4      |  =>  |      line_4      |  =>  |yyyyyyyyyyyyyyyyyy|  =>  |xxxxxxxxxxxxxxxxxx|  =>  |xxxxxxxxxxxxxxxxxx|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_5      |      |      line_5      |      |      line_5      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|
prec-1  |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_6      |      |      line_6      |      |      line_6      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_6      |      |      line_6      |      |      line_6      |      |yyyyyyyyyyyyyyyyyy|      |xxxxxxxxxxxxxxxxxx|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_7      |  =>  |      line_7      |  =>  |      line_7      |  =>  |yyyyyyyyyyyyyyyyyy|  =>  |xxxxxxxxxxxxxxxxxx|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_8      |      |      line_8      |      |      line_8      |      |      line_8      |      |xxxxxxxxxxxxxxxxxx|
prec-2  |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_9      |      |      line_9      |      |      line_9      |      |      line_9      |      |xxxxxxxxxxxxxxxxxx|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |      line_10     |      |      line_10     |      |      line_10     |      |      line_10     |      |xxxxxxxxxxxxxxxxxx|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |      line_11     |  =>  |     line_11      |  =>  |      line_11     |  =>  |      line_11     |  =>  |xxxxxxxxxxxxxxxxxx|
::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::::
        |    line 2*n-6    |      |    line 2*n-6    |      |    line 2*n-6    |      |    line 2*n-6    |      |yyyyyyyyyyyyyyyyyy|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |    line 2*n-5    |      |    line 2*n-5    |      |    line 2*n-5    |      |    line 2*n-5    |      |yyyyyyyyyyyyyyyyyy|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |    line 2*n-4    |      |    line 2*n-4    |      |    line 2*n-4    |      |    line 2*n-4    |      |yyyyyyyyyyyyyyyyyy|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|
        |    line 4*n-3    |      |    line 4*n-3    |      |    line 4*n-3    |      |    line 4*n-3    |      |yyyyyyyyyyyyyyyyyy|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |    line 4*n-2    |      |    line 4*n-2    |      |    line 4*n-2    |      |    line 4*n-2    |      |yyyyyyyyyyyyyyyyyy|
prec-n  |                  |      |                  |      |                  |      |                  |      |                  |
last    |    line 4*n-1    |      |    line 4*n-1    |      |    line 4*n-1    |      |    line 4*n-1    |      |yyyyyyyyyyyyyyyyyy|
        |                  |      |                  |      |                  |      |                  |      |                  |
        |    line 4*n      |      |    line 4*n      |      |    line 4*n      |      |    line 4*n      |      |yyyyyyyyyyyyyyyyyy|
        |------------------|      |------------------|      |------------------|      |------------------|      |------------------|

    n- max band number
                                                STAGE 1                              STAGE 2                              STAGE 3                  STAGE 4
    |-|-|--|----|---------|----------------------|  |----------------|----------------|  |----------------|----------------|  |---------------------|  |----------------------|
 l0 |0| |  |    |decom_h-1|                      |  |    lf_lf_l0    |    hf_lf_l0    |  |    lf_lf_l0    |    hf_lf_l0    |  |        lf_l0        |  |        line_0        |
    |-|-|--|----|---------|         n - 2        |  |----------------|                |  |                |                |  |                     |  |                      |
 l1 |   n - 4   |  n - 3  |                      |  |    lf_lf_l1    |    hf_lf_l1    |  |    lf_lf_l1    |    hf_lf_l1    |  |        lf_l1        |  |        line_1        |
    |-----------|---------|----------------------|=>|----------------|----------------|=>|----------------|----------------|=>|---------------------|=>|                      |
 l2 |                     |                      |  |    lf_hf_l0    |    hf_hf_l0    |  |    lf_hf_l0    |    hf_hf_l0    |  |        hf_l0        |  |        line_2        |
    |         n - 1       |          n           |  |                |                |  |                |                |  |                     |  |                      |
 l3 |                     |                      |  |    lf_hf_l1    |    hf_hf_l1    |  |    lf_hf_l1    |    hf_hf_l1    |  |        hf_l1        |  |        line_3        |
    |---------------------|----------------------|  |----------------|----------------|  |----------------|----------------|  |---------------------|  |----------------------|
buffer_tmp Required size:
    Input for stage1 and stage2:    3 * V1_len
    Output for stage 1 and stage2:  4 * V1_len
    Output for stage 3:             3 * component->width
    */
static void transform_component_line_V2_Hx_impl(const pi_component_t* const component,
                                                int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                                int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], int32_t* buffer_out[8],
                                                uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t precinct_num,
                                                uint32_t idwt_idx, uint8_t shift, const idwt_output_cfg_t* out_cfg,
                                                uint64_t nz_cur, uint64_t nz_prev) {
    uint32_t V1_len = (component->width / 2) + (component->width & 1);
    int32_t* tmp_buffer_out = buffer_tmp + 3 * V1_len;
    const uint32_t b_hl = component->bands_num - 3;
    const uint32_t b_lh = component->bands_num - 2;
    const uint32_t b_hh = component->bands_num - 1;

    int32_t* V1_buffer_out[4] = {
        tmp_buffer_out + ((2 * precinct_line_idx + 0) % 4) * V1_len,
        tmp_buffer_out + ((2 * precinct_line_idx + 1) % 4) * V1_len,
        tmp_buffer_out + ((2 * precinct_line_idx + 2) % 4) * V1_len,
        tmp_buffer_out + ((2 * precinct_line_idx + 3) % 4) * V1_len,
    };

    //STAGE 1 and STAGE 2
    //buffer_tmp Required size: 3 * V1_len, ~1.5 * component->width
    //V1_buffer_out Required size: 4 * V1_len, ~2 * component->width
    //DO NOT MODIFY tmp_buffer_out 1st and 2nd line!!!!!
    transform_component_line_V1_Hx_impl(component,
                                        buffer_in,
                                        V1_buffer_out,
                                        precinct_line_idx,
                                        buffer_tmp,
                                        precinct_num,
                                        idwt_idx,
                                        V1_len,
                                        shift,
                                        nz_cur,
                                        nz_prev);

    tmp_buffer_out += 4 * V1_len;

    //Corner case: height is smaller or equal to 4
    if (component->height <= 4) {
        //stage 3
        int32_t* lf_lf_l0 = V1_buffer_out[2];
        int16_t* hf_lf_l0 = buffer_in[b_hl];

        int32_t* lf_l0 = tmp_buffer_out + 0 * component->width;
        idwt_horizontal_line_lf32_hf16(lf_lf_l0, hf_lf_l0, lf_l0, component->width, shift);

        int16_t* lf_hf_l0 = buffer_in[b_lh];
        int16_t* hf_hf_l0 = buffer_in[b_hh];

        int32_t* hf_l0 = tmp_buffer_out + 1 * component->width;
        int32_t* hf_l1 = tmp_buffer_out + 2 * component->width;
        idwt_horizontal_line_lf16_hf16(lf_hf_l0, hf_hf_l0, hf_l0, component->width, shift);

        if (component->height == 4) {
            int16_t* lf_hf_l1 = buffer_in[b_lh] + component->bands[b_lh].width;
            int16_t* hf_hf_l1 = buffer_in[b_hh] + component->bands[b_hh].width;
            idwt_horizontal_line_lf16_hf16(lf_hf_l1, hf_hf_l1, hf_l1, component->width, shift);
        }
        else {
            hf_l1 = NULL;
        }

        //stage 4
        idwt_vertical_line(
            lf_l0, NULL, hf_l0, buffer_out + 2, component->width, 1 /*1st prec*/, 0 /*last prec*/, component->height);

        //stage 3
        lf_lf_l0 = V1_buffer_out[3];
        hf_lf_l0 = buffer_in[b_hl] + component->bands[b_hl].width;
        idwt_horizontal_line_lf32_hf16(lf_lf_l0, hf_lf_l0, lf_l0, component->width, shift);

        //stage 4
        idwt_vertical_line(
            lf_l0, hf_l0, hf_l1, buffer_out + 4, component->width, 0 /*1st prec*/, 1 /*last prec*/, component->height);

        return;
    }

    //Corner case: first precinct in component
    if (precinct_line_idx == 0) {
        //stage 3
        int32_t* lf_lf_l0 = V1_buffer_out[2];
        int16_t* hf_lf_l0 = buffer_in[b_hl];

        int32_t* lf_l0 = tmp_buffer_out + 0 * component->width;
        idwt_horizontal_line_lf32_hf16(
            lf_lf_l0, PRECINCT_BAND_LINE_NZ(nz_cur, b_hl, 0) ? hf_lf_l0 : NULL, lf_l0, component->width, shift);

        int16_t* lf_hf_l0 = buffer_in[b_lh];
        int16_t* hf_hf_l0 = buffer_in[b_hh];

        int32_t* hf_l0 = tmp_buffer_out + 1 * component->width;
        int32_t* hf_l1 = tmp_buffer_out + 2 * component->width;
        if (PRECINCT_BAND_LINE_NZ(nz_cur, b_lh, 0) | PRECINCT_BAND_LINE_NZ(nz_cur, b_hh, 0)) {
            idwt_horizontal_line_lf16_hf16(
                lf_hf_l0, PRECINCT_BAND_LINE_NZ(nz_cur, b_hh, 0) ? hf_hf_l0 : NULL, hf_l0, component->width, shift);
        }
        else {
            memset(hf_l0, 0, (size_t)component->width * sizeof(int32_t));
        }

        if (PRECINCT_BAND_LINE_NZ(nz_cur, b_lh, 1) | PRECINCT_BAND_LINE_NZ(nz_cur, b_hh, 1)) {
            int16_t* lf_hf_l1 = buffer_in[b_lh] + component->bands[b_lh].width;
            int16_t* hf_hf_l1 = buffer_in[b_hh] + component->bands[b_hh].width;
            idwt_horizontal_line_lf16_hf16(
                lf_hf_l1, PRECINCT_BAND_LINE_NZ(nz_cur, b_hh, 1) ? hf_hf_l1 : NULL, hf_l1, component->width, shift);
        }

        //stage 4
        idwt_vertical_line(
            lf_l0, NULL, hf_l0, buffer_out + 2, component->width, 1 /*1st prec*/, 0 /*last prec*/, component->height);

        return;
    }

    //Corner case: last precinct in component
    if (precinct_line_idx == (precinct_num - 1)) {
        if (!(PRECINCT_BAND_LINE_NZ(nz_prev, b_lh, 0) | PRECINCT_BAND_LINE_NZ(nz_prev, b_hh, 0))) {
            memset(tmp_buffer_out + 1 * component->width, 0, (size_t)component->width * sizeof(int32_t));
        }
        if (!(PRECINCT_BAND_LINE_NZ(nz_prev, b_lh, 1) | PRECINCT_BAND_LINE_NZ(nz_prev, b_hh, 1))) {
            memset(tmp_buffer_out + 2 * component->width, 0, (size_t)component->width * sizeof(int32_t));
        }
        int32_t early_skip = (component->height % 4) == 1 || (component->height % 4) == 2;
        for (uint32_t i = 0; i < 2; i++) {
            //stage 3
            int32_t* lf_lf_l0 = V1_buffer_out[i + 1];
            int16_t* hf_lf_l0 = i ? buffer_in[b_hl] : (buffer_in_prev[b_hl] + component->bands[b_hl].width);
            int32_t* lf_l0 = tmp_buffer_out + 0 * component->width;

            idwt_horizontal_line_lf32_hf16(lf_lf_l0, hf_lf_l0, lf_l0, component->width, shift);

            int32_t* hf_l0 = tmp_buffer_out + (1 + ((i + 0) % 2)) * component->width;
            int32_t* hf_l1 = tmp_buffer_out + (1 + ((i + 1) % 2)) * component->width;

            //stage 4
            idwt_vertical_line(lf_l0,
                               hf_l0,
                               hf_l1,
                               buffer_out,
                               component->width,
                               0 /*1st prec*/,
                               i && early_skip /*last prec*/,
                               component->height);

            buffer_out += 2;

            if (i && early_skip) {
                return;
            }

            if (((component->height % 4) == 1) || (i == 1 && ((component->height % 4) == 3))) {
                continue;
            }

            int16_t* hf_hf_l0 = buffer_in[b_hh] + i * component->bands[b_hh].width;
            int16_t* lf_hf_l0 = buffer_in[b_lh] + i * component->bands[b_lh].width;
            idwt_horizontal_line_lf16_hf16(lf_hf_l0, hf_hf_l0, hf_l0, component->width, shift);
        }

        //stage 3
        int32_t* lf_lf_l0 = V1_buffer_out[3];
        int16_t* hf_lf_l0 = buffer_in[b_hl] + component->bands[b_hl].width;

        int32_t* lf_l0 = tmp_buffer_out + 0 * component->width;
        idwt_horizontal_line_lf32_hf16(lf_lf_l0, hf_lf_l0, lf_l0, component->width, shift);

        int32_t* hf_l0 = tmp_buffer_out + 1 * component->width;
        int32_t* hf_l1 = tmp_buffer_out + 2 * component->width;

        //stage 4
        idwt_vertical_line(lf_l0, hf_l0, hf_l1, buffer_out, component->width, 0 /*1st prec*/, 1 /*last prec*/, component->height);

        return;
    }

    for (uint32_t i = 0; i < 2; i++) {
        //stage 3
        int32_t* lf_lf_l0 = V1_buffer_out[i + 1];
        int16_t* hf_lf_l0 = i ? buffer_in[b_hl] : (buffer_in_prev[b_hl] + component->bands[b_hl].width);
        int32_t* lf_l0 = tmp_buffer_out + 0 * component->width;
        int32_t* hf_l0 = tmp_buffer_out + (1 + ((i + 0) % 2)) * component->width;
        int32_t* hf_l1 = tmp_buffer_out + (1 + ((i + 1) % 2)) * component->width;

        const uint32_t hl_nz = i ? (uint32_t)PRECINCT_BAND_LINE_NZ(nz_cur, b_hl, 0)
                                 : (uint32_t)PRECINCT_BAND_LINE_NZ(nz_prev, b_hl, 1);
        const uint32_t hf0_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev, b_lh, i) | PRECINCT_BAND_LINE_NZ(nz_prev, b_hh, i));
        const uint32_t hf1_nz = i ? (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_cur, b_lh, 0) | PRECINCT_BAND_LINE_NZ(nz_cur, b_hh, 0))
                                  : (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev, b_lh, 1) | PRECINCT_BAND_LINE_NZ(nz_prev, b_hh, 1));

        const int16_t* const hf_lf_arg = hl_nz ? hf_lf_l0 : NULL;
        const int32_t* vhf0 = hf_l0;
        const int32_t* vhf1 = hf_l1;
        if (!hf0_nz && !hf1_nz) {
            vhf0 = NULL;
            vhf1 = NULL;
        }
        else {
            if (!hf0_nz) {
                memset(hf_l0, 0, (size_t)component->width * sizeof(int32_t));
            }
            if (!hf1_nz) {
                memset(hf_l1, 0, (size_t)component->width * sizeof(int32_t));
            }
        }

        //stage 3 + stage 4
        if (out_cfg) {
            if (out_cfg->bit_depth == 8) {
                uint8_t* dst_odd = ((uint8_t*)out_cfg->out_buf) + (size_t)(out_cfg->first_line + 2 * i) * out_cfg->stride;
                uint8_t* dst_even = dst_odd + out_cfg->stride;
                if (idwt_horiz_lf32_hf16_vert_output_8bit != NULL) {
                    idwt_horiz_lf32_hf16_vert_output_8bit(lf_lf_l0,
                                                          hf_lf_arg,
                                                          vhf0,
                                                          vhf1,
                                                          buffer_out[0],
                                                          buffer_out[2],
                                                          dst_odd,
                                                          dst_even,
                                                          component->width,
                                                          shift,
                                                          out_cfg->bw,
                                                          out_cfg->bit_depth);
                }
                else {
                    idwt_horizontal_line_lf32_hf16(lf_lf_l0, hf_lf_arg, lf_l0, component->width, shift);
                    idwt_vertical_line_output_8bit(lf_l0,
                                                   vhf0,
                                                   vhf1,
                                                   buffer_out[0],
                                                   buffer_out[2],
                                                   dst_odd,
                                                   dst_even,
                                                   component->width,
                                                   out_cfg->bw,
                                                   out_cfg->bit_depth);
                }
            }
            else {
                uint16_t* dst_odd = ((uint16_t*)out_cfg->out_buf) + (size_t)(out_cfg->first_line + 2 * i) * out_cfg->stride;
                uint16_t* dst_even = dst_odd + out_cfg->stride;
                if (idwt_horiz_lf32_hf16_vert_output_16bit != NULL) {
                    idwt_horiz_lf32_hf16_vert_output_16bit(lf_lf_l0,
                                                           hf_lf_arg,
                                                           vhf0,
                                                           vhf1,
                                                           buffer_out[0],
                                                           buffer_out[2],
                                                           dst_odd,
                                                           dst_even,
                                                           component->width,
                                                           shift,
                                                           out_cfg->bw,
                                                           out_cfg->bit_depth,
                                                           out_cfg->msb_aligned);
                }
                else {
                    idwt_horizontal_line_lf32_hf16(lf_lf_l0, hf_lf_arg, lf_l0, component->width, shift);
                    idwt_vertical_line_output_16bit(lf_l0,
                                                    vhf0,
                                                    vhf1,
                                                    buffer_out[0],
                                                    buffer_out[2],
                                                    dst_odd,
                                                    dst_even,
                                                    component->width,
                                                    out_cfg->bw,
                                                    out_cfg->bit_depth,
                                                    out_cfg->msb_aligned);
                }
            }
        }
        else {
            idwt_horizontal_line_lf32_hf16(lf_lf_l0, hf_lf_arg, lf_l0, component->width, shift);
            idwt_vertical_line(
                lf_l0, vhf0, vhf1, buffer_out, component->width, 0 /*1st prec*/, 0 /*last prec*/, component->height);
        }

        if (PRECINCT_BAND_LINE_NZ(nz_cur, b_lh, i) | PRECINCT_BAND_LINE_NZ(nz_cur, b_hh, i)) {
            int16_t* hf_hf_l0 = buffer_in[b_hh] + i * component->bands[b_hh].width;
            int16_t* lf_hf_l0 = buffer_in[b_lh] + i * component->bands[b_lh].width;
            idwt_horizontal_line_lf16_hf16(
                lf_hf_l0, PRECINCT_BAND_LINE_NZ(nz_cur, b_hh, i) ? hf_hf_l0 : NULL, hf_l0, component->width, shift);
        }

        buffer_out += 2;
    }
}

void transform_component_line_V2_Hx(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                    int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], int32_t* buffer_out[8],
                                    uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint32_t idwt_idx,
                                    uint8_t shift) {
    transform_component_line_V2_Hx_impl(component,
                                        buffer_in,
                                        buffer_in_prev,
                                        buffer_out,
                                        precinct_line_idx,
                                        buffer_tmp,
                                        precinct_num,
                                        idwt_idx,
                                        shift,
                                        NULL,
                                        ~(uint64_t)0,
                                        ~(uint64_t)0);
}

void new_transform_component_line_output_masked(const pi_component_t* const component,
                                                int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                                int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                                uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t precinct_num,
                                                uint8_t shift, const idwt_output_cfg_t* out_cfg, uint64_t nz_cur,
                                                uint64_t nz_prev) {
    assert((component->decom_v == 1 || component->decom_v == 2) && precinct_line_idx > 0 &&
           precinct_line_idx < (precinct_num - 1));
    if (component->decom_v == 1) {
        transform_component_line_V1_Hx_output(component,
                                              buffer_in,
                                              lines->buffer_out,
                                              precinct_line_idx,
                                              buffer_tmp,
                                              component->decom_h,
                                              component->width,
                                              shift,
                                              out_cfg,
                                              nz_cur,
                                              nz_prev);
        return;
    }
    transform_component_line_V2_Hx_impl(component,
                                        buffer_in,
                                        buffer_in_prev,
                                        lines->buffer_out,
                                        precinct_line_idx,
                                        buffer_tmp,
                                        precinct_num,
                                        (uint32_t)(component->decom_h - 1),
                                        shift,
                                        out_cfg,
                                        nz_cur,
                                        nz_prev);
}

void new_transform_component_line_output(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                         int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                         uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint8_t shift,
                                         const idwt_output_cfg_t* out_cfg) {
    new_transform_component_line_output_masked(
        component, buffer_in, buffer_in_prev, lines, precinct_line_idx, buffer_tmp, precinct_num, shift, out_cfg, ~(uint64_t)0, ~(uint64_t)0);
}

/* Interior V2 inverse DWT fused with inverse RCT and linear output scaling across components 0..2.
 * Produces the exact same 4 output lines and leaves the same ring-buffer state in buffer_out[c]
 * (out2) and tmp_l0[c] (the two alternating HF horizontal lines) as running
 * transform_component_line_V2_Hx_impl() independently per component, so the next precinct (whether
 * fused or unfused, e.g. the last precinct of the frame) continues seamlessly. */
void new_transform_component_line_rct_output_V2_masked(const pi_component_t* const component,
                                                       int16_t* buffer_in[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                       int16_t* buffer_in_prev[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                       int32_t* buffer_out[3][8], uint32_t precinct_line_idx,
                                                       int32_t* buffer_tmp[3], uint32_t precinct_num, uint8_t shift,
                                                       const idwt_rct_output_cfg_t* out_cfg, const uint64_t nz_cur[3],
                                                       const uint64_t nz_prev[3]) {
    assert(component->decom_v == 2 && precinct_line_idx > 0 && precinct_line_idx < (precinct_num - 1));
    const uint32_t V1_len = (component->width / 2) + (component->width & 1);
    const uint32_t idwt_idx = (uint32_t)(component->decom_h - 1);
    const uint32_t w = component->width;
    const uint32_t b_hl = component->bands_num - 3;
    const uint32_t b_lh = component->bands_num - 2;
    const uint32_t b_hh = component->bands_num - 1;
    const uint32_t w_hl = component->bands[b_hl].width;
    const uint32_t w_lh = component->bands[b_lh].width;
    const uint32_t w_hh = component->bands[b_hh].width;

    int32_t* V1_buf[3][4];
    int32_t* tmp_l0[3];
    for (uint32_t c = 0; c < 3; c++) {
        int32_t* tmp_v1 = buffer_tmp[c] + 3 * V1_len;
        V1_buf[c][0] = tmp_v1 + ((2 * precinct_line_idx + 0) % 4) * V1_len;
        V1_buf[c][1] = tmp_v1 + ((2 * precinct_line_idx + 1) % 4) * V1_len;
        V1_buf[c][2] = tmp_v1 + ((2 * precinct_line_idx + 2) % 4) * V1_len;
        V1_buf[c][3] = tmp_v1 + ((2 * precinct_line_idx + 3) % 4) * V1_len;
        transform_component_line_V1_Hx_impl(component,
                                            buffer_in[c],
                                            V1_buf[c],
                                            precinct_line_idx,
                                            buffer_tmp[c],
                                            precinct_num,
                                            idwt_idx,
                                            V1_len,
                                            shift,
                                            nz_cur[c],
                                            nz_prev[c]);
        tmp_l0[c] = tmp_v1 + 4 * V1_len;
    }

    const int use_fused_hv = (out_cfg->bit_depth == 8) ? (idwt_horiz_lf32_hf16_vert_rct_output_8bit != NULL)
                                                       : (idwt_horiz_lf32_hf16_vert_rct_output_16bit != NULL);

    for (uint32_t i = 0; i < 2; i++) {
        const int32_t* hf_l0[3];
        const int32_t* hf_l1[3];
        const int32_t* in_out0[3];
        int32_t* out2[3];
        const int16_t* in_hf_h[3];
        for (uint32_t c = 0; c < 3; c++) {
            int32_t* h0 = tmp_l0[c] + (1 + (i & 1u)) * w;
            int32_t* h1 = tmp_l0[c] + (1 + ((i + 1u) & 1u)) * w;
            const uint32_t hl_nz = i ? (uint32_t)PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hl, 0)
                                     : (uint32_t)PRECINCT_BAND_LINE_NZ(nz_prev[c], b_hl, 1);
            const uint32_t hf0_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev[c], b_lh, i) |
                                               PRECINCT_BAND_LINE_NZ(nz_prev[c], b_hh, i));
            const uint32_t hf1_nz = i
                ? (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_cur[c], b_lh, 0) | PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hh, 0))
                : (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev[c], b_lh, 1) | PRECINCT_BAND_LINE_NZ(nz_prev[c], b_hh, 1));
            in_hf_h[c] = hl_nz ? (i ? buffer_in[c][b_hl] : (buffer_in_prev[c][b_hl] + w_hl)) : NULL;
            if (use_fused_hv && !hf0_nz && !hf1_nz) {
                hf_l0[c] = NULL;
                hf_l1[c] = NULL;
            }
            else {
                if (!hf0_nz) {
                    memset(h0, 0, (size_t)w * sizeof(int32_t));
                }
                if (!hf1_nz) {
                    memset(h1, 0, (size_t)w * sizeof(int32_t));
                }
                hf_l0[c] = h0;
                hf_l1[c] = h1;
            }
            in_out0[c] = buffer_out[c][2 * i];
            out2[c] = buffer_out[c][2 * i + 2];
        }

        if (out_cfg->bit_depth == 8) {
            uint8_t* dst_odd[3];
            uint8_t* dst_even[3];
            for (uint32_t c = 0; c < 3; c++) {
                dst_odd[c] = ((uint8_t*)out_cfg->out_buf[c]) + (size_t)(out_cfg->first_line + 2 * i) * out_cfg->stride[c];
                dst_even[c] = dst_odd[c] + out_cfg->stride[c];
            }
            if (idwt_horiz_lf32_hf16_vert_rct_output_8bit) {
                const int32_t* in_lf_h[3] = {V1_buf[0][i + 1], V1_buf[1][i + 1], V1_buf[2][i + 1]};
                idwt_horiz_lf32_hf16_vert_rct_output_8bit(
                    in_lf_h, in_hf_h, hf_l0, hf_l1, in_out0, out2, dst_odd, dst_even, w, shift, out_cfg->bw, out_cfg->bit_depth);
            }
            else {
                const int32_t* lf_l0[3];
                for (uint32_t c = 0; c < 3; c++) {
                    int32_t* lf_dst = tmp_l0[c];
                    idwt_horizontal_line_lf32_hf16(V1_buf[c][i + 1], in_hf_h[c], lf_dst, w, shift);
                    lf_l0[c] = lf_dst;
                }
                idwt_vertical_line_rct_output_8bit(
                    lf_l0, hf_l0, hf_l1, in_out0, out2, dst_odd, dst_even, w, out_cfg->bw, out_cfg->bit_depth);
            }
        }
        else {
            uint16_t* dst_odd[3];
            uint16_t* dst_even[3];
            for (uint32_t c = 0; c < 3; c++) {
                dst_odd[c] = ((uint16_t*)out_cfg->out_buf[c]) + (size_t)(out_cfg->first_line + 2 * i) * out_cfg->stride[c];
                dst_even[c] = dst_odd[c] + out_cfg->stride[c];
            }
            if (idwt_horiz_lf32_hf16_vert_rct_output_16bit) {
                const int32_t* in_lf_h[3] = {V1_buf[0][i + 1], V1_buf[1][i + 1], V1_buf[2][i + 1]};
                idwt_horiz_lf32_hf16_vert_rct_output_16bit(in_lf_h,
                                                           in_hf_h,
                                                           hf_l0,
                                                           hf_l1,
                                                           in_out0,
                                                           out2,
                                                           dst_odd,
                                                           dst_even,
                                                           w,
                                                           shift,
                                                           out_cfg->bw,
                                                           out_cfg->bit_depth,
                                                           out_cfg->msb_aligned);
            }
            else {
                const int32_t* lf_l0[3];
                for (uint32_t c = 0; c < 3; c++) {
                    int32_t* lf_dst = tmp_l0[c];
                    idwt_horizontal_line_lf32_hf16(V1_buf[c][i + 1], in_hf_h[c], lf_dst, w, shift);
                    lf_l0[c] = lf_dst;
                }
                idwt_vertical_line_rct_output_16bit(lf_l0,
                                                    hf_l0,
                                                    hf_l1,
                                                    in_out0,
                                                    out2,
                                                    dst_odd,
                                                    dst_even,
                                                    w,
                                                    out_cfg->bw,
                                                    out_cfg->bit_depth,
                                                    out_cfg->msb_aligned);
            }
        }

        for (uint32_t c = 0; c < 3; c++) {
            if (PRECINCT_BAND_LINE_NZ(nz_cur[c], b_lh, i) | PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hh, i)) {
                idwt_horizontal_line_lf16_hf16(buffer_in[c][b_lh] + i * w_lh,
                                               PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hh, i) ? (buffer_in[c][b_hh] + i * w_hh) : NULL,
                                               tmp_l0[c] + (1 + (i & 1u)) * w,
                                               w,
                                               shift);
            }
        }
    }
}

void new_transform_component_line_rct_output_V2(const pi_component_t* const component,
                                                int16_t* buffer_in[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                int16_t* buffer_in_prev[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                int32_t* buffer_out[3][8], uint32_t precinct_line_idx, int32_t* buffer_tmp[3],
                                                uint32_t precinct_num, uint8_t shift, const idwt_rct_output_cfg_t* out_cfg) {
    const uint64_t all_nz[3] = {~(uint64_t)0, ~(uint64_t)0, ~(uint64_t)0};
    new_transform_component_line_rct_output_V2_masked(
        component, buffer_in, buffer_in_prev, buffer_out, precinct_line_idx, buffer_tmp, precinct_num, shift, out_cfg, all_nz, all_nz);
}

/* Interior V2 inverse DWT fused with 10-bit linear scaling and V210 packing across components 0..2.
 * Each 2-line pair (odd + even) is produced directly into the L1-hot tmp_u16 scratch (4 * w uint16_t)
 * via idwt_horiz_lf32_hf16_vert_output_16bit (skipping intermediate int32 lf_l0 and odd/even line
 * memory traffic) and packed immediately into the V210 output rows. Leaves buffer_out[c] (out2) and
 * tmp_l0[c] (alternating HF horizontal lines) identical to transform_component_line_V2_Hx_impl(). */
void new_transform_component_line_v210_output_V2_masked(const pi_component_t components[3],
                                                        int16_t* buffer_in[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                        int16_t* buffer_in_prev[3][MAX_BANDS_PER_COMPONENT_NUM],
                                                        int32_t* buffer_out[3][8], uint32_t precinct_line_idx,
                                                        int32_t* buffer_tmp[3], uint32_t precinct_num, uint8_t shift,
                                                        const idwt_v210_output_cfg_t* out_cfg, uint16_t* tmp_u16,
                                                        const uint64_t nz_cur[3], const uint64_t nz_prev[3]) {
    const uint32_t w = components[0].width;
    const uint32_t w_c_chroma = w / 2;
    assert((w & 1u) == 0 && w >= 4u && precinct_line_idx > 0 && precinct_line_idx < (precinct_num - 1));

    int32_t* V1_buf[3][4];
    int32_t* tmp_l0[3];
    for (uint32_t c = 0; c < 3; c++) {
        const pi_component_t* const comp = &components[c];
        const uint32_t w_c = comp->width;
        const uint32_t V1_len = (w_c / 2) + (w_c & 1);
        const uint32_t idwt_idx = (uint32_t)(comp->decom_h - 1);
        assert(comp->decom_v == 2 && comp->decom_h >= 2);
        int32_t* tmp_v1 = buffer_tmp[c] + 3 * V1_len;
        V1_buf[c][0] = tmp_v1 + ((2 * precinct_line_idx + 0) % 4) * V1_len;
        V1_buf[c][1] = tmp_v1 + ((2 * precinct_line_idx + 1) % 4) * V1_len;
        V1_buf[c][2] = tmp_v1 + ((2 * precinct_line_idx + 2) % 4) * V1_len;
        V1_buf[c][3] = tmp_v1 + ((2 * precinct_line_idx + 3) % 4) * V1_len;
        transform_component_line_V1_Hx_impl(comp,
                                            buffer_in[c],
                                            V1_buf[c],
                                            precinct_line_idx,
                                            buffer_tmp[c],
                                            precinct_num,
                                            idwt_idx,
                                            V1_len,
                                            shift,
                                            nz_cur[c],
                                            nz_prev[c]);
        tmp_l0[c] = tmp_v1 + 4 * V1_len;
    }

    uint16_t* const dst_odd[3] = {tmp_u16, tmp_u16 + 2 * w, tmp_u16 + 3 * w};
    uint16_t* const dst_even[3] = {tmp_u16 + w, tmp_u16 + 2 * w + w_c_chroma, tmp_u16 + 3 * w + w_c_chroma};

    for (uint32_t i = 0; i < 2; i++) {
        for (uint32_t c = 0; c < 3; c++) {
            const pi_component_t* const comp = &components[c];
            const uint32_t w_c = comp->width;
            const uint32_t b_hl = comp->bands_num - 3;
            const uint32_t b_lh = comp->bands_num - 2;
            const uint32_t b_hh = comp->bands_num - 1;
            const uint32_t w_hl = comp->bands[b_hl].width;
            int32_t* h0 = tmp_l0[c] + (1 + (i & 1u)) * w_c;
            int32_t* h1 = tmp_l0[c] + (1 + ((i + 1u) & 1u)) * w_c;

            const uint32_t hl_nz = i ? (uint32_t)PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hl, 0)
                                     : (uint32_t)PRECINCT_BAND_LINE_NZ(nz_prev[c], b_hl, 1);
            const uint32_t hf0_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev[c], b_lh, i) |
                                               PRECINCT_BAND_LINE_NZ(nz_prev[c], b_hh, i));
            const uint32_t hf1_nz = i
                ? (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_cur[c], b_lh, 0) | PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hh, 0))
                : (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev[c], b_lh, 1) | PRECINCT_BAND_LINE_NZ(nz_prev[c], b_hh, 1));

            const int16_t* const hf_lf_arg = hl_nz ? (i ? buffer_in[c][b_hl] : (buffer_in_prev[c][b_hl] + w_hl)) : NULL;
            const int32_t* vhf0 = h0;
            const int32_t* vhf1 = h1;
            if (!hf0_nz && !hf1_nz) {
                vhf0 = NULL;
                vhf1 = NULL;
            }
            else {
                if (!hf0_nz) {
                    memset(h0, 0, (size_t)w_c * sizeof(int32_t));
                }
                if (!hf1_nz) {
                    memset(h1, 0, (size_t)w_c * sizeof(int32_t));
                }
            }

            if (idwt_horiz_lf32_hf16_vert_output_16bit != NULL) {
                idwt_horiz_lf32_hf16_vert_output_16bit(V1_buf[c][i + 1],
                                                       hf_lf_arg,
                                                       vhf0,
                                                       vhf1,
                                                       buffer_out[c][2 * i],
                                                       buffer_out[c][2 * i + 2],
                                                       dst_odd[c],
                                                       dst_even[c],
                                                       w_c,
                                                       shift,
                                                       out_cfg->bw,
                                                       10,
                                                       0);
            }
            else {
                idwt_horizontal_line_lf32_hf16(V1_buf[c][i + 1], hf_lf_arg, tmp_l0[c], w_c, shift);
                idwt_vertical_line_output_16bit(tmp_l0[c],
                                                vhf0,
                                                vhf1,
                                                buffer_out[c][2 * i],
                                                buffer_out[c][2 * i + 2],
                                                dst_odd[c],
                                                dst_even[c],
                                                w_c,
                                                out_cfg->bw,
                                                10,
                                                0);
            }
        }

        uint8_t* const row_odd = (uint8_t*)out_cfg->out_buf + (size_t)(out_cfg->first_line + 2 * i) * out_cfg->row_bytes;
        uint8_t* const row_even = row_odd + out_cfg->row_bytes;
        convert_planar_to_packed_v210(dst_odd[0], dst_odd[1], dst_odd[2], row_odd, w);
        convert_planar_to_packed_v210(dst_even[0], dst_even[1], dst_even[2], row_even, w);

        for (uint32_t c = 0; c < 3; c++) {
            const pi_component_t* const comp = &components[c];
            const uint32_t w_c = comp->width;
            const uint32_t b_lh = comp->bands_num - 2;
            const uint32_t b_hh = comp->bands_num - 1;
            if (PRECINCT_BAND_LINE_NZ(nz_cur[c], b_lh, i) | PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hh, i)) {
                idwt_horizontal_line_lf16_hf16(
                    buffer_in[c][b_lh] + i * comp->bands[b_lh].width,
                    PRECINCT_BAND_LINE_NZ(nz_cur[c], b_hh, i) ? (buffer_in[c][b_hh] + i * comp->bands[b_hh].width) : NULL,
                    tmp_l0[c] + (1 + (i & 1u)) * w_c,
                    w_c,
                    shift);
            }
        }
    }
}

void new_transform_component_line_masked(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                         int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                         uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint8_t shift,
                                         uint64_t nz_cur, uint64_t nz_prev) {
    int decom_h = component->decom_h;
    int decom_v = component->decom_v;

    lines->offset = 0;

    if (decom_v == 0) {
        inv_transform_V0_ptr_t inv_transform_V0_Hn = inv_transform_V0_get_function_ptr(decom_h);
        if (decom_h == 0) {
            /* UBSan fix: use LSHIFT32 to avoid UB when left-shifting negative wavelet coefficients. */
            for (uint32_t idx = 0; idx < component->width; idx++) {
                lines->buffer_out[0][idx] = LSHIFT32(buffer_in[0][idx], shift);
            }
        }
        else {
            inv_transform_V0_Hn(component, buffer_in, lines->buffer_out[0], buffer_tmp, shift);
        }
        lines->line_start = 0;
        lines->line_stop = 0;
    }
    else if (decom_v == 1) {
        transform_component_line_V1_Hx_impl(component,
                                            buffer_in,
                                            lines->buffer_out,
                                            precinct_line_idx,
                                            buffer_tmp,
                                            precinct_num,
                                            decom_h,
                                            component->width,
                                            shift,
                                            nz_cur,
                                            nz_prev);
        if (precinct_line_idx == 0) {
            lines->line_start = 2;
            if (component->height == 2) {
                lines->line_stop = 3;
            }
            else {
                lines->line_stop = 2;
            }
        }
        else if (precinct_line_idx == (precinct_num - 1)) {
            uint32_t v1_leftover[2] = {3, 2};
            lines->line_start = 1;
            lines->line_stop = MIN(v1_leftover[component->height % 2], component->height);
            lines->offset = -1;
        }
        else {
            lines->line_start = 1;
            lines->line_stop = 2;
            lines->offset = -1;
        }
    }
    else if (decom_v == 2) {
        transform_component_line_V2_Hx_impl(component,
                                            buffer_in,
                                            buffer_in_prev,
                                            lines->buffer_out,
                                            precinct_line_idx,
                                            buffer_tmp,
                                            precinct_num,
                                            (uint32_t)(decom_h - 1),
                                            shift,
                                            NULL,
                                            nz_cur,
                                            nz_prev);
        if (precinct_line_idx == 0) {
            lines->line_start = 4;
            if (component->height <= 4) {
                lines->line_stop = 3 + component->height;
            }
            else {
                lines->line_stop = 4;
            }
        }
        else if (precinct_line_idx == (precinct_num - 1)) {
            uint32_t v2_leftover[4] = {7, 4, 5, 6};
            lines->line_start = 1;
            lines->line_stop = MIN(v2_leftover[component->height % 4], component->height);
            lines->offset = -3;
        }
        else {
            lines->line_start = 1;
            lines->line_stop = 4;
            lines->offset = -3;
        }
    }
}

void new_transform_component_line(const pi_component_t* const component, int16_t* buffer_in[MAX_BANDS_PER_COMPONENT_NUM],
                                  int16_t* buffer_in_prev[MAX_BANDS_PER_COMPONENT_NUM], transform_lines_t* lines,
                                  uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t precinct_num, uint8_t shift) {
    new_transform_component_line_masked(
        component, buffer_in, buffer_in_prev, lines, precinct_line_idx, buffer_tmp, precinct_num, shift, ~(uint64_t)0, ~(uint64_t)0);
}

/*
  * n- max band number
       |-|-|--|----|---------|----------------------|  |------------------|
       |0| |  |    |         |                      |  |                  |
prev_2 |-|-|--|----|---------|----------------------|=>|------------------|
       |      buf_hf_1       |       buf_hf_2       |  |      hf_0        |
       |---------------------|----------------------|  |------------------|

       |-|-|--|----|---------|----------------------|  |------------------|
       |0| |  |    |         |        decom_h       |  |        lf        |
prev_1 |-|-|--|----|---------|----------------------|=>|------------------|
       |      buf_hf_2       |       buf_hf_3       |  |      hf_1        |
       |---------------------|----------------------|  |------------------|
*/
static void transform_component_line_V1_Hx_recalc_impl(const pi_component_t* const component,
                                                       int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                                       int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM],
                                                       int32_t* buffer_out[4], uint32_t precinct_line_idx, int32_t* buffer_tmp,
                                                       uint32_t idwt_idx, uint32_t len, uint8_t shift, uint64_t nz_prev_2,
                                                       uint64_t nz_prev_1) {
    inv_transform_V0_ptr_t inv_transform_V0_Hn = inv_transform_V0_get_function_ptr(idwt_idx);
    int32_t* lf = buffer_tmp + 2 * len;
    int32_t* lf_buff_tmp = buffer_tmp + 1 * len;
    inv_transform_V0_Hn(component, buffer_in_prev_1, lf, lf_buff_tmp, shift);

    const uint32_t hf0_nz = (precinct_line_idx > 1)
        ? (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev_2, idwt_idx + 1, 0) | PRECINCT_BAND_LINE_NZ(nz_prev_2, idwt_idx + 2, 0))
        : 0u;
    const uint32_t hf1_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev_1, idwt_idx + 1, 0) |
                                       PRECINCT_BAND_LINE_NZ(nz_prev_1, idwt_idx + 2, 0));

    if (!hf0_nz && !hf1_nz) {
        memcpy(buffer_out[0], lf, (size_t)len * sizeof(int32_t));
        return;
    }

    int32_t* hf_0 = buffer_tmp + ((precinct_line_idx + 1) % 2) * len;
    if (precinct_line_idx > 1) {
        if (hf0_nz) {
            int16_t* buf_hf_1 = buffer_in_prev_2[idwt_idx + 1];
            int16_t* buf_hf_2 = buffer_in_prev_2[idwt_idx + 2];
            idwt_horizontal_line_lf16_hf16(
                buf_hf_1, PRECINCT_BAND_LINE_NZ(nz_prev_2, idwt_idx + 2, 0) ? buf_hf_2 : NULL, hf_0, len, shift);
        }
        else {
            memset(hf_0, 0, (size_t)len * sizeof(int32_t));
        }
    }

    int32_t* hf_1 = buffer_tmp + (precinct_line_idx % 2) * len;
    if (hf1_nz) {
        int16_t* buf_hf_3 = buffer_in_prev_1[idwt_idx + 1];
        int16_t* buf_hf_4 = buffer_in_prev_1[idwt_idx + 2];
        idwt_horizontal_line_lf16_hf16(
            buf_hf_3, PRECINCT_BAND_LINE_NZ(nz_prev_1, idwt_idx + 2, 0) ? buf_hf_4 : NULL, hf_1, len, shift);
    }
    else {
        memset(hf_1, 0, (size_t)len * sizeof(int32_t));
    }

    idwt_vertical_line_recalc(lf, hf_0, hf_1, buffer_out, len, precinct_line_idx);
}

void transform_component_line_V1_Hx_recalc(const pi_component_t* const component,
                                           int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                           int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM], int32_t* buffer_out[4],
                                           uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t idwt_idx, uint32_t len,
                                           uint8_t shift) {
    transform_component_line_V1_Hx_recalc_impl(
        component, buffer_in_prev_2, buffer_in_prev_1, buffer_out, precinct_line_idx, buffer_tmp, idwt_idx, len, shift, ~(uint64_t)0, ~(uint64_t)0);
}

static void transform_component_line_V2_Hx_recalc_impl(const pi_component_t* const component,
                                                       int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                                       int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM],
                                                       int32_t* buffer_out[8], uint32_t precinct_line_idx, int32_t* buffer_tmp,
                                                       uint32_t idwt_idx, uint8_t shift, uint64_t nz_prev_2, uint64_t nz_prev_1) {
    uint32_t V1_len = (component->width / 2) + (component->width & 1);
    int32_t* tmp_buffer_out = buffer_tmp + 3 * V1_len;
    const uint32_t b_hl = component->bands_num - 3;
    const uint32_t b_lh = component->bands_num - 2;
    const uint32_t b_hh = component->bands_num - 1;

    int32_t* V1_buffer_out[4] = {
        tmp_buffer_out + ((2 * precinct_line_idx + 0) % 4) * V1_len,
        tmp_buffer_out + ((2 * precinct_line_idx + 1) % 4) * V1_len,
        tmp_buffer_out + ((2 * precinct_line_idx + 2) % 4) * V1_len,
        tmp_buffer_out + ((2 * precinct_line_idx + 3) % 4) * V1_len,
    };

    transform_component_line_V1_Hx_recalc_impl(component,
                                               buffer_in_prev_2,
                                               buffer_in_prev_1,
                                               V1_buffer_out,
                                               precinct_line_idx,
                                               buffer_tmp,
                                               idwt_idx,
                                               V1_len,
                                               shift,
                                               nz_prev_2,
                                               nz_prev_1);

    tmp_buffer_out += 4 * V1_len;

    const uint32_t hl_nz = (uint32_t)PRECINCT_BAND_LINE_NZ(nz_prev_1, b_hl, 0);
    const uint32_t p2_hf1_nz = (precinct_line_idx > 1)
        ? (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev_2, b_lh, 1) | PRECINCT_BAND_LINE_NZ(nz_prev_2, b_hh, 1))
        : 0u;
    const uint32_t p1_hf0_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev_1, b_lh, 0) | PRECINCT_BAND_LINE_NZ(nz_prev_1, b_hh, 0));
    const uint32_t p1_hf1_nz = (uint32_t)(PRECINCT_BAND_LINE_NZ(nz_prev_1, b_lh, 1) | PRECINCT_BAND_LINE_NZ(nz_prev_1, b_hh, 1));

    int32_t* lf_lf_l0 = V1_buffer_out[0];
    int16_t* hf_lf_l0 = buffer_in_prev_1[b_hl];
    int32_t* lf_l0 = tmp_buffer_out + 0 * component->width;
    idwt_horizontal_line_lf32_hf16(lf_lf_l0, hl_nz ? hf_lf_l0 : NULL, lf_l0, component->width, shift);

    int32_t* hf_l0 = tmp_buffer_out + 1 * component->width;
    int32_t* hf_l1 = tmp_buffer_out + 2 * component->width;
    if (!p2_hf1_nz && !p1_hf0_nz) {
        memcpy(buffer_out[0], lf_l0, (size_t)component->width * sizeof(int32_t));
    }
    else {
        if (precinct_line_idx > 1) {
            if (p2_hf1_nz) {
                int16_t* hf_hf_l1 = buffer_in_prev_2[b_hh] + component->bands[b_hh].width;
                int16_t* lf_hf_l1 = buffer_in_prev_2[b_lh] + component->bands[b_lh].width;
                idwt_horizontal_line_lf16_hf16(
                    lf_hf_l1, PRECINCT_BAND_LINE_NZ(nz_prev_2, b_hh, 1) ? hf_hf_l1 : NULL, hf_l1, component->width, shift);
            }
            else {
                memset(hf_l1, 0, (size_t)component->width * sizeof(int32_t));
            }
        }

        if (p1_hf0_nz) {
            int16_t* hf_hf_l0 = buffer_in_prev_1[b_hh];
            int16_t* lf_hf_l0 = buffer_in_prev_1[b_lh];
            idwt_horizontal_line_lf16_hf16(
                lf_hf_l0, PRECINCT_BAND_LINE_NZ(nz_prev_1, b_hh, 0) ? hf_hf_l0 : NULL, hf_l0, component->width, shift);
        }
        else {
            memset(hf_l0, 0, (size_t)component->width * sizeof(int32_t));
        }

        idwt_vertical_line_recalc(lf_l0, hf_l1, hf_l0, buffer_out, component->width, precinct_line_idx);
    }

    if (p1_hf1_nz) {
        int16_t* hf_hf_l1 = buffer_in_prev_1[b_hh] + 1 * component->bands[b_hh].width;
        int16_t* lf_hf_l1 = buffer_in_prev_1[b_lh] + 1 * component->bands[b_lh].width;
        idwt_horizontal_line_lf16_hf16(
            lf_hf_l1, PRECINCT_BAND_LINE_NZ(nz_prev_1, b_hh, 1) ? hf_hf_l1 : NULL, hf_l1, component->width, shift);
    }
}

void transform_component_line_V2_Hx_recalc(const pi_component_t* const component,
                                           int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                           int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM], int32_t* buffer_out[8],
                                           uint32_t precinct_line_idx, int32_t* buffer_tmp, uint32_t idwt_idx, uint8_t shift) {
    transform_component_line_V2_Hx_recalc_impl(
        component, buffer_in_prev_2, buffer_in_prev_1, buffer_out, precinct_line_idx, buffer_tmp, idwt_idx, shift, ~(uint64_t)0, ~(uint64_t)0);
}

void new_transform_component_line_recalc_masked(const pi_component_t* const component,
                                                int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                                int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM], int32_t** buffer_out,
                                                uint32_t precinct_line_idx, int32_t* buffer_tmp, uint8_t shift,
                                                uint64_t nz_prev_2, uint64_t nz_prev_1) {
    int decom_h = component->decom_h;
    int decom_v = component->decom_v;

    if (decom_v == 0 || precinct_line_idx == 0) {
        return;
    }
    else if (decom_v == 1) {
        transform_component_line_V1_Hx_recalc_impl(component,
                                                   buffer_in_prev_2,
                                                   buffer_in_prev_1,
                                                   buffer_out,
                                                   precinct_line_idx,
                                                   buffer_tmp,
                                                   decom_h,
                                                   component->width,
                                                   shift,
                                                   nz_prev_2,
                                                   nz_prev_1);
    }
    else if (decom_v == 2) {
        transform_component_line_V2_Hx_recalc_impl(component,
                                                   buffer_in_prev_2,
                                                   buffer_in_prev_1,
                                                   buffer_out,
                                                   precinct_line_idx,
                                                   buffer_tmp,
                                                   (uint32_t)(decom_h - 1),
                                                   shift,
                                                   nz_prev_2,
                                                   nz_prev_1);
    }
}

void new_transform_component_line_recalc(const pi_component_t* const component,
                                         int16_t* buffer_in_prev_2[MAX_BANDS_PER_COMPONENT_NUM],
                                         int16_t* buffer_in_prev_1[MAX_BANDS_PER_COMPONENT_NUM], int32_t** buffer_out,
                                         uint32_t precinct_line_idx, int32_t* buffer_tmp, uint8_t shift) {
    new_transform_component_line_recalc_masked(
        component, buffer_in_prev_2, buffer_in_prev_1, buffer_out, precinct_line_idx, buffer_tmp, shift, ~(uint64_t)0, ~(uint64_t)0);
}
