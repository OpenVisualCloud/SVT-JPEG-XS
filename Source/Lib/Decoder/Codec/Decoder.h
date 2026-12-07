/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#ifndef _JPEGXS_DECODER_H_
#define _JPEGXS_DECODER_H_
#include "Pi.h"
#include "SvtJpegxsDec.h"
#include "Definitions.h"
#include "Threads/SvtThreads.h"

#define MAX_PRECINCT_IN_LINE (130)

typedef struct svt_jpeg_xs_decoder_common {
    pi_t pi; /* Picture Information */
    picture_header_const_t picture_header_const;
    // Temporary frame buffers for the whole-frame colour transform path (hdr_Cpih && !rct_per_precinct)
    int32_t* buffer_tmp_cpih[MAX_COMPONENTS_NUM];
    // RCT (hdr_Cpih == 1) on components 0-2 with identical geometry is applied line by line
    // right after the IDWT of each precinct, the same way as the non-transformed path.
    uint8_t rct_per_precinct;
    // V210 output (svt_jpeg_xs_decoder_api_t::output_packed_format): each output line is packed from
    // the same line of components 0-2.
    uint8_t output_v210;
    // rct_per_precinct or output_v210: components 0-2 are inverse wavelet transformed precinct by
    // precinct together, each with its own IDWT buffers, and each finished line is written from all three.
    uint8_t joint_output_lines;

    // max_frame_bitstream_size is used only when packetization_mode is enabled
    uint32_t max_frame_bitstream_size;
    uint8_t output_bit_depth_msb_aligned;
    // Colour format reported to the caller, set by svt_jpeg_xs_dec_init_common()
    ColourFormat_t format;
} svt_jpeg_xs_decoder_common_t;

typedef struct svt_jpeg_xs_decoder_thread_context {
    precinct_t* precincts_top[MAX_PRECINCT_IN_LINE];
    int32_t* precinct_components_tmp_buffer[MAX_COMPONENTS_NUM];
    int32_t* precinct_idwt_tmp_buffer[MAX_COMPONENTS_NUM];
    int32_t* rct_tmp_buffer; /* 3 lines, used only when joint_output_lines */
    /* Tracks the live IDWT ring-buffer state held in precinct_{components,idwt}_tmp_buffer
     * so a thread decoding consecutive slices of the same frame can continue directly
     * across the slice boundary without recalculating the prior two precincts. */
    const struct svt_jpeg_xs_decoder_instance* idwt_state_ctx;
    uint64_t idwt_state_gen;
    uint32_t idwt_state_next_precinct;
} svt_jpeg_xs_decoder_thread_context;

/*TODO Decoder instance Per frame, rename to decoder per frame.*/
typedef struct svt_jpeg_xs_decoder_instance {
    svt_jpeg_xs_decoder_common_t* dec_common; /* Pointer to global decoder common*/
    picture_header_dynamic_t picture_header_dynamic;

    /*
Band coefficients location in memory:
            _______________________
           |  comp-0, band0        | <- 0 * precincts_line_coeff_size + precincts_line_coeff_comp_offset[0]
           |  comp-0, band1        |
           |  comp-0, band2        |
           |  comp-0, band3        |
           |  comp-0, band4        |
           |  comp-0, band5        |
precinct 0 |  comp-0, band6        |
           |  comp-0, band7-line0  |
           |  comp-0, band7-line1  |
           |  comp-0, band8-line0  |
           |  comp-0, band8-line1  |
           |  comp-0, band9-line0  |
           |  comp-0, band9-line1  |
************************************
           |  comp-n, band0        | <- 0 * precincts_line_coeff_size + precincts_line_coeff_comp_offset[n]
           |  comp-n, band1        |
           |  comp-n, band2        |
           |  comp-n, band3        |
           |  comp-n, band4        |
           |  comp-n, band5        |
precinct 0 |  comp-n, band6        |
           |  comp-n, band7-line0  |
           |  comp-n, band7-line1  |
           |  comp-n, band8-line0  |
           |  comp-n, band8-line1  |
           |  comp-n, band9-line0  |
           |  comp-n, band9-line1  |
************************************
************************************
           |  comp-n, band0        |<- X * precincts_line_coeff_size + precincts_line_coeff_comp_offset[n]
           |  comp-n, band1        |
           |  comp-n, band2        |
           |  comp-n, band3        |
           |  comp-n, band4        |
           |  comp-n, band5        |
precinct X |  comp-n, band6        |
           |  comp-n, band7-line0  |
           |  comp-n, band7-line1  |
           |  comp-n, band8-line0  |
           |  comp-n, band8-line1  |
           |  comp-n, band9-line0  |
           |  comp-n, band9-line1  |
            -----------------------
The buffer is ALVALUE aligned and each band block (all its lines in one precinct) is padded
to a multiple of ALVALUE bytes, so every block starts on a cache line: offsets are sums of
band_coeff_size_get() (Decoder.c), not of width * height_lines_num.
*/
    int16_t* coeff_buff_ptr_16bit;
    void* coeff_buff_alloc; /* what was allocated for coeff_buff_ptr_16bit, see svt_jpeg_xs_dec_instance_alloc() */
    uint32_t precincts_line_coeff_size;
    uint32_t precincts_line_coeff_comp_offset[MAX_COMPONENTS_NUM];
    /* Per (precinct_line_idx, comp) bitmask of non-zero unpacked band lines; bit (4*b + ypos). */
    uint64_t* precinct_band_nz_mask;

    uint32_t sync_output_frame_idx;
    uint32_t sync_num_slices_to_receive;
    uint64_t frame_num;
    uint64_t idwt_state_gen;
    svt_jpeg_xs_frame_t dec_input;

    /* Slice threads compute the IDWT across slice boundaries themselves (see
     * sync_boundary_arrivals). Otherwise the final thread does it once the slices on both
     * sides are decoded (see slices_decoded). */
    uint8_t sync_slices_idwt;
    /* Without sync_slices_idwt, one flag per slice, set by the final thread when it receives
     * the slice. Reset per frame. */
    uint32_t* slices_decoded;
    /* With sync_slices_idwt, one counter per slice boundary (slice_num - 1 of them, none
     * for a single slice): entry s is the boundary between slices s and s+1. Slice s
     * arrives when its own lines are done, slice s+1 once its first lines are unpacked;
     * whichever arrives second computes the IDWT of the first lines of slice s+1 (see
     * svt_jpeg_xs_decode_slice). Reset per frame. */
    uint32_t* sync_boundary_arrivals;

    //TODO: Used only by Final Thread. Can be moved to Final Thread context, or to Slice thread context in future solution.
    // Only index 0 is allocated unless joint_output_lines, which needs one per component.
    int32_t* precinct_idwt_tmp_buffer[MAX_COMPONENTS_NUM];
    int32_t* precinct_component_tmp_buffer[MAX_COMPONENTS_NUM];
    int32_t* rct_tmp_buffer; /* 3 lines, used only when joint_output_lines */

    // Buffer allocated only when packetization_mode is enabled
    uint8_t* frame_bitstream_ptr;
} svt_jpeg_xs_decoder_instance_t;

