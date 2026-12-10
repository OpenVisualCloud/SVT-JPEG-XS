#
# Copyright(c) 2024 Intel Corporation
# SPDX - License - Identifier: BSD - 2 - Clause - Patent
#

# Decoder/ASM_AVX512 Directory CMakeLists.txt

# Include Decoder Subdirectories
include_directories(
    ${PROJECT_SOURCE_DIR}/Source/API/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Common/Codec/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Decoder/Codec/
    ${PROJECT_SOURCE_DIR}/Source/Lib/Decoder/ASM_AVX2/
    )

check_both_flags_add(
    -mavx512f
    -mavx512bw
    -mavx512dq
    -mavx512vl
    -mbmi2
    -mpopcnt)

if(MSVC)
    check_both_flags_add(/arch:AVX512)
endif()

file(GLOB all_files
    "*.h"
    "*.c")


add_library(DECODER_ASM_AVX512 OBJECT ${all_files})

if(HAVE_APX_F)
    add_library(DECODER_ASM_AVX512_APX OBJECT UnPack_avx512.c idwt-avx512.c)
    target_compile_options(DECODER_ASM_AVX512_APX PRIVATE -mapxf -include ${CMAKE_CURRENT_SOURCE_DIR}/apx_rename_dec.h)
endif()
