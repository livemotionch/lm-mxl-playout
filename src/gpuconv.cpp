#include "gpuconv.hpp"

#include "v210.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace mtp {
namespace {

// av_log2: floor(log2(v)), 0 for 0.
int log2_floor(unsigned v) {
    int n = 0;
    while (v > 1) {
        v >>= 1;
        ++n;
    }
    return n;
}

std::int64_t rounded_div(std::int64_t a, std::int64_t b) { return (a >= 0 ? a + (b >> 1) : a - (b >> 1)) / b; }

// av_rescale(a, b, c) for non-negative values: a * b / c, rounded to the nearest (half up).
std::int64_t rescale(std::int64_t a, std::int64_t b, std::int64_t c) { return (a * b + c / 2) / c; }

constexpr double kReduceCutoff = 0.002;  // SWS_MAX_REDUCE_CUTOFF

}  // namespace

// The arithmetic of libswscale's initFilter (utils.c, FFmpeg 6.1) for SWS_BICUBIC with the
// default parameters, no source or destination vectors, and x86's filter alignment. Every step
// keeps its integer types and rounding: the tables must be the same to the last weight.
ScaleFilter bicubic_filter(int srcW, int dstW, int srcPos, int dstPos, int filterAlign, int one) {
    const int xInc = static_cast<int>(((static_cast<std::int64_t>(srcW) << 16) + (dstW >> 1)) / dstW);
    const std::int64_t fone = std::int64_t{1} << (54 - std::min(log2_floor(static_cast<unsigned>(srcW / dstW)), 8));
    std::vector<int> fpos(static_cast<std::size_t>(dstW));
    std::vector<std::int64_t> filter;
    int filterSize = 1;
    if (std::abs(xInc - 0x10000) < 10 && srcPos == dstPos) {  // unscaled
        filterSize = 1;
        filter.assign(static_cast<std::size_t>(dstW), 0);
        for (int i = 0; i < dstW; ++i) {
            filter[static_cast<std::size_t>(i)] = fone;
            fpos[static_cast<std::size_t>(i)] = i;
        }
    } else {
        const int sizeFactor = 4;  // bicubic
        if (xInc <= 1 << 16) filterSize = 1 + sizeFactor;
        else filterSize = 1 + (sizeFactor * srcW + dstW - 1) / dstW;
        filterSize = std::min(filterSize, srcW - 2);
        filterSize = std::max(filterSize, 1);
        filter.assign(static_cast<std::size_t>(dstW) * static_cast<std::size_t>(filterSize), 0);
        std::int64_t xDstInSrc = ((dstPos * static_cast<std::int64_t>(xInc)) >> 7) - ((srcPos * 0x10000LL) >> 7);
        const std::int64_t B = 0;
        const std::int64_t C = static_cast<std::int64_t>(0.6 * (1 << 24));
        for (int i = 0; i < dstW; ++i) {
            int xx = static_cast<int>((xDstInSrc - (filterSize - 2) * (1LL << 16)) / (1 << 17));
            fpos[static_cast<std::size_t>(i)] = xx;
            for (int j = 0; j < filterSize; ++j) {
                std::int64_t d = std::llabs((static_cast<std::int64_t>(xx) * (1 << 17)) - xDstInSrc) << 13;
                std::int64_t coeff;
                if (xInc > 1 << 16) d = d * dstW / srcW;
                if (d >= 1LL << 31) {
                    coeff = 0;
                } else {
                    const std::int64_t dd = (d * d) >> 30;
                    const std::int64_t ddd = (dd * d) >> 30;
                    if (d < 1LL << 30)
                        coeff = (12 * (1 << 24) - 9 * B - 6 * C) * ddd + (-18 * (1 << 24) + 12 * B + 6 * C) * dd + (6 * (1 << 24) - 2 * B) * (1 << 30);
                    else
                        coeff = (-B - 6 * C) * ddd + (6 * B + 30 * C) * dd + (-12 * B - 48 * C) * d + (8 * B + 24 * C) * (1 << 30);
                }
                coeff /= (1LL << 54) / fone;
                filter[static_cast<std::size_t>(i) * filterSize + j] = coeff;
                ++xx;
            }
            xDstInSrc += 2 * static_cast<std::int64_t>(xInc);
        }
    }

    // No source filter: filter2 is the filter.
    const int filter2Size = filterSize;
    std::vector<std::int64_t> filter2 = filter;
    auto f2 = [&](int i, int j) -> std::int64_t& { return filter2[static_cast<std::size_t>(i) * filter2Size + j]; };

    // Reduce the size (step 1): drop near-zero weights on the left, count them on the right.
    int minFilterSize = 0;
    for (int i = dstW - 1; i >= 0; --i) {
        int min = filter2Size;
        std::int64_t cutOff = 0;
        for (int j = 0; j < filter2Size; ++j) {
            cutOff += std::llabs(f2(i, 0));
            if (static_cast<double>(cutOff) > kReduceCutoff * static_cast<double>(fone)) break;
            if (i < dstW - 1 && fpos[static_cast<std::size_t>(i)] >= fpos[static_cast<std::size_t>(i) + 1]) break;
            int k;
            for (k = 1; k < filter2Size; ++k) f2(i, k - 1) = f2(i, k);
            f2(i, k - 1) = 0;
            fpos[static_cast<std::size_t>(i)]++;
        }
        cutOff = 0;
        for (int j = filter2Size - 1; j > 0; --j) {
            cutOff += std::llabs(f2(i, j));
            if (static_cast<double>(cutOff) > kReduceCutoff * static_cast<double>(fone)) break;
            --min;
        }
        if (min > minFilterSize) minFilterSize = min;
    }
    // x86 (MMX): the unscaled vertical filter is not aligned.
    if (minFilterSize == 1 && filterAlign == 2) filterAlign = 1;
    filterSize = (minFilterSize + (filterAlign - 1)) & ~(filterAlign - 1);

    // Step 2.
    filter.assign(static_cast<std::size_t>(dstW) * static_cast<std::size_t>(filterSize), 0);
    auto f = [&](int i, int j) -> std::int64_t& { return filter[static_cast<std::size_t>(i) * filterSize + j]; };
    for (int i = 0; i < dstW; ++i)
        for (int j = 0; j < filterSize; ++j) f(i, j) = j >= filter2Size ? 0 : f2(i, j);

    // Fix the borders.
    for (int i = 0; i < dstW; ++i) {
        int& p = fpos[static_cast<std::size_t>(i)];
        if (p < 0) {
            for (int j = 1; j < filterSize; ++j) {
                const int left = std::max(j + p, 0);
                f(i, left) += f(i, j);
                f(i, j) = 0;
            }
            p = 0;
        }
        if (p + filterSize > srcW) {
            const int shift = p + std::min(filterSize - srcW, 0);
            std::int64_t acc = 0;
            for (int j = filterSize - 1; j >= 0; --j) {
                if (p + j >= srcW) {
                    acc += f(i, j);
                    f(i, j) = 0;
                }
            }
            for (int j = filterSize - 1; j >= 0; --j) {
                if (j < shift) f(i, j) = 0;
                else f(i, j) = f(i, j - shift);
            }
            p -= shift;
            f(i, srcW - 1 - p) += acc;
        }
    }

    // Normalise, the rounding error carried to the next weight.
    ScaleFilter out;
    out.size = filterSize;
    out.pos = fpos;
    out.coeff.assign(static_cast<std::size_t>(dstW) * static_cast<std::size_t>(filterSize), 0);
    for (int i = 0; i < dstW; ++i) {
        std::int64_t error = 0, sum = 0;
        for (int j = 0; j < filterSize; ++j) sum += f(i, j);
        sum = (sum + one / 2) / one;
        if (!sum) sum = 1;
        for (int j = 0; j < filterSize; ++j) {
            const std::int64_t v = f(i, j) + error;
            const int intV = static_cast<int>(rounded_div(v, sum));
            out.coeff[static_cast<std::size_t>(i) * filterSize + j] = static_cast<short>(intV);
            error = v - intV * sum;
        }
    }
    return out;
}

