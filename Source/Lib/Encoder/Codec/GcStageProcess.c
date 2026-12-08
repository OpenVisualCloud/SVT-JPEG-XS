/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include <stdlib.h>
#include <string.h>

#include "GcStageProcess.h"
#include "SvtUtility.h"
#include "common_dsp_rtcd.h"
#include "encoder_dsp_rtcd.h"
#include "Codestream.h"
#include "EncDec.h"
#include "Dwt.h"
#include "NltEnc.h"
#include "MctEnc.h"
#include "PreRcStageProcess.h"
#include "Threads/SvtThreads.h"

typedef void (*convert_fn)(const void* in_rgb, void* out_comp1, void* out_comp2, void* out_comp3, uint32_t line_width);

void gc_precinct_stage_scalar_loop_c(uint32_t line_groups_num, uint16_t* coeff_data_ptr_16bit, uint8_t* gcli_data_ptr) {
    for (uint32_t g = 0; g < line_groups_num; g++) {
        uint16_t merge_or = coeff_data_ptr_16bit[0];
        merge_or |= coeff_data_ptr_16bit[1];
        merge_or |= coeff_data_ptr_16bit[2];
        merge_or |= coeff_data_ptr_16bit[3];
        merge_or <<= 1; //Remove sign bit

        gcli_data_ptr[0] = (uint8_t)svt_log2_32_fast((uint32_t)merge_or); //MSB
        assert(gcli_data_ptr[0] <= TRUNCATION_MAX);
        coeff_data_ptr_16bit += GROUP_SIZE;
        gcli_data_ptr++;
    }
}

void gc_precinct_stage_scalar_c(uint8_t* gcli_data_ptr, uint16_t* coeff_data_ptr_16bit, uint32_t group_size, uint32_t width) {
    UNUSED(group_size);
    assert(group_size == GROUP_SIZE);
    uint32_t line_groups_num = width / GROUP_SIZE;
    uint32_t line_groups_leftover = width % GROUP_SIZE;

    if (line_groups_num) {
        gc_precinct_stage_scalar_loop(line_groups_num, coeff_data_ptr_16bit, gcli_data_ptr);
    }

    if (line_groups_leftover) {
        coeff_data_ptr_16bit += line_groups_num * GROUP_SIZE;
        gcli_data_ptr += line_groups_num;
        uint16_t merge_or = 0;
        for (uint32_t i = 0; i < line_groups_leftover; i++) {
            merge_or |= coeff_data_ptr_16bit[i];
        }
        merge_or <<= 1; //Remove sign bit
        gcli_data_ptr[0] = (uint8_t)svt_log2_32_fast((uint32_t)merge_or); //MSB
        assert(gcli_data_ptr[0] <= TRUNCATION_MAX);
    }
}

void gc_precinct_sigflags_max_c(uint8_t* significance_data_max_ptr, uint8_t* gcli_data_ptr, uint32_t group_sign_size,
                                uint32_t gcli_width) {
    uint32_t group_number = gcli_width / group_sign_size;
    uint32_t size_leftover = gcli_width % group_sign_size;
    uint32_t group = 0;
    for (; group < group_number; group++) {
        uint8_t* in_group = &gcli_data_ptr[group * group_sign_size];
        uint8_t max = 0;
        for (uint32_t j = 0; j < group_sign_size; j++) {
            if (in_group[j] > max) {
                max = in_group[j];
            }
        }
        significance_data_max_ptr[group] = max;
    }

    //Leftover last column
    if (size_leftover) {
        uint8_t* in_group = &gcli_data_ptr[group * group_sign_size];
        uint8_t max = 0;
        for (uint32_t j = 0; j < size_leftover; j++) {
            if (in_group[j] > max) {
                max = in_group[j];
            }
        }
        significance_data_max_ptr[group] = max;
    }
}

void gc_precinct_stage_scalar_sigflags_c(uint8_t* gcli_data_ptr, uint8_t* significance_data_max_ptr,
                                         uint16_t* coeff_data_ptr_16bit, uint32_t width) {
    gc_precinct_stage_scalar_c(gcli_data_ptr, coeff_data_ptr_16bit, GROUP_SIZE, width);
    gc_precinct_sigflags_max_c(
        significance_data_max_ptr, gcli_data_ptr, SIGNIFICANCE_GROUP_SIZE, (width + GROUP_SIZE - 1) / GROUP_SIZE);
}

void precinct_component_calculate_dwt_V0(struct PictureControlSet* pcs_ptr, precinct_enc_t* precinct, uint32_t comp_id,
                                         struct precinct_calc_dwt_buff_tmp* buffers_tmp_dwt, const void* plane_buffer_in,
                                         const int32_t* rct_line) {
    svt_jpeg_xs_encoder_common_t* enc_common = pcs_ptr->enc_common;
    pi_t* pi = &enc_common->pi;
    pi_enc_t* pi_enc = &enc_common->pi_enc;
    assert(pi->components[comp_id].decom_v == 0);
    const pi_component_t* const component = &(pi->components[comp_id]);
    const pi_enc_component_t* const component_enc = &(pi_enc->components[comp_id]);
    uint32_t plane_width = pi->components[comp_id].width;
    uint8_t param_out_Fq = enc_common->picture_header_dynamic.hdr_Fq;
    uint8_t input_bit_depth = (uint8_t)enc_common->bit_depth;
    assert(input_bit_depth < 32);

    uint16_t* buffer_out_16bit = (uint16_t*)precinct->coeff_buff_ptr_16bit[comp_id];

    transform_V0_ptr_t transform_V0_Hn = transform_V0_get_function_ptr(pi->components[comp_id].decom_h);
    assert(transform_V0_Hn != NULL);
    //transform_V0_H1, transform_V0_H2, transform_V0_H3, transform_V0_H4, transform_V0_H5
    //rct_line is already NLT-scaled and RCT'd int32 data: input_bit_depth=0 tells transform_V0_Hn to skip nlt_input_scaling_line.
    transform_V0_Hn(component,
                    component_enc,
                    rct_line ? rct_line : (const int32_t*)plane_buffer_in,
                    rct_line ? 0 : input_bit_depth,
                    &enc_common->picture_header_dynamic,
                    buffer_out_16bit,
                    param_out_Fq,
                    plane_width,
                    buffers_tmp_dwt->buffer_tmp);
}

/*rct_line is already NLT-scaled and RCT'd int32 data for this line: use it verbatim.
 *Otherwise fall back to scaling plane_line (raw sample pointer) the normal way.*/
static INLINE void copy_or_scale_line(const int32_t* rct_line, const void* plane_line, int32_t* dst, uint32_t width,
                                      picture_header_dynamic_t* hdr, uint8_t input_bit_depth) {
    if (rct_line) {
        memcpy(dst, rct_line, width * sizeof(int32_t));
    }
    else {
        nlt_input_scaling_line(plane_line, dst, width, hdr, input_bit_depth);
    }
}

/*Load first line and precalculate HF from previous precinct if not first precinct.*/
void precinct_component_calculate_dwt_V1_precalculate_slice(
    struct PictureControlSet* pcs_ptr, uint32_t comp_id, uint32_t prec_idx, struct precinct_calc_dwt_buff_tmp* buffers_dwt_tmp,
    struct precinct_calc_dwt_buff_per_component* buffers_dwt_per_component, const void** plane_buffer_in,
    const int32_t** rct_lines_in) {
    svt_jpeg_xs_encoder_common_t* enc_common = pcs_ptr->enc_common;
    pi_t* pi = &enc_common->pi;
    assert(pi->components[comp_id].decom_v == 1 && enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY);
    uint32_t plane_width = pi->components[comp_id].width;
    uint8_t input_bit_depth = (uint8_t)enc_common->bit_depth;

    /*For mixing vertical V2 with 420 some components have V1 and need divide global index of precinct line:*/

    uint32_t line_idx = prec_idx * pi->components[comp_id].precinct_height;

    //Read first line on last position:
    copy_or_scale_line(rct_lines_in[2],
                       plane_buffer_in[2],
                       buffers_dwt_per_component->V1[comp_id].line_first,
                       plane_width,
                       &enc_common->picture_header_dynamic,
                       input_bit_depth);

    //Precalculate previous
    if (line_idx > 0) {
        assert(line_idx >= 2);
        copy_or_scale_line(rct_lines_in[0],
                           plane_buffer_in[0],
                           buffers_dwt_tmp->V1.line_1,
                           plane_width,
                           &enc_common->picture_header_dynamic,
                           input_bit_depth);
        copy_or_scale_line(rct_lines_in[1],
                           plane_buffer_in[1],
                           buffers_dwt_tmp->V1.line_2,
                           plane_width,
                           &enc_common->picture_header_dynamic,
                           input_bit_depth);

        //Precalculate previous line
        transform_V1_Hx_precinct_recalc_HF_prev(plane_width,
                                                buffers_dwt_per_component->V1[comp_id].in_tmp_line_HF_prev,
                                                buffers_dwt_tmp->V1.line_1,
                                                buffers_dwt_tmp->V1.line_2,
                                                buffers_dwt_per_component->V1[comp_id].line_first);
    }
}

