// The GPU conversion (PLAYER_GPU_FLOWS) without a GPU: its CPU reference (the kernel's arithmetic,
// gpuconv_math.h) gives the same v210 as the CPU path (the conform filters and frame_to_v210) for
// NVDEC's 4:2:0 formats at the sizes and fits a playout meets; what stays on the CPU path; the
// settings.
#include "decode.hpp"
#include "direct.hpp"
#include "gpuconv.hpp"
#include "gpuflow.hpp"
#include "v210.hpp"

#include <doctest.h>

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <random>
#include <string>
#include <vector>

using namespace mtp;

namespace {

VideoFormat fmt_of(int w, int h) {
    VideoFormat f;
    f.name = "test";
    f.width = w;
    f.height = h;
    f.frame_rate = {50, 1};
    return f;
}

// The CPU path of a clip that plays as uploaded: the frame through conform_filter, then v210.
std::vector<std::uint8_t> cpu_path(AVFrame* f, const std::string& fit, const VideoFormat& fmt) {
    std::vector<std::uint8_t> out;
    AVFilterGraph* g = avfilter_graph_alloc();
    AVFilterContext *src = nullptr, *sink = nullptr;
    const std::string args = "video_size=" + std::to_string(f->width) + "x" + std::to_string(f->height) + ":pix_fmt=" + std::to_string(f->format) +
                             ":time_base=1/50:pixel_aspect=1/1:frame_rate=50/1";
    REQUIRE(avfilter_graph_create_filter(&src, avfilter_get_by_name("buffer"), "in", args.c_str(), nullptr, g) >= 0);
    REQUIRE(avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, g) >= 0);
    AVFilterInOut* o = avfilter_inout_alloc();
    AVFilterInOut* i = avfilter_inout_alloc();
    o->name = av_strdup("in");
    o->filter_ctx = src;
    i->name = av_strdup("out");
    i->filter_ctx = sink;
    const auto chain = conform_filter(fit, "drop", "progressive", "", fmt);
    REQUIRE(avfilter_graph_parse_ptr(g, chain.c_str(), &i, &o, nullptr) >= 0);
    avfilter_inout_free(&i);
    avfilter_inout_free(&o);
    REQUIRE(avfilter_graph_config(g, nullptr) >= 0);
    f->pts = 0;
    f->duration = 1;
    REQUIRE(av_buffersrc_add_frame_flags(src, f, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0);
    REQUIRE(av_buffersrc_add_frame_flags(src, nullptr, 0) >= 0);
    AVFrame* r = av_frame_alloc();
    REQUIRE(av_buffersink_get_frame(sink, r) >= 0);
    out.resize(v210_size(r->width, r->height));
    std::string err;
    REQUIRE(frame_to_v210(r, out.data(), err));
    av_frame_free(&r);
    avfilter_graph_free(&g);
    return out;
}

// A frame with edges and noise, the scalers' worst case.
AVFrame* test_frame(const char* pix, int w, int h, unsigned seed) {
    AVFrame* f = av_frame_alloc();
    f->format = av_get_pix_fmt(pix);
    f->width = w;
    f->height = h;
    REQUIRE(av_frame_get_buffer(f, 64) >= 0);
    std::mt19937 rng(seed);
    const bool words = std::string(pix) != "nv12";
    const std::uint16_t mask = std::string(pix) == "p010le" ? 0xffc0 : 0xffff;
    auto put = [&](int plane, int x, int y, int v) {
        v = std::clamp(v, 0, 255);
        if (words) reinterpret_cast<std::uint16_t*>(f->data[plane] + y * f->linesize[plane])[x] = static_cast<std::uint16_t>(((v << 8) | (rng() & 0xff)) & mask);
        else f->data[plane][y * f->linesize[plane] + x] = static_cast<std::uint8_t>(v);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) put(0, x, y, (((x / 37 + y / 23) & 1) ? 220 : 20) + static_cast<int>(rng() % 40) - 20);
    for (int y = 0; y < (h + 1) / 2; ++y)
        for (int x = 0; x < (w + 1) / 2 * 2; ++x) put(1, x, y, (((x / 19 + y / 11) & 1) ? 200 : 60) + static_cast<int>(rng() % 30) - 15);
    return f;
}

}  // namespace