std::optional<GpuSource> gpu_source_of(const std::string& pix_fmt) {
    if (pix_fmt == "nv12") return GpuSource::NV12;
    if (pix_fmt == "p010le") return GpuSource::P010;
    if (pix_fmt == "p016le") return GpuSource::P016;
    return std::nullopt;
}

std::optional<ConvertPlan> plan_gpu_conversion(const GpuConvertInput& in, const VideoFormat& format, std::string& reason) {
    const auto src = gpu_source_of(in.pix_fmt);
    if (!src) {
        reason = "the decoder's format " + (in.pix_fmt.empty() ? std::string("(unknown)") : in.pix_fmt) + " (4:4:4 or not NVDEC's 4:2:0)";
        return std::nullopt;
    }
    if (format.interlaced()) {
        reason = "an interlaced output format";
        return std::nullopt;
    }
    if (in.scan.find("interlace") != std::string::npos) {
        reason = "an interlaced source (deinterlaced on the CPU)";
        return std::nullopt;
    }
    if (in.color_space == "smpte170m" || in.color_space == "bt470bg" || in.color_space == "smpte240m") {
        reason = "BT.601 colours (converted on the CPU)";
        return std::nullopt;
    }
    if (in.full_range) {
        reason = "a full-range source";
        return std::nullopt;
    }
    if (in.width < 8 || in.height < 8 || format.width < 8 || format.height < 8) {
        reason = "a picture smaller than 8x8";
        return std::nullopt;
    }
    ConvertPlan p;
    p.source = *src;
    p.src_w = in.width;
    p.src_h = in.height;
    p.out_w = format.width;
    p.out_h = format.height;
    const std::int64_t W = format.width, H = format.height, iw = in.width, ih = in.height;
    if (in.fit == "center" || in.fit == "1:1") {
        // pad, crop, then the format: the same picture only when it has the output's size.
        if (iw != W || ih != H) {
            reason = "a centred picture of another size than the output";
            return std::nullopt;
        }
        p.scaled_w = in.width;
        p.scaled_h = in.height;
    } else {
        // scale=W:H:force_original_aspect_ratio=decrease|increase (scale_eval.c).
        const std::int64_t tmp_w = rescale(H, iw, ih), tmp_h = rescale(W, ih, iw);
        if (in.fit == "fill") {
            p.scaled_w = static_cast<int>(std::max(tmp_w, W));
            p.scaled_h = static_cast<int>(std::max(tmp_h, H));
            // crop=W:H: x = lrint((in_w - out_w) / 2) to an even column (4:2:2), y = lrint(...).
            long x = std::lrint(static_cast<double>(p.scaled_w - W) / 2.0);
            long y = std::lrint(static_cast<double>(p.scaled_h - H) / 2.0);
            x = std::clamp<long>(x, 0, p.scaled_w - W);
            y = std::clamp<long>(y, 0, p.scaled_h - H);
            x &= ~1L;
            p.dst_x = -static_cast<int>(x);
            p.dst_y = -static_cast<int>(y);
        } else {
            p.scaled_w = static_cast<int>(std::min(tmp_w, W));
            p.scaled_h = static_cast<int>(std::min(tmp_h, H));
            // pad=W:H:(ow-iw)/2:(oh-ih)/2: truncated, x to an even column.
            p.dst_x = static_cast<int>((W - p.scaled_w) / 2) & ~1;
            p.dst_y = static_cast<int>((H - p.scaled_h) / 2);
        }
        if (p.scaled_w & 1) {
            reason = "an odd scaled width";
            return std::nullopt;
        }
        if (p.scaled_w < 8 || p.scaled_h < 8) {
            reason = "a scaled picture smaller than 8x8";
            return std::nullopt;
        }
    }
    switch (p.source) {
        case GpuSource::NV12: p.bytes = 1, p.pre_shift = 0, p.h_shift = 7; break;
        case GpuSource::P010: p.bytes = 2, p.pre_shift = 6, p.h_shift = 9; break;
        case GpuSource::P016: p.bytes = 2, p.pre_shift = 0, p.h_shift = 15; break;
    }
    // The scaler from the source to the scaled picture (yuv422p10le): luma at 128 (the centre),
    // 4:2:0 chroma at 128 on both axes (vf_scale's MPEG default), 4:2:2 chroma at 128.
    const int csw = (p.src_w + 1) >> 1, csh = (p.src_h + 1) >> 1, cdw = (p.scaled_w + 1) >> 1;
    p.h_luma = bicubic_filter(p.src_w, p.scaled_w, 128, 128, 4, 1 << 14);
    p.v_luma = bicubic_filter(p.src_h, p.scaled_h, 128, 128, 2, 1 << 12);
    p.h_chroma = bicubic_filter(csw, cdw, 128, 128, 4, 1 << 14);
    p.v_chroma = bicubic_filter(csh, p.scaled_h, 128, 128, 2, 1 << 12);
    reason.clear();
    return p;
}