void precinct_component_calculate_dwt_V1(struct PictureControlSet* pcs_ptr, uint32_t comp_id, uint32_t prec_idx,
                                         uint16_t* buffer_out_16bit, struct precinct_calc_dwt_buff_tmp* buffers_dwt_tmp,
                                         struct precinct_calc_dwt_buff_per_component* buffers_dwt_per_component,
                                         const void** plane_buffer_in, const int32_t** rct_lines_in) {
    svt_jpeg_xs_encoder_common_t* enc_common = pcs_ptr->enc_common;
    pi_t* pi = &enc_common->pi;
    pi_enc_t* pi_enc = &enc_common->pi_enc;
    assert(pi->components[comp_id].decom_v == 1 && enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY);
    const pi_component_t* const component = &(pi->components[comp_id]);
    const pi_enc_component_t* const component_enc = &(pi_enc->components[comp_id]);
    uint32_t plane_width = pi->components[comp_id].width;
    uint32_t plane_height = pi->components[comp_id].height;
    uint8_t input_bit_depth = (uint8_t)enc_common->bit_depth;

    transform_V0_ptr_t transform_V0_Hn = transform_V0_get_function_ptr(pi->components[comp_id].decom_h);
    uint32_t line_idx = prec_idx * pi->components[comp_id].precinct_height;

    //Precalculate first precinct on beginning of slice then we can reuse data from previous precinct

    //Read next 2 lines and reuse last one as first
    if ((line_idx + 1) < plane_height) {
        copy_or_scale_line(rct_lines_in[3],
                           plane_buffer_in[3],
                           buffers_dwt_tmp->V1.line_1,
                           plane_width,
                           &enc_common->picture_header_dynamic,
                           input_bit_depth);
    }
    if ((line_idx + 2) < plane_height) {
        copy_or_scale_line(rct_lines_in[4],
                           plane_buffer_in[4],
                           buffers_dwt_tmp->V1.line_2,
                           plane_width,
                           &enc_common->picture_header_dynamic,
                           input_bit_depth);
    }

    transform_V1_Hx_precinct(component,
                             component_enc,
                             transform_V0_Hn,
                             pi->components[comp_id].decom_h,
                             line_idx,
                             plane_width,
                             plane_height,
                             buffers_dwt_per_component->V1[comp_id].line_first,
                             buffers_dwt_tmp->V1.line_1,
                             buffers_dwt_tmp->V1.line_2,
                             buffer_out_16bit,
                             enc_common->picture_header_dynamic.hdr_Fq,
                             buffers_dwt_per_component->V1[comp_id].in_tmp_line_HF_prev,
                             buffers_dwt_tmp->V1.out_tmp_line_HF_next,
                             buffers_dwt_tmp->buffer_tmp);

    int32_t* tmp;
    /*Move lines last one will be first for next precinct*/
    tmp = buffers_dwt_per_component->V1[comp_id].line_first;
    buffers_dwt_per_component->V1[comp_id].line_first = buffers_dwt_tmp->V1.line_2;
    buffers_dwt_tmp->V1.line_2 = tmp;

    /*Swap lines with HF*/
    tmp = buffers_dwt_per_component->V1[comp_id].in_tmp_line_HF_prev;
    buffers_dwt_per_component->V1[comp_id].in_tmp_line_HF_prev = buffers_dwt_tmp->V1.out_tmp_line_HF_next;
    buffers_dwt_tmp->V1.out_tmp_line_HF_next = tmp;
}

