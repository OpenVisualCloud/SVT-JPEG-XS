/*
* Copyright(c) 2024 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

// This file is generated. Do not edit.
#ifndef COMMON_DSP_RTCD_H_
#define COMMON_DSP_RTCD_H_

#include "Definitions.h"

#ifdef RTCD_C
#define RTCD_EXTERN // CHKN RTCD call in effect. declare the function pointers in  encHandle.
#else
#define RTCD_EXTERN extern // CHKN run time externing the function pointers.
#endif

/**************************************
 * Instruction Set Support
 **************************************/

#ifdef _WIN32
#include <intrin.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Helper Functions
CPU_FLAGS get_cpu_flags();
/* AVX512_VBMI and AVX512_VBMI2, which have no bit of their own in CPU_FLAGS: kernels that need
 * them are picked in addition to the AVX-512 tier, on the host's word alone. */
int host_has_avx512_vbmi2(void);
/* GFNI (Galois field instructions), likewise without a CPU_FLAGS bit. */
int host_has_gfni(void);
/* Intel APX-F (EGPRs/NDD/PPX), checked via CPUID 7.1 EDX[21] + XCR0[19]. */
int host_has_apxf(void);
void setup_common_rtcd_internal(CPU_FLAGS flags);

/* The state of a kernel table: whether it is filled, and for which flags. */
typedef struct RtcdTableState {
    uint8_t filled;
    CPU_FLAGS flags;
} RtcdTableState;

/* The kernel tables are process-wide, and every encoder and decoder init fills them. A fill writes some pointers more
 * than once: the C kernel first and then each tier that the flags allow, and NULL first for an optional kernel. So an
 * instance that encodes or decodes while another instance starts can call a different kernel, or a NULL one.
 *
 * So a table is filled only when the flags change, and one fill runs at a time. svt_jxs_rtcd_begin_fill returns 0 when
 * the table already holds the kernels of these flags. Otherwise it returns 1 with the lock of the tables held, and the
 * caller fills the table and calls svt_jxs_rtcd_end_fill. */
int svt_jxs_rtcd_begin_fill(RtcdTableState* table, CPU_FLAGS flags);
void svt_jxs_rtcd_end_fill(RtcdTableState* table, CPU_FLAGS flags);
uint32_t log2_32_c(uint32_t x);
RTCD_EXTERN uint32_t (*svt_log2_32)(uint32_t x);
/* V210 lines, see V210.h */
RTCD_EXTERN void (*convert_packed_to_planar_v210)(const void* in_v210, void* out_y, void* out_cb, void* out_cr, uint32_t width);
RTCD_EXTERN void (*convert_planar_to_packed_v210)(const uint16_t* in_y, const uint16_t* in_cb, const uint16_t* in_cr,
                                                  void* out_v210, uint32_t width);

#ifdef __cplusplus
} // extern "C"
#endif

#endif
