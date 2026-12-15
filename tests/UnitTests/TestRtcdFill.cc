/*
* Copyright(c) 2026 Intel Corporation
* SPDX - License - Identifier: BSD - 2 - Clause - Patent
*/

/* The kernel tables are process-wide, and every encoder and decoder init fills them. A fill must not change a kernel
 * that another instance can be calling: see svt_jxs_rtcd_begin_fill. */

#include "gtest/gtest.h"
#include "common_dsp_rtcd.h"
#include "decoder_dsp_rtcd.h"
#include "encoder_dsp_rtcd.h"

#include <atomic>
#include <functional>
#include <thread>
#include <vector>

namespace {

/* What the encoder and decoder inits do. */
void fill_tables(CPU_FLAGS flags) {
    setup_common_rtcd_internal(flags);
    setup_decoder_rtcd_internal(flags);
    setup_encoder_rtcd_internal(flags);
}

/* A load that the compiler cannot move out of a loop. */
template <typename T> T read_kernel(T &kernel) {
    return *static_cast<volatile T *>(&kernel);
}

struct Watched {
    const char *name;
    std::function<bool()> unchanged;
};

#define WATCH(kernel)                                                              \
    Watched {                                                                      \
        #kernel, [expected = kernel]() { return read_kernel(kernel) == expected; } \
    }

/* Kernels that a fill writes more than once: the C kernel first and then the tiers, or NULL first and then the
 * kernel. */
std::vector<Watched> watch_kernels() {
    return {WATCH(svt_log2_32),
            WATCH(convert_packed_to_planar_v210),
            WATCH(dequant),
            WATCH(unpack_data),
            WATCH(unpack_sign),
            WATCH(unpack_data_dequant_inv_sign),
            WATCH(unpack_sign_dequant_inv_sign),
            WATCH(idwt_vertical_line_rct_output_8bit),
            WATCH(image_shift),
            WATCH(pack_sign),
            WATCH(pack_data_groups_deadzone)};
}

} // namespace

/* A fill with the flags of the last fill writes nothing. A fill with other flags fills the tables again. */
TEST(rtcd_fill, same_flags_write_nothing) {
    fill_tables(CPU_FLAGS_ALL);
    const auto log2_kernel = svt_log2_32;
    const auto dequant_kernel = dequant;
    const auto image_shift_kernel = image_shift;

    /* The markers below go into the process-wide tables. However the test ends, put the kernels back, so that the tests
     * that run after it in the process do not call a NULL kernel. */
    struct Restore {
        decltype(svt_log2_32) log2_fn;
        decltype(dequant) dequant_fn;
        decltype(image_shift) image_shift_fn;
        ~Restore() {
            svt_log2_32 = log2_fn;
            dequant = dequant_fn;
            image_shift = image_shift_fn;
            fill_tables(CPU_FLAGS_ALL);
        }
    } restore{log2_kernel, dequant_kernel, image_shift_kernel};

    /* Markers that a fill would overwrite */
    svt_log2_32 = nullptr;
    dequant = nullptr;
    image_shift = nullptr;

    fill_tables(CPU_FLAGS_ALL);
    EXPECT_EQ(svt_log2_32, nullptr) << "common";
    EXPECT_EQ(dequant, nullptr) << "decoder";
    EXPECT_EQ(image_shift, nullptr) << "encoder";

    /* On a build for a processor that has no SIMD tree of its own, get_cpu_flags() gives CPU_FLAGS_C. Each fill masks
     * its flags with those of the host, so CPU_FLAGS_C and CPU_FLAGS_ALL are the same flags there. */
    if (get_cpu_flags() != CPU_FLAGS_C) {
        fill_tables(CPU_FLAGS_C);
        EXPECT_NE(svt_log2_32, nullptr) << "common, C";
        EXPECT_NE(dequant, nullptr) << "decoder, C";
        EXPECT_NE(image_shift, nullptr) << "encoder, C";

        fill_tables(CPU_FLAGS_ALL);
        EXPECT_EQ(svt_log2_32, log2_kernel) << "common";
        EXPECT_EQ(dequant, dequant_kernel) << "decoder";
        EXPECT_EQ(image_shift, image_shift_kernel) << "encoder";
    }
}

/* While one thread starts encoders and decoders with the same flags, another thread, as an instance that encodes or
 * decodes, always finds the same kernels. Before the fill wrote nothing for the same flags, the other thread found NULL
 * optional kernels and C kernels, and a decoder that called a NULL kernel stopped the process. */
TEST(rtcd_fill, same_flags_starts_keep_the_kernels_of_running_instances) {
    fill_tables(CPU_FLAGS_ALL);
    const std::vector<Watched> watched = watch_kernels();

    std::atomic<bool> filling{true};
    /* Only the instance thread writes the counts, and the test reads them after the join. */
    uint64_t changes = 0;
    std::vector<uint64_t> changes_of(watched.size(), 0);
    std::thread instance([&]() {
        while (filling.load(std::memory_order_relaxed)) {
            for (size_t i = 0; i < watched.size(); ++i) {
                if (!watched[i].unchanged()) {
                    ++changes_of[i];
                    ++changes;
                }
            }
        }
    });

    for (int i = 0; i < 20000; ++i) {
        fill_tables(CPU_FLAGS_ALL);
    }
    filling = false;
    instance.join();

    EXPECT_EQ(changes, 0u);
    for (size_t i = 0; i < watched.size(); ++i) {
        EXPECT_EQ(changes_of[i], 0u) << watched[i].name;
    }
}