/*Load first line and precalculate HF from previous precinct if not first precinct.*/
void precinct_component_calculate_dwt_V2_precalculate_slice(
    struct PictureControlSet* pcs_ptr, uint32_t comp_id, uint32_t prec_idx, struct precinct_calc_dwt_buff_tmp* buffers_dwt_tmp,
    struct precinct_calc_dwt_buff_per_component* buffers_dwt_per_component, const void** plane_buffer_in,
    const int32_t** rct_lines_in) {
    svt_jpeg_xs_encoder_common_t* enc_common = pcs_ptr->enc_common;
    pi_t* pi = &enc_common->pi;
    // assert(pi->components[comp_id].decom_v == 2 && enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY); //TODO: Uncomment
    const pi_component_t* const component = &(pi->components[comp_id]);
    uint32_t plane_width = pi->components[comp_id].width;
    uint8_t input_bit_depth = (uint8_t)enc_common->bit_depth;
    uint32_t plane_height = pi->components[comp_id].height;
    uint32_t line_idx = prec_idx * pi->components[comp_id].precinct_height;

    //Precalculate first precinct on beginning of slice then we can reuse data from previous precinct
    int32_t* line_p6 = buffers_dwt_tmp->buffer_tmp +
        (7 * plane_width / 2 + 2);            //Add minimal size for transform_V2_Hx_precinct_recalc()
    int32_t* line_p5 = line_p6 + plane_width; //Line previous precinct
    int32_t* line_p4 = line_p5 + plane_width; //Line previous precinct
    int32_t* line_p3 = line_p4 + plane_width; //Line previous precinct

    int32_t* line_p2 = buffers_dwt_tmp->V2.line_3;                   //Line previous precinct
    int32_t* line_p1 = buffers_dwt_tmp->V2.line_4;                   //Line previous precinct
    int32_t* line_0 = buffers_dwt_tmp->V2.line_5;                    //Line previous precinct
    int32_t* line_1 = buffers_dwt_tmp->V2.line_6;                    //Line previous precinct
    int32_t* line_2 = buffers_dwt_per_component->V2[comp_id].line_2; //Line previous precinct

    const int32_t* p_p6 = rct_lines_in[0];
    const int32_t* p_p5 = rct_lines_in[1];
    const int32_t* p_p4 = rct_lines_in[2];
    const int32_t* p_p3 = rct_lines_in[3];
    const int32_t* p_p2 = rct_lines_in[4];
    const int32_t* p_p1 = rct_lines_in[5];
    const int32_t* p_0 = rct_lines_in[6];
    const int32_t* p_1 = rct_lines_in[7];
    const int32_t* p_2 = rct_lines_in[8];

    if (line_idx >= 6 && !p_p6) {
        nlt_input_scaling_line(plane_buffer_in[0], line_p6, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_p6 = line_p6;
    }
    if (line_idx >= 5 && !p_p5) {
        nlt_input_scaling_line(plane_buffer_in[1], line_p5, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_p5 = line_p5;
    }
    if (line_idx >= 4 && !p_p4) {
        nlt_input_scaling_line(plane_buffer_in[2], line_p4, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_p4 = line_p4;
    }
    if (line_idx >= 3 && !p_p3) {
        nlt_input_scaling_line(plane_buffer_in[3], line_p3, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_p3 = line_p3;
    }
    if (line_idx >= 2 && !p_p2) {
        nlt_input_scaling_line(plane_buffer_in[4], line_p2, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_p2 = line_p2;
    }
    if (line_idx >= 1 && !p_p1) {
        nlt_input_scaling_line(plane_buffer_in[5], line_p1, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_p1 = line_p1;
    }
    if (!p_0) {
        nlt_input_scaling_line(plane_buffer_in[6], line_0, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_0 = line_0;
    }
    if (line_idx + 1 < plane_height && !p_1) {
        nlt_input_scaling_line(plane_buffer_in[7], line_1, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_1 = line_1;
    }
    if (line_idx + 2 < plane_height && !p_2) {
        nlt_input_scaling_line(plane_buffer_in[8], line_2, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        p_2 = line_2;
    }

    transform_V2_Hx_precinct_recalc(component,
                                    pi->components[comp_id].decom_h,
                                    line_idx,
                                    plane_width,
                                    plane_height,
                                    p_p6 ? p_p6 : line_p6,
                                    p_p5 ? p_p5 : line_p5,
                                    p_p4 ? p_p4 : line_p4,
                                    p_p3 ? p_p3 : line_p3,
                                    p_p2 ? p_p2 : line_p2,
                                    p_p1 ? p_p1 : line_p1,
                                    p_0,
                                    p_1 ? p_1 : line_1,
                                    p_2 ? p_2 : line_2,
                                    buffers_dwt_per_component->V2[comp_id].buffer_prev,
                                    buffers_dwt_per_component->V2[comp_id].buffer_on_place,
                                    buffers_dwt_tmp->buffer_tmp);
}

void precinct_component_calculate_dwt_V2(struct PictureControlSet* pcs_ptr, uint32_t comp_id, uint32_t prec_idx,
                                         uint16_t* buffer_out_16bit, struct precinct_calc_dwt_buff_tmp* buffers_dwt_tmp,
                                         struct precinct_calc_dwt_buff_per_component* buffers_dwt_per_component,
                                         const void** plane_buffer_in, const int32_t** rct_lines_in) {
    svt_jpeg_xs_encoder_common_t* enc_common = pcs_ptr->enc_common;
    pi_t* pi = &enc_common->pi;
    pi_enc_t* pi_enc = &enc_common->pi_enc;
    assert(pi->components[comp_id].decom_v == 2 && (enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY));
    const pi_component_t* const component = &(pi->components[comp_id]);
    const pi_enc_component_t* const component_enc = &(pi_enc->components[comp_id]);
    uint32_t plane_width = pi->components[comp_id].width;
    uint32_t plane_height = pi->components[comp_id].height;
    uint8_t input_bit_depth = (uint8_t)enc_common->bit_depth;
    transform_V0_ptr_t transform_V0_Hn_sub_1 = transform_V0_get_function_ptr(pi->components[comp_id].decom_h - 1);
    uint32_t line_idx = prec_idx * pi->components[comp_id].precinct_height;

    const int32_t* l2 = rct_lines_in[8] ? rct_lines_in[8] : buffers_dwt_per_component->V2[comp_id].line_2;
    const int32_t* l3 = rct_lines_in[9];
    const int32_t* l4 = rct_lines_in[10];
    const int32_t* l5 = rct_lines_in[11];
    const int32_t* l6 = rct_lines_in[12];

    /* Fused V2 vertical DWT + linear input scaling for interior planar precincts without NLT/RCT:
     * - !is_packed: packed RGB and V210 unpack into scratch rows whose plane_buffer_in[8..12]
     *   ownership differs from raw planar pointers, so packed formats stay on the unfused path.
     * - has_fused_input: only take the fused path when the matching SIMD kernel (not the scalar C
     *   fallback) is installed for this bit depth / MSB alignment. */
    const uint8_t is_packed = (enc_common->colour_format > COLOUR_FORMAT_PACKED_MIN) &&
        (enc_common->colour_format < COLOUR_FORMAT_PACKED_MAX);
    const uint8_t msb_aligned = enc_common->picture_header_dynamic.hdr_input_msb_aligned && (input_bit_depth > 8);
    const int has_fused_input = (input_bit_depth == 8)
        ? (transform_vertical_loop_lf_hf_hf_line_x_input_8bit != transform_vertical_loop_lf_hf_hf_line_x_input_8bit_c)
        : (msb_aligned
               ? (transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb !=
                  transform_vertical_loop_lf_hf_hf_line_x_input_16bit_msb_c)
               : (transform_vertical_loop_lf_hf_hf_line_x_input_16bit != transform_vertical_loop_lf_hf_hf_line_x_input_16bit_c));
    if (!is_packed && enc_common->picture_header_dynamic.hdr_Tnlt == 0 && !rct_lines_in[8] && !l3 && plane_height >= 7 &&
        line_idx < 4 * ((plane_height - 3) / 4) && plane_buffer_in[8] && plane_buffer_in[9] && plane_buffer_in[10] &&
        plane_buffer_in[11] && plane_buffer_in[12] && has_fused_input) {
        const uint8_t shift_in = msb_aligned ? (uint8_t)(enc_common->picture_header_dynamic.hdr_Bw - 16)
                                             : (uint8_t)(enc_common->picture_header_dynamic.hdr_Bw - input_bit_depth);
        const int32_t offset_in = 1 << (enc_common->picture_header_dynamic.hdr_Bw - 1);

        transform_V2_Hx_precinct_input(component,
                                       component_enc,
                                       transform_V0_Hn_sub_1,
                                       pi->components[comp_id].decom_h,
                                       line_idx,
                                       plane_width,
                                       plane_height,
                                       plane_buffer_in[8],
                                       plane_buffer_in[9],
                                       plane_buffer_in[10],
                                       plane_buffer_in[11],
                                       plane_buffer_in[12],
                                       input_bit_depth,
                                       shift_in,
                                       offset_in,
                                       msb_aligned,
                                       buffer_out_16bit,
                                       enc_common->picture_header_dynamic.hdr_Fq,
                                       buffers_dwt_per_component->V2[comp_id].buffer_prev,
                                       buffers_dwt_tmp->V2.buffer_next,
                                       buffers_dwt_per_component->V2[comp_id].buffer_on_place,
                                       buffers_dwt_tmp->buffer_tmp);

        /* On the last interior precinct before the bottom-boundary precinct, populate V2.line_2
         * with scaled line (line_idx + 6) so the next precinct's unfused bottom-edge path has
         * the exact same carry-over line it expects. */
        if (line_idx + 4 >= 4 * ((plane_height - 3) / 4)) {
            nlt_input_scaling_line(plane_buffer_in[12],
                                   buffers_dwt_per_component->V2[comp_id].line_2,
                                   plane_width,
                                   &enc_common->picture_header_dynamic,
                                   input_bit_depth);
        }

        int32_t* tmp = buffers_dwt_per_component->V2[comp_id].buffer_prev;
        buffers_dwt_per_component->V2[comp_id].buffer_prev = buffers_dwt_tmp->V2.buffer_next;
        buffers_dwt_tmp->V2.buffer_next = tmp;
        return;
    }

    if ((line_idx + 3) < plane_height && !l3) {
        nlt_input_scaling_line(
            plane_buffer_in[9], buffers_dwt_tmp->V2.line_3, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        l3 = buffers_dwt_tmp->V2.line_3;
    }
    if ((line_idx + 4) < plane_height && !l4) {
        nlt_input_scaling_line(
            plane_buffer_in[10], buffers_dwt_tmp->V2.line_4, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        l4 = buffers_dwt_tmp->V2.line_4;
    }
    if ((line_idx + 5) < plane_height && !l5) {
        nlt_input_scaling_line(
            plane_buffer_in[11], buffers_dwt_tmp->V2.line_5, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        l5 = buffers_dwt_tmp->V2.line_5;
    }
    if ((line_idx + 6) < plane_height && !l6) {
        nlt_input_scaling_line(
            plane_buffer_in[12], buffers_dwt_tmp->V2.line_6, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
        l6 = buffers_dwt_tmp->V2.line_6;
    }

    transform_V2_Hx_precinct(component,
                             component_enc,
                             transform_V0_Hn_sub_1,
                             pi->components[comp_id].decom_h,
                             line_idx,
                             plane_width,
                             plane_height,
                             l2,
                             l3 ? l3 : buffers_dwt_tmp->V2.line_3,
                             l4 ? l4 : buffers_dwt_tmp->V2.line_4,
                             l5 ? l5 : buffers_dwt_tmp->V2.line_5,
                             l6 ? l6 : buffers_dwt_tmp->V2.line_6,
                             buffer_out_16bit,
                             enc_common->picture_header_dynamic.hdr_Fq,
                             buffers_dwt_per_component->V2[comp_id].buffer_prev,
                             buffers_dwt_tmp->V2.buffer_next,
                             buffers_dwt_per_component->V2[comp_id].buffer_on_place,
                             buffers_dwt_tmp->buffer_tmp);

    int32_t* tmp;
    /*Move lines last one will be first for next precinct (unused when RCT ring supplies l2 directly)*/
    if (!rct_lines_in[12]) {
        tmp = buffers_dwt_per_component->V2[comp_id].line_2;
        buffers_dwt_per_component->V2[comp_id].line_2 = buffers_dwt_tmp->V2.line_6;
        buffers_dwt_tmp->V2.line_6 = tmp;
    }

    /*Swap lines with HF*/
    tmp = buffers_dwt_per_component->V2[comp_id].buffer_prev;
    buffers_dwt_per_component->V2[comp_id].buffer_prev = buffers_dwt_tmp->V2.buffer_next;
    buffers_dwt_tmp->V2.buffer_next = tmp;
}

void set_planar_input_pointers(uint32_t line_idx, const void* plane_buffer_in[13], struct PictureControlSet* pcs_ptr,
                               uint32_t comp) {
    const uint8_t* buffer_in_base_addr = pcs_ptr->enc_input.image.data_yuv[comp];
    const uint32_t plane_stride = (uint32_t)pcs_ptr->enc_input.image.stride[comp];
    const uint32_t pixel_size = pcs_ptr->enc_common->bit_depth == 8 ? sizeof(uint8_t) : sizeof(uint16_t);
    if (pcs_ptr->enc_common->pi.components[comp].decom_v == 0) {
        plane_buffer_in[0] = buffer_in_base_addr + pixel_size * line_idx * plane_stride;
    }
    else if (pcs_ptr->enc_common->pi.components[comp].decom_v == 1) {
        // Guard subtraction to prevent unsigned integer underflow when line_idx < offset.
        // Unset entries remain NULL; the caller (DWT precalculate) skips them via its own line_idx check.
        if (line_idx >= 2)
            plane_buffer_in[0] = buffer_in_base_addr + pixel_size * (line_idx - 2) * plane_stride;
        if (line_idx >= 1)
            plane_buffer_in[1] = buffer_in_base_addr + pixel_size * (line_idx - 1) * plane_stride;
        plane_buffer_in[2] = buffer_in_base_addr + pixel_size * (line_idx - 0) * plane_stride;
        plane_buffer_in[3] = buffer_in_base_addr + pixel_size * (line_idx + 1) * plane_stride;
        plane_buffer_in[4] = buffer_in_base_addr + pixel_size * (line_idx + 2) * plane_stride;
    }
    else if (pcs_ptr->enc_common->pi.components[comp].decom_v == 2) {
        // Guard subtraction to prevent unsigned integer underflow when line_idx < offset.
        // Unset entries remain NULL; the caller (DWT precalculate) skips them via its own line_idx check.
        if (line_idx >= 6)
            plane_buffer_in[0] = buffer_in_base_addr + pixel_size * (line_idx - 6) * plane_stride;
        if (line_idx >= 5)
            plane_buffer_in[1] = buffer_in_base_addr + pixel_size * (line_idx - 5) * plane_stride;
        if (line_idx >= 4)
            plane_buffer_in[2] = buffer_in_base_addr + pixel_size * (line_idx - 4) * plane_stride;
        if (line_idx >= 3)
            plane_buffer_in[3] = buffer_in_base_addr + pixel_size * (line_idx - 3) * plane_stride;
        if (line_idx >= 2)
            plane_buffer_in[4] = buffer_in_base_addr + pixel_size * (line_idx - 2) * plane_stride;
        if (line_idx >= 1)
            plane_buffer_in[5] = buffer_in_base_addr + pixel_size * (line_idx - 1) * plane_stride;
        plane_buffer_in[6] = buffer_in_base_addr + pixel_size * (line_idx - 0) * plane_stride;
        plane_buffer_in[7] = buffer_in_base_addr + pixel_size * (line_idx + 1) * plane_stride;
        plane_buffer_in[8] = buffer_in_base_addr + pixel_size * (line_idx + 2) * plane_stride;
        plane_buffer_in[9] = buffer_in_base_addr + pixel_size * (line_idx + 3) * plane_stride;
        plane_buffer_in[10] = buffer_in_base_addr + pixel_size * (line_idx + 4) * plane_stride;
        plane_buffer_in[11] = buffer_in_base_addr + pixel_size * (line_idx + 5) * plane_stride;
        plane_buffer_in[12] = buffer_in_base_addr + pixel_size * (line_idx + 6) * plane_stride;
    }
}

/* Encoder-side forward RCT (Cpih=1) prepass: for components 0,1,2, jointly NLT-scale and
 * RCT-transform every populated slot of the 13-line window set_planar_input_pointers()
 * already produces per component, matching the exact windowing V0/V1/V2 already use.
 * rct_scaled_lines must hold room for 3 * 13 * width int32 (see GcStageProcess.h).
 * rct_lines_out[c][slot] is left NULL wherever the source pointer for that slot is NULL
 * (i.e. out of range), so callers fall back to nlt_input_scaling_line() unconditionally in
 * that case - identical to the RCT-disabled path. */
void mct_forward_rct_prepass_planar(struct PictureControlSet* pcs_ptr, uint32_t line_idx, int32_t* rct_scaled_lines,
                                    int32_t rct_scaled_lines_tag[13], uint64_t* rct_scaled_lines_frame,
                                    const int32_t* rct_lines_out[MAX_COMPONENTS_NUM][13]) {
    svt_jpeg_xs_encoder_common_t* enc_common = pcs_ptr->enc_common;
    const uint32_t plane_width = enc_common->pi.components[0].width; //Uniform across comps 0,1,2 when Cpih=1 is allowed.
    const uint32_t plane_height = enc_common->pi.components[0].height;
    const uint8_t input_bit_depth = (uint8_t)enc_common->bit_depth;
    //Window-relative slot k's absolute line index is line_idx + (k - center); matches
    //set_planar_input_pointers()'s own per-decom_v offset table.
    const int32_t decom_v = (int32_t)enc_common->pi.components[0].decom_v;
    const int32_t center = decom_v == 2 ? 6 : (decom_v == 1 ? 2 : 0);

    //Absolute line indices repeat every frame - invalidate the whole cache on frame change,
    //otherwise a later frame could reuse an earlier frame's RCT'd data for the same line index.
    if (*rct_scaled_lines_frame != pcs_ptr->frame_number) {
        for (uint32_t k = 0; k < 13; k++) {
            rct_scaled_lines_tag[k] = -1;
        }
        *rct_scaled_lines_frame = pcs_ptr->frame_number;
    }

    const void* raw_ptrs[3][13] = {{0}};
    for (uint32_t c = 0; c < 3; c++) {
        set_planar_input_pointers(line_idx, raw_ptrs[c], pcs_ptr, c);
    }

    for (uint32_t k = 0; k < 13; k++) {
        //Guaranteed >= 0 when raw_ptrs[c][k] is non-NULL: set_planar_input_pointers's own
        //underflow guard already confirmed line_idx >= (center - k) in that case. But
        //set_planar_input_pointers has NO upper-bound guard - the "forward-looking" slots
        //(k > center) are set unconditionally even past the end of the image; callers apply
        //their own `line_idx + N < plane_height` check before using those slots, which this
        //prepass must replicate too, or it reads past the end of the input image buffer for
        //the last precinct(s) of a frame.
        const int32_t abs_line_idx = (int32_t)line_idx + ((int32_t)k - center);
        const uint8_t in_bounds = raw_ptrs[0][k] && raw_ptrs[1][k] && raw_ptrs[2][k] && abs_line_idx >= 0 &&
            (uint32_t)abs_line_idx < plane_height;
        if (in_bounds) {
            const uint32_t ring = (uint32_t)abs_line_idx % 13;

            int32_t* dst0 = rct_scaled_lines + ((size_t)0 * 13 + ring) * plane_width;
            int32_t* dst1 = rct_scaled_lines + ((size_t)1 * 13 + ring) * plane_width;
            int32_t* dst2 = rct_scaled_lines + ((size_t)2 * 13 + ring) * plane_width;

            if (rct_scaled_lines_tag[ring] != abs_line_idx) {
                if (enc_common->picture_header_dynamic.hdr_Tnlt == 0 && input_bit_depth <= 8 &&
                    linear_input_scaling_rct_8bit != linear_input_scaling_rct_8bit_c) {
                    const uint8_t shift_in = (uint8_t)(enc_common->picture_header_dynamic.hdr_Bw - input_bit_depth);
                    const int32_t offset_in = 1 << (enc_common->picture_header_dynamic.hdr_Bw - 1);
                    linear_input_scaling_rct_8bit((const uint8_t*)raw_ptrs[0][k],
                                                  (const uint8_t*)raw_ptrs[1][k],
                                                  (const uint8_t*)raw_ptrs[2][k],
                                                  dst0,
                                                  dst1,
                                                  dst2,
                                                  plane_width,
                                                  shift_in,
                                                  offset_in);
                }
                else {
                    nlt_input_scaling_line(
                        raw_ptrs[0][k], dst0, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
                    nlt_input_scaling_line(
                        raw_ptrs[1][k], dst1, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
                    nlt_input_scaling_line(
                        raw_ptrs[2][k], dst2, plane_width, &enc_common->picture_header_dynamic, input_bit_depth);
                    forward_rct_line_rtcd(dst0, dst1, dst2, plane_width);
                }
                rct_scaled_lines_tag[ring] = abs_line_idx;
            }

            rct_lines_out[0][k] = dst0;
            rct_lines_out[1][k] = dst1;
            rct_lines_out[2][k] = dst2;
        }
        else {
            rct_lines_out[0][k] = NULL;
            rct_lines_out[1][k] = NULL;
            rct_lines_out[2][k] = NULL;
        }
    }
    for (uint32_t k = 0; k < 13; k++) {
        rct_lines_out[3][k] = NULL; //4th component (if any) is never RCT-eligible.
    }
}

//packed 8bit rgb -> planar 8bit rgb, aka ffmpeg  RGB24 -> RGBP
void convert_packed_to_planar_rgb_8bit_c(const void* in_rgb, void* out_comp1, void* out_comp2, void* out_comp3,
                                         uint32_t line_width) {
    const uint8_t* in = in_rgb;
    uint8_t* out_c1 = out_comp1;
    uint8_t* out_c2 = out_comp2;
    uint8_t* out_c3 = out_comp3;

    for (uint32_t pix = 0; pix < line_width; pix++) {
        out_c1[pix] = in[0];
        out_c2[pix] = in[1];
        out_c3[pix] = in[2];
        in += 3;
    }
}

//packed 16bit rgb -> planar 16bit rgb, aka ffmpeg  RGB48 -> RGBP10le
void convert_packed_to_planar_rgb_16bit_c(const void* in_rgb, void* out_comp1, void* out_comp2, void* out_comp3,
                                          uint32_t line_width) {
    const uint16_t* in = in_rgb;
    uint16_t* out_c1 = out_comp1;
    uint16_t* out_c2 = out_comp2;
    uint16_t* out_c3 = out_comp3;

    for (uint32_t pix = 0; pix < line_width; pix++) {
        out_c1[pix] = in[0];
        out_c2[pix] = in[1];
        out_c3[pix] = in[2];
        in += 3;
    }
}

/* Bytes from one line of the packed input picture to the next: stride[0] is in samples, or in 32-bit words for V210. */
static size_t packed_line_bytes(const struct PictureControlSet* pcs_ptr) {
    const size_t stride = pcs_ptr->enc_input.image.stride[0];
    if (pcs_ptr->enc_common->colour_format == COLOUR_FORMAT_PACKED_V210) {
        return stride * sizeof(uint32_t);
    }
    return stride * (pcs_ptr->enc_common->bit_depth == 8 ? sizeof(uint8_t) : sizeof(uint16_t));
}

void set_packed_input_pointers_precalc(uint32_t line_idx, void* plane_buffer_in[3][13], struct PictureControlSet* pcs_ptr,
                                       void* buffer_tmp, convert_fn packed_to_planar_fn) {
    const uint8_t* buffer_in_base_addr = pcs_ptr->enc_input.image.data_yuv[0];
    const size_t line_bytes = packed_line_bytes(pcs_ptr);
    const uint32_t pixel_size = pcs_ptr->enc_common->bit_depth == 8 ? sizeof(uint8_t) : sizeof(uint16_t);
    uint32_t plane_height = pcs_ptr->enc_common->pi.components[0].height;
    uint32_t plane_width = pcs_ptr->enc_common->pi.components[0].width;

    if (pcs_ptr->enc_common->pi.decom_v == 0) {
        return;
    }
    else if (pcs_ptr->enc_common->pi.decom_v == 1) {
        plane_buffer_in[0][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 0 * pixel_size;
        plane_buffer_in[1][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 1 * pixel_size;
        plane_buffer_in[2][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 2 * pixel_size;

        plane_buffer_in[0][1] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 3 * pixel_size;
        plane_buffer_in[1][1] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 4 * pixel_size;
        plane_buffer_in[2][1] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 5 * pixel_size;

        plane_buffer_in[0][2] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 6 * pixel_size;
        plane_buffer_in[1][2] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 7 * pixel_size;
        plane_buffer_in[2][2] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 8 * pixel_size;

        if (line_idx > 0) {
            assert(line_idx >= 2);
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 2) * line_bytes,
                                plane_buffer_in[0][0],
                                plane_buffer_in[1][0],
                                plane_buffer_in[2][0],
                                plane_width);
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 1) * line_bytes,
                                plane_buffer_in[0][1],
                                plane_buffer_in[1][1],
                                plane_buffer_in[2][1],
                                plane_width);
        }
        packed_to_planar_fn(buffer_in_base_addr + (line_idx - 0) * line_bytes,
                            plane_buffer_in[0][2],
                            plane_buffer_in[1][2],
                            plane_buffer_in[2][2],
                            plane_width);
    }
    else if (pcs_ptr->enc_common->pi.decom_v == 2) {
        plane_buffer_in[0][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 0 * pixel_size;
        plane_buffer_in[1][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 1 * pixel_size;
        plane_buffer_in[2][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 2 * pixel_size;

        plane_buffer_in[0][1] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 3 * pixel_size;
        plane_buffer_in[1][1] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 4 * pixel_size;
        plane_buffer_in[2][1] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 5 * pixel_size;

        plane_buffer_in[0][2] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 6 * pixel_size;
        plane_buffer_in[1][2] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 7 * pixel_size;
        plane_buffer_in[2][2] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 8 * pixel_size;

        plane_buffer_in[0][3] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 9 * pixel_size;
        plane_buffer_in[1][3] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 10 * pixel_size;
        plane_buffer_in[2][3] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 11 * pixel_size;

        plane_buffer_in[0][4] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 12 * pixel_size;
        plane_buffer_in[1][4] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 13 * pixel_size;
        plane_buffer_in[2][4] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 14 * pixel_size;

        plane_buffer_in[0][5] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 15 * pixel_size;
        plane_buffer_in[1][5] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 16 * pixel_size;
        plane_buffer_in[2][5] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 17 * pixel_size;

        plane_buffer_in[0][6] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 18 * pixel_size;
        plane_buffer_in[1][6] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 19 * pixel_size;
        plane_buffer_in[2][6] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 20 * pixel_size;

        plane_buffer_in[0][7] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 21 * pixel_size;
        plane_buffer_in[1][7] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 22 * pixel_size;
        plane_buffer_in[2][7] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 23 * pixel_size;

        plane_buffer_in[0][8] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 24 * pixel_size;
        plane_buffer_in[1][8] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 25 * pixel_size;
        plane_buffer_in[2][8] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 26 * pixel_size;

        if (line_idx >= 6) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 6) * line_bytes,
                                plane_buffer_in[0][0],
                                plane_buffer_in[1][0],
                                plane_buffer_in[2][0],
                                plane_width);
        }
        if (line_idx >= 5) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 5) * line_bytes,
                                plane_buffer_in[0][1],
                                plane_buffer_in[1][1],
                                plane_buffer_in[2][1],
                                plane_width);
        }
        if (line_idx >= 4) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 4) * line_bytes,
                                plane_buffer_in[0][2],
                                plane_buffer_in[1][2],
                                plane_buffer_in[2][2],
                                plane_width);
        }
        if (line_idx >= 3) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 3) * line_bytes,
                                plane_buffer_in[0][3],
                                plane_buffer_in[1][3],
                                plane_buffer_in[2][3],
                                plane_width);
        }
        if (line_idx >= 2) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 2) * line_bytes,
                                plane_buffer_in[0][4],
                                plane_buffer_in[1][4],
                                plane_buffer_in[2][4],
                                plane_width);
        }
        if (line_idx >= 1) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx - 1) * line_bytes,
                                plane_buffer_in[0][5],
                                plane_buffer_in[1][5],
                                plane_buffer_in[2][5],
                                plane_width);
        }
        packed_to_planar_fn(buffer_in_base_addr + (line_idx - 0) * line_bytes,
                            plane_buffer_in[0][6],
                            plane_buffer_in[1][6],
                            plane_buffer_in[2][6],
                            plane_width);
        if (line_idx + 1 < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 1) * line_bytes,
                                plane_buffer_in[0][7],
                                plane_buffer_in[1][7],
                                plane_buffer_in[2][7],
                                plane_width);
        }
        if (line_idx + 2 < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 2) * line_bytes,
                                plane_buffer_in[0][8],
                                plane_buffer_in[1][8],
                                plane_buffer_in[2][8],
                                plane_width);
        }
    }
}

