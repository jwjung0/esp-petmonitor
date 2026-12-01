// Arduino prebuilt esp-dl registers almost no s8 Conv kernels in
// dl_kernel_table (empty .S stubs). Provide a lookup table that points at
// the vendored tie728 s8 Conv/DW symbols in isa/*.S.
#include "dl_kernel.hpp"

#include <cstring>

extern "C" {
void dl_tie728_s8_conv2d_11cn();
void dl_tie728_s8_conv2d_11cn_relu();
void dl_tie728_s8_conv2d_11cn_prelu();
void dl_tie728_s8_conv2d_33cn();
void dl_tie728_s8_conv2d_33cn_relu();
void dl_tie728_s8_conv2d_33cn_prelu();
void dl_tie728_s8_conv2d_hwcn();
void dl_tie728_s8_conv2d_hwcn_relu();
void dl_tie728_s8_conv2d_hwcn_prelu();
void dl_tie728_s8_unaligned_conv2d_11cn();
void dl_tie728_s8_unaligned_conv2d_33cn();
void dl_tie728_s8_unaligned_conv2d_hwcn();

void dl_tie728_s8_depthwise_conv2d_33c1();
void dl_tie728_s8_depthwise_conv2d_33c1_relu();
void dl_tie728_s8_depthwise_conv2d_33c1_prelu();
void dl_tie728_s8_depthwise_conv2d_hwc1();
void dl_tie728_s8_depthwise_conv2d_hwc1_relu();
void dl_tie728_s8_depthwise_conv2d_hwc1_prelu();
void dl_tie728_s8_unaligned_depthwise_conv2d_33c1();
void dl_tie728_s8_unaligned_depthwise_conv2d_hwc1();
}

namespace {
struct Entry {
    const char *name;
    dl_kernel_erased_t fn;
};

const Entry kTable[] = {
    {"dl_tie728_s8_conv2d_11cn", (dl_kernel_erased_t)dl_tie728_s8_conv2d_11cn},
    {"dl_tie728_s8_conv2d_11cn_relu", (dl_kernel_erased_t)dl_tie728_s8_conv2d_11cn_relu},
    {"dl_tie728_s8_conv2d_11cn_prelu", (dl_kernel_erased_t)dl_tie728_s8_conv2d_11cn_prelu},
    {"dl_tie728_s8_conv2d_33cn", (dl_kernel_erased_t)dl_tie728_s8_conv2d_33cn},
    {"dl_tie728_s8_conv2d_33cn_relu", (dl_kernel_erased_t)dl_tie728_s8_conv2d_33cn_relu},
    {"dl_tie728_s8_conv2d_33cn_prelu", (dl_kernel_erased_t)dl_tie728_s8_conv2d_33cn_prelu},
    {"dl_tie728_s8_conv2d_hwcn", (dl_kernel_erased_t)dl_tie728_s8_conv2d_hwcn},
    {"dl_tie728_s8_conv2d_hwcn_relu", (dl_kernel_erased_t)dl_tie728_s8_conv2d_hwcn_relu},
    {"dl_tie728_s8_conv2d_hwcn_prelu", (dl_kernel_erased_t)dl_tie728_s8_conv2d_hwcn_prelu},
    {"dl_tie728_s8_unaligned_conv2d_11cn", (dl_kernel_erased_t)dl_tie728_s8_unaligned_conv2d_11cn},
    {"dl_tie728_s8_unaligned_conv2d_33cn", (dl_kernel_erased_t)dl_tie728_s8_unaligned_conv2d_33cn},
    {"dl_tie728_s8_unaligned_conv2d_hwcn", (dl_kernel_erased_t)dl_tie728_s8_unaligned_conv2d_hwcn},
    {"dl_tie728_s8_depthwise_conv2d_33c1", (dl_kernel_erased_t)dl_tie728_s8_depthwise_conv2d_33c1},
    {"dl_tie728_s8_depthwise_conv2d_33c1_relu", (dl_kernel_erased_t)dl_tie728_s8_depthwise_conv2d_33c1_relu},
    {"dl_tie728_s8_depthwise_conv2d_33c1_prelu", (dl_kernel_erased_t)dl_tie728_s8_depthwise_conv2d_33c1_prelu},
    {"dl_tie728_s8_depthwise_conv2d_hwc1", (dl_kernel_erased_t)dl_tie728_s8_depthwise_conv2d_hwc1},
    {"dl_tie728_s8_depthwise_conv2d_hwc1_relu", (dl_kernel_erased_t)dl_tie728_s8_depthwise_conv2d_hwc1_relu},
    {"dl_tie728_s8_depthwise_conv2d_hwc1_prelu", (dl_kernel_erased_t)dl_tie728_s8_depthwise_conv2d_hwc1_prelu},
    {"dl_tie728_s8_unaligned_depthwise_conv2d_33c1",
     (dl_kernel_erased_t)dl_tie728_s8_unaligned_depthwise_conv2d_33c1},
    {"dl_tie728_s8_unaligned_depthwise_conv2d_hwc1",
     (dl_kernel_erased_t)dl_tie728_s8_unaligned_depthwise_conv2d_hwc1},
};
} // namespace

extern "C" dl_kernel_erased_t dl_kernel_lookup(const char *name)
{
    if (name == nullptr) {
        return nullptr;
    }
    for (const Entry &e : kTable) {
        if (std::strcmp(name, e.name) == 0) {
            return e.fn;
        }
    }
    return nullptr;
}