#ifdef __cplusplus
extern "C" {
#endif

SvtJxsErrorType_t svt_jpeg_xs_decoder_probe(const uint8_t* bitstream_buf, size_t codestream_size,
                                            picture_header_const_t* picture_header_const,
                                            picture_header_dynamic_t* picture_header_dynamic, uint32_t verbose);
ColourFormat_t svt_jpeg_xs_get_format_from_params(uint32_t comps_num, uint32_t sx[MAX_COMPONENTS_NUM],
                                                  uint32_t sy[MAX_COMPONENTS_NUM]);
/* Map a 4:4:4 format to its RGB variant for Cpih=1 streams (the inverse RCT always outputs
 * R, G, B). Any other format or Cpih value is returned unchanged. */
ColourFormat_t svt_jpeg_xs_get_rgb_format(ColourFormat_t format, uint8_t hdr_Cpih);

SvtJxsErrorType_t svt_jpeg_xs_dec_init_common(svt_jpeg_xs_decoder_common_t* dec_common,
                                              svt_jpeg_xs_image_config_t* out_image_config, proxy_mode_t proxy_mode,
                                              uint32_t verbose);

svt_jpeg_xs_decoder_instance_t* svt_jpeg_xs_dec_instance_alloc(svt_jpeg_xs_decoder_common_t* dec_common);
void svt_jpeg_xs_dec_instance_free(svt_jpeg_xs_decoder_instance_t* ctx);
svt_jpeg_xs_decoder_thread_context* svt_jpeg_xs_dec_thread_context_alloc(svt_jpeg_xs_decoder_common_t* dec_common);
void svt_jpeg_xs_dec_thread_context_free(svt_jpeg_xs_decoder_thread_context* ctx, pi_t* pi);

SvtJxsErrorType_t svt_jpeg_xs_decode_header(svt_jpeg_xs_decoder_instance_t* ctx, const uint8_t* bitstream_buf,
                                            size_t bitstream_buf_size, uint32_t* out_header_size, uint32_t verbose);
SvtJxsErrorType_t svt_jpeg_xs_decode_slice(svt_jpeg_xs_decoder_instance_t* ctx, svt_jpeg_xs_decoder_thread_context* thread_ctx,
                                           const uint8_t* bitstream_buf, size_t bitstream_buf_size, uint32_t slice,
                                           uint32_t* out_slice_size, svt_jpeg_xs_image_buffer_t* out, uint32_t verbose);

SvtJxsErrorType_t svt_jpeg_xs_decode_final(svt_jpeg_xs_decoder_instance_t* ctx, svt_jpeg_xs_image_buffer_t* out);

SvtJxsErrorType_t svt_jpeg_xs_decode_final_slice_overlap(svt_jpeg_xs_decoder_instance_t* ctx, svt_jpeg_xs_image_buffer_t* out,
                                                         uint32_t slice_idx);

#ifdef __cplusplus
}
#endif

#endif /*_JPEGXS_DECODER_H_*/
