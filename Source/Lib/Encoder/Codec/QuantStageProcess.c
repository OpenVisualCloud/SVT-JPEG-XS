/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#include "PictureControlSet.h"
#include "QuantStageProcess.h"
#include "common_dsp_rtcd.h"
#include "encoder_dsp_rtcd.h"
#include "Quant.h"
#include "PrecinctEnc.h"

void precinct_quantization(PictureControlSet *pcs_ptr, pi_t *pi, precinct_enc_t *precinct) {
    svt_jpeg_xs_encoder_common_t *enc_common = pcs_ptr->enc_common;
    for (uint32_t c = 0; c < pi->comps_num; ++c) {
        for (uint32_t b = 0; b < pi->components[c].bands_num; ++b) {
            struct band_data_enc *band = &precinct->bands[c][b];
            uint32_t height_lines = precinct->p_info->b_info[c][b].height;

            /*Skip quantization when gtli == 0 (no-op in-place) or when every group on a line
             * has gcli <= gtli (pack_size_data_bits == 0, so pack_data/pack_sign never read it).*/
            if (band->gtli) {
                const struct band_data_enc_cache *band_cache = band->cache_actual;
                for (uint32_t line = 0; line < height_lines; ++line) {
                    if (band_cache->lines[line].pack_size_data_bits == 0) {
                        continue;
                    }
                    quantization(band->lines_common[line].coeff_data_ptr_16bit,
                                 precinct->p_info->b_info[c][b].width,
                                 band->lines_common[line].gcli_data_ptr,
                                 pi->coeff_group_size,
                                 band->gtli,
                                 enc_common->picture_header_dynamic.hdr_Qpih);
                }
            }
        }
    }
}