TEST_CASE("GPU conversion: the kernel's arithmetic gives the CPU path's v210, bit for bit") {
    struct Case {
        const char* pix;
        int w, h;
        const char* fit;
        int ow, oh;
    };
    const Case cases[] = {
        {"nv12", 1920, 1080, "fit", 1920, 1080},   {"p010le", 1920, 1080, "fit", 1920, 1080}, {"p016le", 1920, 1080, "fit", 1920, 1080},
        {"nv12", 1920, 1080, "fill", 1920, 1080},  {"nv12", 1920, 1080, "center", 1920, 1080}, {"nv12", 1280, 720, "fit", 1920, 1080},
        {"p010le", 3840, 2160, "fit", 1920, 1080}, {"nv12", 1920, 1080, "fit", 3840, 2160},  {"nv12", 1440, 1080, "fit", 1920, 1080},
        {"nv12", 1920, 800, "fill", 1920, 1080},   {"nv12", 720, 576, "fit", 1920, 1080},    {"nv12", 1080, 1920, "fit", 1920, 1080},
        {"nv12", 1280, 720, "fit", 1280, 720},     {"p010le", 2560, 1440, "fill", 1920, 1080},
    };
    unsigned seed = 1;
    for (const auto& c : cases) {
        CAPTURE(c.pix);
        CAPTURE(c.w);
        CAPTURE(c.h);
        CAPTURE(c.fit);
        CAPTURE(c.ow);
        const auto fmt = fmt_of(c.ow, c.oh);
        AVFrame* f = test_frame(c.pix, c.w, c.h, seed++);
        const auto want = cpu_path(f, c.fit, fmt);
        GpuConvertInput in;
        in.pix_fmt = c.pix;
        in.width = c.w;
        in.height = c.h;
        in.fit = c.fit;
        std::string reason;
        const auto plan = plan_gpu_conversion(in, fmt, reason);
        REQUIRE(plan.has_value());
        std::vector<std::uint8_t> got(v210_size(c.ow, c.oh), 0xAA);
        convert_reference(*plan, f->data[0], f->linesize[0], f->data[1], f->linesize[1], got.data());
        CHECK(got == want);
        av_frame_free(&f);
    }
}

TEST_CASE("GPU conversion: the scaler's filters are libswscale's") {
    // Unscaled: one tap (padded to x86's 4 horizontally), weight one.
    const auto id = bicubic_filter(1920, 1920, 128, 128, 4, 1 << 14);
    CHECK(id.size == 4);
    CHECK(id.pos[0] == 0);
    CHECK(id.coeff[0] == 16384);
    CHECK(id.pos[1919] == 1916);  // moved in from the right border
    CHECK(id.coeff[1919 * 4 + 3] == 16384);
    const auto v = bicubic_filter(1080, 1080, 128, 128, 2, 1 << 12);
    CHECK(v.size == 1);
    CHECK(v.coeff[7] == 4096);
    // 4:2:0 chroma up to 4:2:2: four taps summing to 4096 on every line.
    const auto c = bicubic_filter(540, 1080, 128, 128, 2, 1 << 12);
    for (int i = 0; i < 1080; ++i) {
        int sum = 0;
        for (int j = 0; j < c.size; ++j) sum += c.coeff[static_cast<std::size_t>(i) * c.size + j];
        CHECK(sum == 4096);
        CHECK(c.pos[i] >= 0);
        CHECK(c.pos[i] + c.size <= 540);
    }
}

TEST_CASE("GPU conversion: what stays on the CPU path") {
    std::string reason;
    GpuConvertInput in;
    in.pix_fmt = "nv12";
    in.width = 1920;
    in.height = 1080;
    auto fmt = fmt_of(1920, 1080);
    CHECK(plan_gpu_conversion(in, fmt, reason).has_value());
    in.pix_fmt = "yuv444p";
    CHECK_FALSE(plan_gpu_conversion(in, fmt, reason).has_value());
    in.pix_fmt = "nv12";
    in.scan = "interlaced_tff";
    CHECK_FALSE(plan_gpu_conversion(in, fmt, reason).has_value());
    CHECK(reason.find("interlaced") != std::string::npos);
    in.scan = "progressive";
    in.color_space = "smpte170m";
    CHECK_FALSE(plan_gpu_conversion(in, fmt, reason).has_value());
    in.color_space = "bt709";
    in.full_range = true;
    CHECK_FALSE(plan_gpu_conversion(in, fmt, reason).has_value());
    in.full_range = false;
    in.fit = "center";
    in.width = 1280;
    in.height = 720;
    CHECK_FALSE(plan_gpu_conversion(in, fmt, reason).has_value());
    in.fit = "fit";
    CHECK(plan_gpu_conversion(in, fmt, reason).has_value());
    fmt.scan = Scan::InterlacedTff;
    CHECK_FALSE(plan_gpu_conversion(in, fmt, reason).has_value());
}

TEST_CASE("PLAYER_GPU_FLOWS and PLAYER_GPU_FLOWS_HOST parse") {
    CHECK(parse_gpu_flows("auto") == GpuFlows::Auto);
    CHECK(parse_gpu_flows("OFF") == GpuFlows::Off);
    CHECK_FALSE(parse_gpu_flows("cuda").has_value());
    CHECK(std::string(gpu_flows_name(GpuFlows::Auto)) == "auto");
    CHECK(parse_gpu_flows_host("on-demand") == GpuFlowsHost::OnDemand);
    CHECK(parse_gpu_flows_host("always") == GpuFlowsHost::Always);
    CHECK_FALSE(parse_gpu_flows_host("never").has_value());
    CHECK(std::string(gpu_flows_host_name(GpuFlowsHost::OnDemand)) == "on-demand");
}