void set_packed_input_pointers_calc(uint32_t line_idx, void* plane_buffer_in[3][13], struct PictureControlSet* pcs_ptr,
                                    void* buffer_tmp, convert_fn packed_to_planar_fn) {
    const uint8_t* buffer_in_base_addr = pcs_ptr->enc_input.image.data_yuv[0];
    const size_t line_bytes = packed_line_bytes(pcs_ptr);
    const uint32_t pixel_size = pcs_ptr->enc_common->bit_depth == 8 ? sizeof(uint8_t) : sizeof(uint16_t);
    uint32_t plane_height = pcs_ptr->enc_common->pi.components[0].height;
    uint32_t plane_width = pcs_ptr->enc_common->pi.components[0].width;

    if (pcs_ptr->enc_common->pi.decom_v == 0) {
        plane_buffer_in[0][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 0 * pixel_size;
        plane_buffer_in[1][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 1 * pixel_size;
        plane_buffer_in[2][0] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 2 * pixel_size;
        packed_to_planar_fn(buffer_in_base_addr + line_idx * line_bytes,
                            plane_buffer_in[0][0],
                            plane_buffer_in[1][0],
                            plane_buffer_in[2][0],
                            plane_width);
    }
    else if (pcs_ptr->enc_common->pi.decom_v == 1) {
        plane_buffer_in[0][3] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 0 * pixel_size;
        plane_buffer_in[1][3] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 1 * pixel_size;
        plane_buffer_in[2][3] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 2 * pixel_size;

        plane_buffer_in[0][4] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 3 * pixel_size;
        plane_buffer_in[1][4] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 4 * pixel_size;
        plane_buffer_in[2][4] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 5 * pixel_size;

        if ((line_idx + 1) < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 1) * line_bytes,
                                plane_buffer_in[0][3],
                                plane_buffer_in[1][3],
                                plane_buffer_in[2][3],
                                plane_width);
        }

        if ((line_idx + 2) < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 2) * line_bytes,
                                plane_buffer_in[0][4],
                                plane_buffer_in[1][4],
                                plane_buffer_in[2][4],
                                plane_width);
        }
    }
    else if (pcs_ptr->enc_common->pi.decom_v == 2) {
        plane_buffer_in[0][9] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 0 * pixel_size;
        plane_buffer_in[1][9] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 1 * pixel_size;
        plane_buffer_in[2][9] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 2 * pixel_size;

        plane_buffer_in[0][10] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 3 * pixel_size;
        plane_buffer_in[1][10] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 4 * pixel_size;
        plane_buffer_in[2][10] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 5 * pixel_size;

        plane_buffer_in[0][11] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 6 * pixel_size;
        plane_buffer_in[1][11] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 7 * pixel_size;
        plane_buffer_in[2][11] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 8 * pixel_size;

        plane_buffer_in[0][12] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 9 * pixel_size;
        plane_buffer_in[1][12] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 10 * pixel_size;
        plane_buffer_in[2][12] = (uint8_t*)buffer_tmp + pcs_ptr->enc_common->pi.width * 11 * pixel_size;

        if ((line_idx + 3) < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 3) * line_bytes,
                                plane_buffer_in[0][9],
                                plane_buffer_in[1][9],
                                plane_buffer_in[2][9],
                                plane_width);
        }
        if ((line_idx + 4) < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 4) * line_bytes,
                                plane_buffer_in[0][10],
                                plane_buffer_in[1][10],
                                plane_buffer_in[2][10],
                                plane_width);
        }
        if ((line_idx + 5) < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 5) * line_bytes,
                                plane_buffer_in[0][11],
                                plane_buffer_in[1][11],
                                plane_buffer_in[2][11],
                                plane_width);
        }
        if ((line_idx + 6) < plane_height) {
            packed_to_planar_fn(buffer_in_base_addr + (line_idx + 6) * line_bytes,
                                plane_buffer_in[0][12],
                                plane_buffer_in[1][12],
                                plane_buffer_in[2][12],
                                plane_width);
        }
    }
}

