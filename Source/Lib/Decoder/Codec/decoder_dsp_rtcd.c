/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

#define DECODER_RTCD_C
#include "decoder_dsp_rtcd.h"
#include "Dequant.h"
#include "Idwt.h"
#include "Mct.h"
#include "NltDec.h"
#include "Precinct.h"
#include "Packing.h"

#ifdef ARCH_X86_64
#include "Mct_avx2.h"
#include "Mct_avx512.h"
#include "Dwt53Decoder_AVX2.h"
#include "Dequant_SSE4.h"
#include "Dequant_avx2.h"
#include "NltDec_AVX2.h"
#include "UnPack_avx2.h"
#include "UnPack_avx512.h"
#include "idwt-avx512.h"
#include "UnPack_idwt_avx512_apx.h"
#include "NltDec_avx512.h"
#include "Dequant_avx512.h"
#endif /* ARCH_X86_64 */

#ifdef ARCH_AARCH64
#include "Dequant_neon.h"
#include "UnPack_neon.h"
#include "Idwt_neon.h"
#endif /* ARCH_AARCH64 */

/**************************************
 * Instruction Set Support
 **************************************/

#ifdef ARCH_X86_64
#define SET_FUNCTIONS_X86(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512) \
    if (((uintptr_t)NULL != (uintptr_t)mmx) && (flags & CPU_FLAGS_MMX))                           \
        ptr = mmx;                                                                                \
    if (((uintptr_t)NULL != (uintptr_t)sse) && (flags & CPU_FLAGS_SSE))                           \
        ptr = sse;                                                                                \
    if (((uintptr_t)NULL != (uintptr_t)sse2) && (flags & CPU_FLAGS_SSE2))                         \
        ptr = sse2;                                                                               \
    if (((uintptr_t)NULL != (uintptr_t)sse3) && (flags & CPU_FLAGS_SSE3))                         \
        ptr = sse3;                                                                               \
    if (((uintptr_t)NULL != (uintptr_t)ssse3) && (flags & CPU_FLAGS_SSSE3))                       \
        ptr = ssse3;                                                                              \
    if (((uintptr_t)NULL != (uintptr_t)sse4_1) && (flags & CPU_FLAGS_SSE4_1))                     \
        ptr = sse4_1;                                                                             \
    if (((uintptr_t)NULL != (uintptr_t)sse4_2) && (flags & CPU_FLAGS_SSE4_2))                     \
        ptr = sse4_2;                                                                             \
    if (((uintptr_t)NULL != (uintptr_t)avx) && (flags & CPU_FLAGS_AVX))                           \
        ptr = avx;                                                                                \
    if (((uintptr_t)NULL != (uintptr_t)avx2) && (flags & CPU_FLAGS_AVX2))                         \
        ptr = avx2;                                                                               \
    if (((uintptr_t)NULL != (uintptr_t)avx512) && (flags & CPU_FLAGS_AVX512F))                    \
        ptr = avx512;
#else /* ARCH_X86_64 */
#define SET_FUNCTIONS_X86(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512)
#endif /* ARCH_X86_64 */