namespace {
std::size_t align16(std::size_t n) { return (n + 15) & ~std::size_t{15}; }
const ScaleFilter* filters_of(const ConvertPlan& p, int k) {
    switch (k) {
        case 0: return &p.h_luma;
        case 1: return &p.v_luma;
        case 2: return &p.h_chroma;
        default: return &p.v_chroma;
    }
}
}  // namespace

std::vector<std::uint8_t> pack_filter_tables(const ConvertPlan& plan) {
    std::size_t total = 0;
    for (int k = 0; k < 4; ++k) {
        const auto* f = filters_of(plan, k);
        total += align16(f->pos.size() * sizeof(int)) + align16(f->coeff.size() * sizeof(short));
    }
    std::vector<std::uint8_t> out(total, 0);
    std::size_t o = 0;
    for (int k = 0; k < 4; ++k) {
        const auto* f = filters_of(plan, k);
        std::memcpy(out.data() + o, f->pos.data(), f->pos.size() * sizeof(int));
        o += align16(f->pos.size() * sizeof(int));
        std::memcpy(out.data() + o, f->coeff.data(), f->coeff.size() * sizeof(short));
        o += align16(f->coeff.size() * sizeof(short));
    }
    return out;
}

void gc_bind(const ConvertPlan& plan, const std::uint8_t* base, GcParams& p) {
    GcFilter* dst[4] = {&p.h_luma, &p.v_luma, &p.h_chroma, &p.v_chroma};
    std::size_t o = 0;
    for (int k = 0; k < 4; ++k) {
        const auto* f = filters_of(plan, k);
        dst[k]->pos = reinterpret_cast<const int*>(base + o);
        o += align16(f->pos.size() * sizeof(int));
        dst[k]->coeff = reinterpret_cast<const short*>(base + o);
        o += align16(f->coeff.size() * sizeof(short));
        dst[k]->size = f->size;
        dst[k]->pad = 0;
    }
}