void precinct_calculate_data(struct PictureControlSet* pcs_ptr, precinct_enc_t* precinct, PackInput_t* pack_input,
                             struct precinct_calc_dwt_buff_tmp* buffers_dwt_tmp,
                             struct precinct_calc_dwt_buff_per_component* buffers_dwt_per_component, uint32_t prec_idx_in_slice) {
    svt_jpeg_xs_encoder_common_t* enc_common = pcs_ptr->enc_common;
    pi_t* pi = &enc_common->pi;
    /* Reuse live V1/V2 DWT carry-over buffers across a slice boundary when this worker just
     * finished precinct->prec_idx - 1 of the exact same frame (verified by frame_number, pcs_ptr,
     * and data_yuv[0] to guard against recycled PCS objects or reconfigured frames). */
    const uint8_t can_reuse_dwt_state = (enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY) &&
        buffers_dwt_per_component->state_valid && (buffers_dwt_per_component->state_frame_number == pcs_ptr->frame_number) &&
        (buffers_dwt_per_component->state_pcs == pcs_ptr) &&
        (buffers_dwt_per_component->state_data_yuv0 == pcs_ptr->enc_input.image.data_yuv[0]) &&
        (buffers_dwt_per_component->state_next_prec_idx == precinct->prec_idx);

    //packed input image support
    if (pcs_ptr->enc_common->colour_format > COLOUR_FORMAT_PACKED_MIN &&
        pcs_ptr->enc_common->colour_format < COLOUR_FORMAT_PACKED_MAX) {
        convert_fn packed_to_planar_fn = pcs_ptr->enc_common->colour_format == COLOUR_FORMAT_PACKED_V210
            ? convert_packed_to_planar_v210
            : (pcs_ptr->enc_common->bit_depth == 8 ? convert_packed_to_planar_rgb_8bit : convert_packed_to_planar_rgb_16bit);

        const uint32_t line_idx = precinct->prec_idx * pi->components[0].precinct_height;
        void* plane_buffer_in[3][13] = {0};
        const int32_t* no_rct_lines[13] = {0}; //Encoder-side RCT (Cpih=1) is planar-only; packed input never has precomputed lines.
        if (prec_idx_in_slice == 0 && pi->decom_v != 0 && !can_reuse_dwt_state) {
            set_packed_input_pointers_precalc(
                line_idx, plane_buffer_in, pcs_ptr, buffers_dwt_tmp->buffer_unpacked_color_formats, packed_to_planar_fn);

            for (uint32_t c = 0; c < pi->comps_num; ++c) {
                if (pi->components[c].decom_v == 1) {
                    precinct_component_calculate_dwt_V1_precalculate_slice(pcs_ptr,
                                                                           c,
                                                                           precinct->prec_idx,
                                                                           buffers_dwt_tmp,
                                                                           buffers_dwt_per_component,
                                                                           (const void**)plane_buffer_in[c],
                                                                           no_rct_lines);
                }
                else if (pi->components[c].decom_v == 2) {
                    precinct_component_calculate_dwt_V2_precalculate_slice(pcs_ptr,
                                                                           c,
                                                                           precinct->prec_idx,
                                                                           buffers_dwt_tmp,
                                                                           buffers_dwt_per_component,
                                                                           (const void**)plane_buffer_in[c],
                                                                           no_rct_lines);
                }
            }
        }

        set_packed_input_pointers_calc(
            line_idx, plane_buffer_in, pcs_ptr, buffers_dwt_tmp->buffer_unpacked_color_formats, packed_to_planar_fn);
        for (uint32_t c = 0; c < pi->comps_num; ++c) {
            if (pi->components[c].decom_v == 0) {
                precinct_component_calculate_dwt_V0(
                    pcs_ptr, precinct, c, buffers_dwt_tmp, (const void*)plane_buffer_in[c][0], NULL);
            }
            else if (pi->components[c].decom_v == 1) {
                precinct_component_calculate_dwt_V1(pcs_ptr,
                                                    c,
                                                    precinct->prec_idx,
                                                    (uint16_t*)precinct->coeff_buff_ptr_16bit[c],
                                                    buffers_dwt_tmp,
                                                    buffers_dwt_per_component,
                                                    (const void**)plane_buffer_in[c],
                                                    no_rct_lines);
            }
            else if (pi->components[c].decom_v == 2) {
                precinct_component_calculate_dwt_V2(pcs_ptr,
                                                    c,
                                                    precinct->prec_idx,
                                                    (uint16_t*)precinct->coeff_buff_ptr_16bit[c],
                                                    buffers_dwt_tmp,
                                                    buffers_dwt_per_component,
                                                    (const void**)plane_buffer_in[c],
                                                    no_rct_lines);
            }

            for (uint32_t b = 0; b < pi->components[c].bands_num; ++b) {
                struct band_data_enc* band = &(precinct->bands[c][b]);
                const uint32_t height_lines = precinct->p_info->b_info[c][b].height;
                const uint32_t width = precinct->p_info->b_info[c][b].width;
                const uint32_t gcli_width = precinct->p_info->b_info[c][b].gcli_width;
                for (uint32_t line_idx = 0; line_idx < height_lines; ++line_idx) {
                    if (pcs_ptr->enc_common->coding_significance &&
                        gc_precinct_stage_scalar_sigflags != gc_precinct_stage_scalar_sigflags_c) {
                        gc_precinct_stage_scalar_sigflags(band->lines_common[line_idx].gcli_data_ptr,
                                                          band->lines_common[line_idx].significance_data_max_ptr,
                                                          band->lines_common[line_idx].coeff_data_ptr_16bit,
                                                          width);
                    }
                    else {
                        gc_precinct_stage_scalar(band->lines_common[line_idx].gcli_data_ptr,
                                                 band->lines_common[line_idx].coeff_data_ptr_16bit,
                                                 pi->coeff_group_size,
                                                 width);
                        if (pcs_ptr->enc_common->coding_significance) {
                            //Precalculate Data Size
                            gc_precinct_sigflags_max(band->lines_common[line_idx].significance_data_max_ptr,
                                                     band->lines_common[line_idx].gcli_data_ptr,
                                                     pi->significance_group_size,
                                                     gcli_width);
                        }
                    }
                }
            }
        }
    } //planar input image support
    else {
        const int32_t* rct_lines[MAX_COMPONENTS_NUM][13] = {{0}};
        const uint8_t need_precalc = (enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY) && (prec_idx_in_slice == 0) &&
            !can_reuse_dwt_state;
        const uint32_t rct_line_idx = precinct->prec_idx * pi->components[0].precinct_height;
        const uint32_t rct_plane_height = pi->components[0].height;
        const uint8_t can_fuse_v2_rct8 = (enc_common->hdr_Cpih == 1) && (enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY) &&
            !need_precalc && (enc_common->picture_header_dynamic.hdr_Tnlt == 0) && (enc_common->bit_depth == 8) &&
            (pi->comps_num >= 3) && (pi->components[0].decom_v == 2) && (pi->components[1].decom_v == 2) &&
            (pi->components[2].decom_v == 2) && (rct_plane_height >= 7) && (rct_line_idx < 4 * ((rct_plane_height - 3) / 4)) &&
            (transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit != transform_vertical_loop_lf_hf_hf_line_x_rct_y_8bit_c) &&
            (transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit != transform_vertical_loop_lf_hf_hf_line_x_rct_diff_8bit_c);
        const uint8_t can_fuse_v2_rct16 = (enc_common->hdr_Cpih == 1) && (enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY) &&
            !need_precalc && (enc_common->picture_header_dynamic.hdr_Tnlt == 0) &&
            !enc_common->picture_header_dynamic.hdr_input_msb_aligned && (enc_common->bit_depth > 8) &&
            (enc_common->bit_depth <= 12) && (pi->comps_num >= 3) && (pi->components[0].decom_v == 2) &&
            (pi->components[1].decom_v == 2) && (pi->components[2].decom_v == 2) && (rct_plane_height >= 7) &&
            (rct_line_idx < 4 * ((rct_plane_height - 3) / 4)) &&
            (transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit != transform_vertical_loop_lf_hf_hf_line_x_rct_y_16bit_c) &&
            (transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit != transform_vertical_loop_lf_hf_hf_line_x_rct_diff_16bit_c);
        const uint8_t* rct_raw[3][5];
        const uint16_t* rct_raw16[3][5];
        if (can_fuse_v2_rct8) {
            for (uint32_t rc = 0; rc < 3; ++rc) {
                const uint8_t* base = (const uint8_t*)pcs_ptr->enc_input.image.data_yuv[rc];
                const size_t stride = (size_t)pcs_ptr->enc_input.image.stride[rc];
                for (uint32_t k = 0; k < 5; ++k) {
                    rct_raw[rc][k] = base + (size_t)(rct_line_idx + 2 + k) * stride;
                }
            }
        }
        else if (can_fuse_v2_rct16) {
            for (uint32_t rc = 0; rc < 3; ++rc) {
                const uint16_t* base = (const uint16_t*)pcs_ptr->enc_input.image.data_yuv[rc];
                const size_t stride = (size_t)pcs_ptr->enc_input.image.stride[rc];
                for (uint32_t k = 0; k < 5; ++k) {
                    rct_raw16[rc][k] = base + (size_t)(rct_line_idx + 2 + k) * stride;
                }
            }
        }
        else if (enc_common->hdr_Cpih == 1) {
            mct_forward_rct_prepass_planar(pcs_ptr,
                                           rct_line_idx,
                                           buffers_dwt_tmp->rct_scaled_lines,
                                           buffers_dwt_tmp->rct_scaled_lines_tag,
                                           &buffers_dwt_tmp->rct_scaled_lines_frame,
                                           rct_lines);
        }

        for (uint32_t c = 0; c < pi->comps_num; ++c) {
            if (can_fuse_v2_rct8 && c < 3) {
                const uint8_t shift_in = (uint8_t)(enc_common->picture_header_dynamic.hdr_Bw - enc_common->bit_depth);
                const int32_t offset_in = 1 << (enc_common->picture_header_dynamic.hdr_Bw - 1);
                transform_V0_ptr_t transform_V0_Hn_sub_1 = transform_V0_get_function_ptr(pi->components[c].decom_h - 1);
                transform_V2_Hx_precinct_input_rct8(&(pi->components[c]),
                                                    &(enc_common->pi_enc.components[c]),
                                                    transform_V0_Hn_sub_1,
                                                    pi->components[c].decom_h,
                                                    rct_line_idx,
                                                    pi->components[c].width,
                                                    rct_plane_height,
                                                    c,
                                                    rct_raw[0],
                                                    rct_raw[1],
                                                    rct_raw[2],
                                                    shift_in,
                                                    offset_in,
                                                    (uint16_t*)precinct->coeff_buff_ptr_16bit[c],
                                                    enc_common->picture_header_dynamic.hdr_Fq,
                                                    buffers_dwt_per_component->V2[c].buffer_prev,
                                                    buffers_dwt_tmp->V2.buffer_next,
                                                    buffers_dwt_per_component->V2[c].buffer_on_place,
                                                    buffers_dwt_tmp->buffer_tmp);
                int32_t* tmp = buffers_dwt_per_component->V2[c].buffer_prev;
                buffers_dwt_per_component->V2[c].buffer_prev = buffers_dwt_tmp->V2.buffer_next;
                buffers_dwt_tmp->V2.buffer_next = tmp;
            }
            else if (can_fuse_v2_rct16 && c < 3) {
                const uint8_t shift_in = (uint8_t)(enc_common->picture_header_dynamic.hdr_Bw - enc_common->bit_depth);
                const int32_t offset_in = 1 << (enc_common->picture_header_dynamic.hdr_Bw - 1);
                transform_V0_ptr_t transform_V0_Hn_sub_1 = transform_V0_get_function_ptr(pi->components[c].decom_h - 1);
                transform_V2_Hx_precinct_input_rct16(&(pi->components[c]),
                                                     &(enc_common->pi_enc.components[c]),
                                                     transform_V0_Hn_sub_1,
                                                     pi->components[c].decom_h,
                                                     rct_line_idx,
                                                     pi->components[c].width,
                                                     rct_plane_height,
                                                     c,
                                                     rct_raw16[0],
                                                     rct_raw16[1],
                                                     rct_raw16[2],
                                                     shift_in,
                                                     offset_in,
                                                     (uint8_t)enc_common->bit_depth,
                                                     (uint16_t*)precinct->coeff_buff_ptr_16bit[c],
                                                     enc_common->picture_header_dynamic.hdr_Fq,
                                                     buffers_dwt_per_component->V2[c].buffer_prev,
                                                     buffers_dwt_tmp->V2.buffer_next,
                                                     buffers_dwt_per_component->V2[c].buffer_on_place,
                                                     buffers_dwt_tmp->buffer_tmp);
                int32_t* tmp = buffers_dwt_per_component->V2[c].buffer_prev;
                buffers_dwt_per_component->V2[c].buffer_prev = buffers_dwt_tmp->V2.buffer_next;
                buffers_dwt_tmp->V2.buffer_next = tmp;
            }
            else {
                const void* plane_buffer_in[13] = {0};
                const uint32_t line_idx = precinct->prec_idx * pi->components[c].precinct_height;
                set_planar_input_pointers(line_idx, plane_buffer_in, pcs_ptr, c);

                if (need_precalc) {
                    //Precalculate only for first precinct in slice, then reuse common data for DWT
                    if (pi->components[c].decom_v == 1) {
                        precinct_component_calculate_dwt_V1_precalculate_slice(pcs_ptr,
                                                                               c,
                                                                               precinct->prec_idx,
                                                                               buffers_dwt_tmp,
                                                                               buffers_dwt_per_component,
                                                                               plane_buffer_in,
                                                                               rct_lines[c]);
                    }
                    else if (pi->components[c].decom_v == 2) {
                        precinct_component_calculate_dwt_V2_precalculate_slice(pcs_ptr,
                                                                               c,
                                                                               precinct->prec_idx,
                                                                               buffers_dwt_tmp,
                                                                               buffers_dwt_per_component,
                                                                               plane_buffer_in,
                                                                               rct_lines[c]);
                    }
                }

                if (pi->components[c].decom_v == 0) {
                    precinct_component_calculate_dwt_V0(
                        pcs_ptr, precinct, c, buffers_dwt_tmp, plane_buffer_in[0], rct_lines[c][0]);
                }
                else if (enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY) {
                    if (pi->components[c].decom_v == 1) {
                        precinct_component_calculate_dwt_V1(pcs_ptr,
                                                            c,
                                                            precinct->prec_idx,
                                                            (uint16_t*)precinct->coeff_buff_ptr_16bit[c],
                                                            buffers_dwt_tmp,
                                                            buffers_dwt_per_component,
                                                            plane_buffer_in,
                                                            rct_lines[c]);
                    }
                    else if (pi->components[c].decom_v == 2) {
                        precinct_component_calculate_dwt_V2(pcs_ptr,
                                                            c,
                                                            precinct->prec_idx,
                                                            (uint16_t*)precinct->coeff_buff_ptr_16bit[c],
                                                            buffers_dwt_tmp,
                                                            buffers_dwt_per_component,
                                                            plane_buffer_in,
                                                            rct_lines[c]);
                    }
                }
                else if (enc_common->cpu_profile == CPU_PROFILE_CPU) {
                    /*Sync with DWT threads.*/
                    if (pi->components[c].decom_v != 0) {
                        /*Acquire load on every iteration, including the first: when the DWT thread is
                          already ahead the semaphore is never waited on, so the load is the only thing
                          ordering this thread against the DWT thread's coefficient writes.*/
                        while (SVT_ATOMIC_LOAD32(&pack_input->sync_dwt_component_done_flag[c]) == 0) {
                            svt_jxs_block_on_semaphore(pack_input->sync_dwt_semaphore);
                        }
                    }
                }
            }

            for (uint32_t b = 0; b < pi->components[c].bands_num; ++b) {
                struct band_data_enc* band = &(precinct->bands[c][b]);
                const uint32_t height_lines = precinct->p_info->b_info[c][b].height;
                const uint32_t width = precinct->p_info->b_info[c][b].width;
                const uint32_t gcli_width = precinct->p_info->b_info[c][b].gcli_width;
                for (uint32_t line_idx = 0; line_idx < height_lines; ++line_idx) {
                    if (pcs_ptr->enc_common->coding_significance &&
                        gc_precinct_stage_scalar_sigflags != gc_precinct_stage_scalar_sigflags_c) {
                        gc_precinct_stage_scalar_sigflags(band->lines_common[line_idx].gcli_data_ptr,
                                                          band->lines_common[line_idx].significance_data_max_ptr,
                                                          band->lines_common[line_idx].coeff_data_ptr_16bit,
                                                          width);
                    }
                    else {
                        gc_precinct_stage_scalar(band->lines_common[line_idx].gcli_data_ptr,
                                                 band->lines_common[line_idx].coeff_data_ptr_16bit,
                                                 pi->coeff_group_size,
                                                 width);
                        if (pcs_ptr->enc_common->coding_significance) {
                            //Precalculate Data Size
                            gc_precinct_sigflags_max(band->lines_common[line_idx].significance_data_max_ptr,
                                                     band->lines_common[line_idx].gcli_data_ptr,
                                                     pi->significance_group_size,
                                                     gcli_width);
                        }
                    }
                }
            }
        }
    }
    if (enc_common->cpu_profile == CPU_PROFILE_LOW_LATENCY) {
        buffers_dwt_per_component->state_valid = 1;
        buffers_dwt_per_component->state_frame_number = pcs_ptr->frame_number;
        buffers_dwt_per_component->state_pcs = pcs_ptr;
        buffers_dwt_per_component->state_data_yuv0 = pcs_ptr->enc_input.image.data_yuv[0];
        buffers_dwt_per_component->state_next_prec_idx = precinct->prec_idx + 1;
    }
}

