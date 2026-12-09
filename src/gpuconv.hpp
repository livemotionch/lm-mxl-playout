#pragma once

// The conversion of an NVDEC frame to the output's v210 on the GPU (PLAYER_GPU_FLOWS): the same
// integers as the CPU path (the conform filters, libswscale's bicubic scaler, then the v210
// packer), so a clip looks the same whichever path played it. This file plans a conversion (the
// scaler's filters, where the picture lands) and has the CPU reference of the kernel's arithmetic
// (gpuconv_math.h); the kernel itself is gpuconv.cu, run through gpuflow.cpp.

#include "format.hpp"
#include "gpuconv_math.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mtp {

// libswscale's initFilter (FFmpeg 6.1) for the bicubic scaler (B = 0, C = 0.6) without source or
// destination filters, as on x86 (`align`: 4 horizontal, 2 vertical): a filter from `src` to `dst`
// samples with the chroma positions `src_pos` / `dst_pos` (get_local_pos, 1/256 of a sample;
// 128 is the centre) and weights summing to `one` (1 << 14 horizontal, 1 << 12 vertical).
struct ScaleFilter {
    int size = 1;
    std::vector<int> pos;
    std::vector<short> coeff;  // size per output sample
};
ScaleFilter bicubic_filter(int src, int dst, int src_pos, int dst_pos, int align, int one);

// The source frames the GPU converts: NVDEC's 4:2:0 surfaces as FFmpeg names them.
enum class GpuSource { NV12, P010, P016 };
// "nv12", "p010le", "p016le" (av_get_pix_fmt_name); nullopt for any other.
std::optional<GpuSource> gpu_source_of(const std::string& pix_fmt);

struct ConvertPlan {
    GpuSource source = GpuSource::NV12;
    int src_w = 0, src_h = 0;
    int out_w = 0, out_h = 0;
    int scaled_w = 0, scaled_h = 0;
    int dst_x = 0, dst_y = 0;
    ScaleFilter h_luma, v_luma, h_chroma, v_chroma;
    int bytes = 1, pre_shift = 0, h_shift = 7;
    int pad_y = 64, pad_c = 514;  // the pad filter's black at 10 bits (RGB 0 to limited-range YUV)
};

// What a frame of the source needs to be converted on the GPU. Anything else (an interlaced
// source or output, BT.601 colours, full range, 4:4:4, a picture that does not fit as the GPU
// path knows) stays on the CPU path: nullopt with the reason.
struct GpuConvertInput {
    std::string pix_fmt;           // the decoder's software format (CUDA frames' sw_format)
    int width = 0, height = 0;     // the frame's size
    bool full_range = false;       // the frame is full range (the scaler would convert it)
    std::string fit = "fit";       // DirectSpec::fit
    std::string scan = "progressive";
    std::string color_space;       // DirectSpec::color_space
};
std::optional<ConvertPlan> plan_gpu_conversion(const GpuConvertInput& in, const VideoFormat& format, std::string& reason);

// The kernel's parameters for a plan (filter tables at the given addresses: host addresses for
// the CPU reference, device addresses for the kernel). `tables` gets the four filters packed:
// pos (int) then coeff (short) of h_luma, v_luma, h_chroma, v_chroma, each 16-byte aligned;
// gc_bind fills a GcParams' filters from the packed tables at `base`.
std::vector<std::uint8_t> pack_filter_tables(const ConvertPlan& plan);
void gc_bind(const ConvertPlan& plan, const std::uint8_t* base, GcParams& p);
GcParams gc_params(const ConvertPlan& plan, std::size_t out_stride);

// The CPU reference: the same integers as the kernel (used by the tests and the lab tools).
void convert_reference(const ConvertPlan& plan, const std::uint8_t* y, int y_pitch, const std::uint8_t* uv, int uv_pitch, std::uint8_t* v210);

}  // namespace mtp