GcParams gc_params(const ConvertPlan& plan, std::size_t out_stride) {
    GcParams p{};
    p.bytes = plan.bytes;
    p.pre_shift = plan.pre_shift;
    p.h_shift = plan.h_shift;
    p.out_stride = static_cast<int>(out_stride);
    p.out_w = plan.out_w;
    p.out_h = plan.out_h;
    p.scaled_w = plan.scaled_w;
    p.scaled_h = plan.scaled_h;
    p.dst_x = plan.dst_x;
    p.dst_y = plan.dst_y;
    p.pad_y = plan.pad_y;
    p.pad_c = plan.pad_c;
    return p;
}

void convert_reference(const ConvertPlan& plan, const std::uint8_t* y, int y_pitch, const std::uint8_t* uv, int uv_pitch, std::uint8_t* v210) {
    const auto tables = pack_filter_tables(plan);
    const std::uint32_t stride = v210_line_stride(plan.out_w);
    GcParams p = gc_params(plan, stride);
    gc_bind(plan, tables.data(), p);
    p.y = y;
    p.uv = uv;
    p.y_pitch = y_pitch;
    p.uv_pitch = uv_pitch;
    p.out = v210;
    const int groups = (plan.out_w + 5) / 6;
    for (int row = 0; row < plan.out_h; ++row) {
        auto* line = v210 + static_cast<std::size_t>(row) * stride;
        std::memset(line, 0, stride);
        auto* w = reinterpret_cast<std::uint32_t*>(line);
        for (int g = 0; g < groups; ++g) {
            unsigned int words[4];
            gc_group(p, g, row, words);
            std::memcpy(w + 4 * g, words, sizeof(words));
        }
    }
}

}  // namespace mtp