SvtJxsErrorType_t buffers_components_allocate(struct precinct_calc_dwt_buff_per_component* buffers_dwt_per_component, pi_t* pi) {
    buffers_dwt_per_component->state_valid = 0;
    uint8_t decom_V1_exist = 0;
    uint8_t decom_V2_exist = 0;
    for (uint32_t i = 0; i < pi->comps_num; ++i) {
        if (pi->components[i].decom_v == 1) {
            decom_V1_exist = 1;
        }
        else if (pi->components[i].decom_v == 2) {
            decom_V2_exist = 1;
        }
    }

    uint32_t c = 0;
    if (decom_V1_exist) {
        for (; c < pi->comps_num; ++c) {
            SVT_CALLOC_ALIGNED_ARRAY(buffers_dwt_per_component->V1[c].in_tmp_line_HF_prev, pi->width);
            SVT_CALLOC_ALIGNED_ARRAY(buffers_dwt_per_component->V1[c].line_first, pi->width);
        }
    }
    for (; c < MAX_COMPONENTS_NUM; ++c) {
        buffers_dwt_per_component->V1[c].in_tmp_line_HF_prev = NULL;
        buffers_dwt_per_component->V1[c].line_first = NULL;
    }

    c = 0;
    if (decom_V2_exist) {
        for (; c < pi->comps_num; ++c) {
            SVT_CALLOC_ALIGNED_ARRAY(buffers_dwt_per_component->V2[c].line_2, pi->width);
            SVT_CALLOC_ALIGNED_ARRAY(buffers_dwt_per_component->V2[c].buffer_prev, pi->width + 1);
            SVT_CALLOC_ALIGNED_ARRAY(buffers_dwt_per_component->V2[c].buffer_on_place, 3 * pi->width / 2);
        }
    }
    for (; c < MAX_COMPONENTS_NUM; ++c) {
        buffers_dwt_per_component->V2[c].line_2 = NULL;
        buffers_dwt_per_component->V2[c].buffer_prev = NULL;
        buffers_dwt_per_component->V2[c].buffer_on_place = NULL;
    }
    return SvtJxsErrorNone;
}

void buffers_components_free(struct precinct_calc_dwt_buff_per_component* buffers_dwt_per_component) {
    for (uint32_t c = 0; c < MAX_COMPONENTS_NUM; ++c) {
        SVT_FREE_ALIGNED(buffers_dwt_per_component->V1[c].in_tmp_line_HF_prev);
        SVT_FREE_ALIGNED(buffers_dwt_per_component->V1[c].line_first);
    }
    for (uint32_t c = 0; c < MAX_COMPONENTS_NUM; ++c) {
        SVT_FREE_ALIGNED(buffers_dwt_per_component->V2[c].line_2);
        SVT_FREE_ALIGNED(buffers_dwt_per_component->V2[c].buffer_prev);
        SVT_FREE_ALIGNED(buffers_dwt_per_component->V2[c].buffer_on_place);
    }
}