#define SET_FUNCTIONS(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512)     \
    do {                                                                                          \
        if (check_pointer_was_set && ptr != 0) {                                                  \
            printf("Error: %s:%i: Pointer \"%s\" is set before!\n", __FILE__, __LINE__, #ptr);    \
            assert(0);                                                                            \
        }                                                                                         \
        if ((uintptr_t)NULL == (uintptr_t)c) {                                                    \
            printf("Error: %s:%i: Pointer \"%s\" on C is NULL!\n", __FILE__, __LINE__, #ptr);     \
            assert(0);                                                                            \
        }                                                                                         \
        ptr = c;                                                                                  \
        SET_FUNCTIONS_X86(ptr, c, mmx, sse, sse2, sse3, ssse3, sse4_1, sse4_2, avx, avx2, avx512) \
    } while (0)

/* Macros SET_* use local variable CPU_FLAGS flags and Bool
 * check_pointer_was_set */
#define SET_ONLY_C(ptr, c)                                  SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
#define SET_SSSE3(ptr, c, ssse3)                            SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, ssse3, 0, 0, 0, 0, 0)
#define SET_SSSE3_AVX2(ptr, c, ssse3, avx2)                 SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, ssse3, 0, 0, 0, avx2, 0)
#define SET_SSE41(ptr, c, sse4_1)                           SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, sse4_1, 0, 0, 0, 0)
#define SET_SSE41_AVX2(ptr, c, sse4_1, avx2)                SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, sse4_1, 0, 0, avx2, 0)
#define SET_SSE41_AVX2_AVX512(ptr, c, sse4_1, avx2, avx512) SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, sse4_1, 0, 0, avx2, avx512)
#define SET_AVX2(ptr, c, avx2)                              SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, 0, 0, 0, avx2, 0)
#define SET_AVX2_AVX512(ptr, c, avx2, avx512)               SET_FUNCTIONS(ptr, c, 0, 0, 0, 0, 0, 0, 0, 0, avx2, avx512)

/* Narrows a pointer already set by one of the macros above to its AArch64
 * implementation. Written as a separate line rather than as another column of
 * SET_FUNCTIONS because the two architectures are mutually exclusive: on x86
 * this expands to nothing, and on AArch64 the SET_* line above it has left the
 * pointer on the C implementation. */
#ifdef ARCH_AARCH64
#define SET_NEON(ptr, neon)                                               \
    if (((uintptr_t)NULL != (uintptr_t)neon) && (flags & CPU_FLAGS_NEON)) \
        ptr = neon;
#else /* ARCH_AARCH64 */
#define SET_NEON(ptr, neon)
#endif /* ARCH_AARCH64 */

void setup_decoder_rtcd_internal(CPU_FLAGS flags) {
    static RtcdTableState table_state;
    /** Should be done during library initialization,
      but for safe limiting cpu flags again. */
    const CPU_FLAGS host_flags = get_cpu_flags();
    flags &= host_flags;
#ifdef ARCH_X86_64
    /* The AVX-512 kernels are built with -mbmi2 for the whole directory, so
     * the compiler is free to emit those instructions anywhere in them, not
     * only where an intrinsic asks for them. Without a processor to back
     * them the whole tier has to stay unused.
     *
     * The test is on the host, not on the caller's request: a caller built
     * against an older header passes a mask with these bits clear, and it must
     * not lose AVX-512 on hardware that supports it. */
    const CPU_FLAGS avx512_req =
        CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT | CPU_FLAGS_AVX512BW | CPU_FLAGS_AVX512DQ | CPU_FLAGS_AVX512VL;
    if ((host_flags & avx512_req) != avx512_req) {
        flags &= ~(CPU_FLAGS)CPU_FLAGS_AVX512F;
    }
#endif
    // to use C: flags=0

    /* The table is process-wide, and another encoder or decoder can be using it. See svt_jxs_rtcd_begin_fill. */
    if (!svt_jxs_rtcd_begin_fill(&table_state, flags)) {
        return;
    }
    /* Avoid check that pointer is set double, after first setup. */
    const uint8_t check_pointer_was_set = !table_state.filled;

    SET_SSE41_AVX2_AVX512(dequant, dequant_c, dequant_sse4_1, dequant_avx2, dequant_avx512);
    SET_NEON(dequant, dequant_neon);
    SET_AVX2_AVX512(dequant_inv_sign, dequant_inv_sign_c, dequant_inv_sign_avx2, dequant_inv_sign_avx512);
    SET_AVX2(linear_output_scaling_8bit, linear_output_scaling_8bit_c, linear_output_scaling_8bit_avx2);
    SET_AVX2_AVX512(linear_output_scaling_8bit_line,
                    linear_output_scaling_8bit_line_c,
                    linear_output_scaling_8bit_line_avx2,
                    linear_output_scaling_8bit_line_avx512);
    SET_AVX2(linear_output_scaling_16bit, linear_output_scaling_16bit_c, linear_output_scaling_16bit_avx2);
    SET_AVX2_AVX512(linear_output_scaling_16bit_line,
                    linear_output_scaling_16bit_line_c,
                    linear_output_scaling_16bit_line_avx2,
                    linear_output_scaling_16bit_line_avx512);
    SET_AVX2_AVX512(linear_output_scaling_16bit_line_msb,
                    linear_output_scaling_16bit_line_msb_c,
                    linear_output_scaling_16bit_line_msb_avx2,
                    linear_output_scaling_16bit_line_msb_avx512);
    SET_AVX2_AVX512(linear_output_scaling_v210_line,
                    linear_output_scaling_v210_line_c,
                    linear_output_scaling_v210_line_avx2,
                    linear_output_scaling_v210_line_avx512);

    SET_AVX2_AVX512(inv_sign, inv_sign_c, inv_sign_avx2, inv_sign_avx512);
    SET_AVX2_AVX512(inverse_rct, inverse_rct_c, inverse_rct_avx2, inverse_rct_avx512);
    SET_AVX2_AVX512(inverse_rct_output_8bit_line,
                    inverse_rct_output_8bit_line_c,
                    inverse_rct_output_8bit_line_avx2,
                    inverse_rct_output_8bit_line_avx512);
    SET_AVX2_AVX512(inverse_rct_output_16bit_line,
                    inverse_rct_output_16bit_line_c,
                    inverse_rct_output_16bit_line_avx2,
                    inverse_rct_output_16bit_line_avx512);
    SET_AVX2_AVX512(unpack_data, unpack_data_c, unpack_data_avx2, unpack_data_avx512);
    unpack_data_dequant_inv_sign = NULL;
#ifdef ARCH_X86_64
    /* Decoder data-unpack dispatch beyond the baseline AVX2/AVX-512 kernels:
     * - AVX2 + BMI2 + POPCNT: replaces nibble-split-and-movemask with GPR BMI2 PEXT (4 instructions
     *   per group) plus L1-hot AVX2 dequant/inv_sign. When GFNI is also present, uses 256-bit VEX
     *   GFNI 4-group bit-transpose for dense blocks with BMI2 PEXT fallback for sparse blocks.
     * - AVX-512 + BMI2 + POPCNT + GFNI + AVX512_VBMI/VBMI2: 512-bit 8-group VPERMB + GFNI
     *   bit-transpose with fused deadzone dequantization and sign restoration.
     * - AVX-512 + BMI2 + POPCNT without GFNI+VBMI2 (e.g. Skylake-X / Cascade Lake): keeps the AVX-512
     *   standalone unpack_data and uses the AVX2+GFNI or BMI2+AVX2 fused unpack+dequant kernel when
     *   deadzone fusion applies.
     * Every extension is checked against host_flags (not only caller-requested flags) so older
     * callers still benefit safely on capable hardware while incapable hosts never execute them. */
    const CPU_FLAGS unpack_bmi2_req = CPU_FLAGS_BMI2 | CPU_FLAGS_POPCNT;
    if ((flags & CPU_FLAGS_AVX2) && !(flags & CPU_FLAGS_AVX512F) && (host_flags & unpack_bmi2_req) == unpack_bmi2_req) {
        if (host_has_gfni()) {
            unpack_data = unpack_data_avx2_gfni;
            unpack_data_dequant_inv_sign = unpack_data_dequant_inv_sign_avx2_gfni;
        }
        else {
            unpack_data = unpack_data_avx2_bmi2;
            unpack_data_dequant_inv_sign = unpack_data_dequant_inv_sign_avx2_bmi2;
        }
    }
    if ((flags & CPU_FLAGS_AVX512F) && (host_flags & unpack_bmi2_req) == unpack_bmi2_req) {
        if (host_has_gfni() && host_has_avx512_vbmi2()) {
            unpack_data = unpack_data_avx512_gfni;
            unpack_data_dequant_inv_sign = unpack_data_dequant_inv_sign_avx512_gfni;
        }
        else if ((host_flags & CPU_FLAGS_AVX2) && host_has_gfni()) {
            unpack_data_dequant_inv_sign = unpack_data_dequant_inv_sign_avx2_gfni;
        }
        else if (host_flags & CPU_FLAGS_AVX2) {
            unpack_data_dequant_inv_sign = unpack_data_dequant_inv_sign_avx2_bmi2;
        }
    }
#endif /* ARCH_X86_64 */
    SET_NEON(unpack_data, unpack_data_neon);
    SET_ONLY_C(unpack_sign, unpack_sign_c);
    unpack_sign_dequant_inv_sign = NULL;
#ifdef ARCH_X86_64
    /* The sign kernels place the signs of thirty-two coefficients with one PDEP and count them with
     * POPCNT. As for unpack_data_avx2_bmi2, the host itself must have both, whatever tier was
     * requested. The AVX-512 tier is only kept on a host with AVX512BW and BMI2 (see above). */
    if ((flags & CPU_FLAGS_AVX2) && (host_flags & CPU_FLAGS_BMI2) && (host_flags & CPU_FLAGS_POPCNT)) {
        unpack_sign = unpack_sign_avx2_bmi2;
        unpack_sign_dequant_inv_sign = unpack_sign_dequant_inv_sign_avx2_bmi2;
    }
    if ((flags & CPU_FLAGS_AVX512F) && (host_flags & CPU_FLAGS_AVX512BW) && (host_flags & CPU_FLAGS_BMI2) &&
        (host_flags & CPU_FLAGS_POPCNT)) {
        unpack_sign = unpack_sign_avx512;
        unpack_sign_dequant_inv_sign = unpack_sign_dequant_inv_sign_avx512;
    }
#endif /* ARCH_X86_64 */
    SET_AVX2_AVX512(unpack_raw_gclis_bytes, unpack_raw_gclis_bytes_c, unpack_raw_gclis_bytes_avx2, unpack_raw_gclis_bytes_avx512);
    SET_AVX2_AVX512(
        unpack_gclis_sig_scatter, unpack_gclis_sig_scatter_c, unpack_gclis_sig_scatter_avx2, unpack_gclis_sig_scatter_avx512);
    SET_AVX2_AVX512(unpack_gclis_unary_run, unpack_gclis_unary_run_c, unpack_gclis_unary_run_avx2, unpack_gclis_unary_run_avx2);
#ifdef ARCH_X86_64
    /* All the codes of a 64-bit window at once, with the byte compress of AVX512_VBMI2 */
    if ((flags & CPU_FLAGS_AVX512F) && host_has_avx512_vbmi2()) {
        unpack_gclis_unary_run = unpack_gclis_unary_run_avx512_vbmi2;
    }
#endif /* ARCH_X86_64 */
    SET_AVX2_AVX512(idwt_horizontal_line_lf16_hf16,
                    idwt_horizontal_line_lf16_hf16_c,
                    idwt_horizontal_line_lf16_hf16_avx2,
                    idwt_horizontal_line_lf16_hf16_avx512);
    SET_NEON(idwt_horizontal_line_lf16_hf16, idwt_horizontal_line_lf16_hf16_neon);
    SET_AVX2_AVX512(idwt_horizontal_line_lf32_hf16,
                    idwt_horizontal_line_lf32_hf16_c,
                    idwt_horizontal_line_lf32_hf16_avx2,
                    idwt_horizontal_line_lf32_hf16_avx512);
    SET_NEON(idwt_horizontal_line_lf32_hf16, idwt_horizontal_line_lf32_hf16_neon);
    SET_AVX2_AVX512(idwt_vertical_line, idwt_vertical_line_c, idwt_vertical_line_avx2, idwt_vertical_line_avx512);
    SET_NEON(idwt_vertical_line, idwt_vertical_line_neon);
    SET_AVX2_AVX512(
        idwt_vertical_line_recalc, idwt_vertical_line_recalc_c, idwt_vertical_line_recalc_avx2, idwt_vertical_line_recalc_avx512);
    SET_NEON(idwt_vertical_line_recalc, idwt_vertical_line_recalc_neon);
    SET_AVX2_AVX512(idwt_vertical_line_output_8bit,
                    idwt_vertical_line_output_8bit_c,
                    idwt_vertical_line_output_8bit_avx2,
                    idwt_vertical_line_output_8bit_avx512);
    SET_AVX2_AVX512(idwt_vertical_line_output_16bit,
                    idwt_vertical_line_output_16bit_c,
                    idwt_vertical_line_output_16bit_avx2,
                    idwt_vertical_line_output_16bit_avx512);
    /* Optional fused V2 IDWT + output kernels (vertical+RCT+output and horizontal+vertical[+RCT]+output).
     * Left NULL on non-AVX2/AVX-512 targets; Decoder.c and DwtDecoder.c fall back to separate passes. */
    idwt_vertical_line_rct_output_8bit = NULL;
    idwt_vertical_line_rct_output_16bit = NULL;
    idwt_horiz_lf32_hf16_vert_output_8bit = NULL;
    idwt_horiz_lf32_hf16_vert_output_16bit = NULL;
    idwt_horiz_lf32_hf16_vert_rct_output_8bit = NULL;
    idwt_horiz_lf32_hf16_vert_rct_output_16bit = NULL;
#ifdef ARCH_X86_64
    if (flags & CPU_FLAGS_AVX512F) {
        idwt_vertical_line_rct_output_8bit = idwt_vertical_line_rct_output_8bit_avx512;
        idwt_vertical_line_rct_output_16bit = idwt_vertical_line_rct_output_16bit_avx512;
        idwt_horiz_lf32_hf16_vert_output_8bit = idwt_horiz_lf32_hf16_vert_output_8bit_avx512;
        idwt_horiz_lf32_hf16_vert_output_16bit = idwt_horiz_lf32_hf16_vert_output_16bit_avx512;
        idwt_horiz_lf32_hf16_vert_rct_output_8bit = idwt_horiz_lf32_hf16_vert_rct_output_8bit_avx512;
        idwt_horiz_lf32_hf16_vert_rct_output_16bit = idwt_horiz_lf32_hf16_vert_rct_output_16bit_avx512;
    }
    else if (flags & CPU_FLAGS_AVX2) {
        idwt_vertical_line_rct_output_8bit = idwt_vertical_line_rct_output_8bit_avx2;
        idwt_vertical_line_rct_output_16bit = idwt_vertical_line_rct_output_16bit_avx2;
        idwt_horiz_lf32_hf16_vert_output_8bit = idwt_horiz_lf32_hf16_vert_output_8bit_avx2;
        idwt_horiz_lf32_hf16_vert_output_16bit = idwt_horiz_lf32_hf16_vert_output_16bit_avx2;
        idwt_horiz_lf32_hf16_vert_rct_output_8bit = idwt_horiz_lf32_hf16_vert_rct_output_8bit_avx2;
        idwt_horiz_lf32_hf16_vert_rct_output_16bit = idwt_horiz_lf32_hf16_vert_rct_output_16bit_avx2;
    }
#endif /* ARCH_X86_64 */
#if defined(ARCH_X86_64) && defined(HAVE_APX_F)
    if ((flags & CPU_FLAGS_AVX512F) && host_has_apxf()) {
        if (unpack_data == unpack_data_avx512_gfni) unpack_data = unpack_data_avx512_gfni_apx;
        else if (unpack_data == unpack_data_avx512) unpack_data = unpack_data_avx512_apx;
        if (unpack_data_dequant_inv_sign == unpack_data_dequant_inv_sign_avx512_gfni)
            unpack_data_dequant_inv_sign = unpack_data_dequant_inv_sign_avx512_gfni_apx;
        if (unpack_sign == unpack_sign_avx512) unpack_sign = unpack_sign_avx512_apx;
        if (unpack_sign_dequant_inv_sign == unpack_sign_dequant_inv_sign_avx512)
            unpack_sign_dequant_inv_sign = unpack_sign_dequant_inv_sign_avx512_apx;
        if (unpack_raw_gclis_bytes == unpack_raw_gclis_bytes_avx512) unpack_raw_gclis_bytes = unpack_raw_gclis_bytes_avx512_apx;
        if (unpack_gclis_sig_scatter == unpack_gclis_sig_scatter_avx512) unpack_gclis_sig_scatter = unpack_gclis_sig_scatter_avx512_apx;
        if (unpack_gclis_unary_run == unpack_gclis_unary_run_avx512_vbmi2) unpack_gclis_unary_run = unpack_gclis_unary_run_avx512_vbmi2_apx;
        idwt_horizontal_line_lf16_hf16 = idwt_horizontal_line_lf16_hf16_avx512_apx;
        idwt_horizontal_line_lf32_hf16 = idwt_horizontal_line_lf32_hf16_avx512_apx;
        idwt_vertical_line = idwt_vertical_line_avx512_apx;
        idwt_vertical_line_recalc = idwt_vertical_line_recalc_avx512_apx;
        idwt_vertical_line_output_8bit = idwt_vertical_line_output_8bit_avx512_apx;
        idwt_vertical_line_output_16bit = idwt_vertical_line_output_16bit_avx512_apx;
        idwt_vertical_line_rct_output_8bit = idwt_vertical_line_rct_output_8bit_avx512_apx;
        idwt_vertical_line_rct_output_16bit = idwt_vertical_line_rct_output_16bit_avx512_apx;
        idwt_horiz_lf32_hf16_vert_output_8bit = idwt_horiz_lf32_hf16_vert_output_8bit_avx512_apx;
        idwt_horiz_lf32_hf16_vert_output_16bit = idwt_horiz_lf32_hf16_vert_output_16bit_avx512_apx;
        idwt_horiz_lf32_hf16_vert_rct_output_8bit = idwt_horiz_lf32_hf16_vert_rct_output_8bit_avx512_apx;
        idwt_horiz_lf32_hf16_vert_rct_output_16bit = idwt_horiz_lf32_hf16_vert_rct_output_16bit_avx512_apx;
    }
#endif
    svt_jxs_rtcd_end_fill(&table_state, flags);
}
