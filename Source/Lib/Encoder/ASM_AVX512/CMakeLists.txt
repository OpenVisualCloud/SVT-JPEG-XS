#
# Copyright(c) 2024 Intel Corporation
# SPDX - License - Identifier: BSD - 2 - Clause - Patent
#

# Encoder/ASM_AVX512 Directory CMakeLists.txt

# Include Encoder Subdirectories
include_directories(
    ${PROJECT_SOURCE_DIR}/Source/API/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Common/Codec/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Encoder/Codec/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Encoder/ASM_SSE4_1/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Encoder/ASM_AVX2/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Encoder/ASM_AVX512/
   )

check_both_flags_add(
    -mavx512f
    -mavx512bw
    -mavx512cd
    -mavx512dq
    -mavx512vl
    -mpopcnt
    -mbmi2)

if(MSVC)
    check_both_flags_add(/arch:AVX512)
endif()

file(GLOB all_files
    "*.h"
    "*.c")

add_library(ENCODER_ASM_AVX512 OBJECT ${all_files})

if(HAVE_APX_F)
    add_library(ENCODER_ASM_AVX512_APX OBJECT Enc_avx512.c Pack_avx512.c)
    target_compile_options(ENCODER_ASM_AVX512_APX PRIVATE -mapxf -include ${CMAKE_CURRENT_SOURCE_DIR}/apx_rename_enc.h)
endif()
