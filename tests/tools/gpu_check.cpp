// Lab tool: a clip that plays as uploaded, decoded by NVDEC twice: once kept on the GPU and
// converted by the GPU conversion (PLAYER_GPU_FLOWS), once downloaded and conformed on the CPU
// (the path without GPU copies). Compares the two v210 frames, sample by sample.
//
//   player_gpu_check <file> [--format 1080p50] [--frames 250] [--start 0] [--fit fit|fill|center]
//
// Prints one JSON line: frames compared, frames kept on the GPU, frames bit-identical, the
// largest difference of a 10-bit sample and where the first one is, and the conversion's time.
#include "direct.hpp"
#include "format.hpp"
#include "gpu.hpp"
#include "util.hpp"
#include "v210.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace mtp;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <file> [--format 1080p50] [--frames N] [--start K] [--fit fit]\n", argv[0]);
        return 2;
    }
    std::string format = "1080p50", fit = "fit";
    std::int64_t frames = 250, start = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string a = argv[i], v = argv[i + 1];
        if (a == "--format") format = v;
        else if (a == "--frames") frames = std::atoll(v.c_str());
        else if (a == "--start") start = std::atoll(v.c_str());
        else if (a == "--fit") fit = v;
    }
    const auto fmt = parse_format(format);
    if (!fmt) {
        std::fprintf(stderr, "bad format %s\n", format.c_str());
        return 2;
    }
    std::string why;
    if (!gpu::init(why)) {
        std::fprintf(stderr, "GPU: %s\n", why.c_str());
        return 3;
    }
    DirectSpec spec;
    spec.path = argv[1];
    spec.fit = fit;
    spec.hw = "cuda";
    DirectSpec gspec = spec;
    gspec.gpu_frames = true;
    DirectReader on_gpu, on_cpu;
    std::string err;
    if (!on_gpu.open(gspec, *fmt, err) || !on_cpu.open(spec, *fmt, err)) {
        std::fprintf(stderr, "open: %s\n", err.c_str());
        return 4;
    }
    const std::size_t bytes = v210_size(fmt->width, fmt->height);
    std::vector<std::uint8_t> a(bytes), b(bytes);
    std::string derr;
    auto dev = gpu::DeviceBuffer::allocate(bytes, derr);
    gpu::Stream stream;
    std::int64_t compared = 0, kept = 0, identical = 0, diff_samples = 0;
    int max_diff = 0;
    std::int64_t first_frame = -1;
    int first_x = -1, first_y = -1;
    double conv_ms = 0;
    const int w = fmt->width, h = fmt->height;
    std::vector<std::uint16_t> ya(w), ca(w / 2), ra(w / 2), yb(w), cb(w / 2), rb(w / 2);
    for (std::int64_t k = start; k < start + frames; ++k) {
        std::shared_ptr<gpu::Frame> gf;
        if (!on_gpu.read(k, a.data(), nullptr, 0, 0, err, &gf) || !on_cpu.read(k, b.data(), nullptr, 0, 0, err)) {
            std::fprintf(stderr, "frame %lld: %s\n", static_cast<long long>(k), err.c_str());
            break;
        }
        if (gf) {
            ++kept;
            const auto t0 = std::chrono::steady_clock::now();
            if (!dev || !gpu::convert(*gf, dev.ptr(), v210_line_stride(w), stream, err) || !stream.sync(err)) {
                std::fprintf(stderr, "convert: %s\n", err.c_str());
                return 5;
            }
            conv_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (!gpu::download(a.data(), dev.ptr(), bytes, stream, err) || !stream.sync(err)) {
                std::fprintf(stderr, "download: %s\n", err.c_str());
                return 5;
            }
        }
        ++compared;
        if (a == b) {
            ++identical;
            continue;
        }
        for (int y = 0; y < h; ++y) {
            const auto st = v210_line_stride(w);
            unpack_v210_line(a.data() + static_cast<std::size_t>(y) * st, w, ya.data(), ca.data(), ra.data());
            unpack_v210_line(b.data() + static_cast<std::size_t>(y) * st, w, yb.data(), cb.data(), rb.data());
            for (int x = 0; x < w; ++x) {
                const int d = std::abs(ya[x] - yb[x]);
                const int dc = x % 2 == 0 ? std::max(std::abs(ca[x / 2] - cb[x / 2]), std::abs(ra[x / 2] - rb[x / 2])) : 0;
                if (d || dc) {
                    ++diff_samples;
                    if (first_frame < 0) first_frame = k, first_x = x, first_y = y;
                }
                max_diff = std::max({max_diff, d, dc});
            }
        }
    }
    std::printf(
        "{\"file\":\"%s\",\"format\":\"%s\",\"decoder\":\"%s\",\"compared\":%lld,\"kept_on_gpu\":%lld,\"identical\":%lld,\"max_diff\":%d,"
        "\"diff_samples\":%lld,\"first_diff\":[%lld,%d,%d],\"convert_ms_avg\":%.3f,\"cpu_path_reason\":\"%s\"}\n",
        argv[1], format.c_str(), on_gpu.decoder(), static_cast<long long>(compared), static_cast<long long>(kept), static_cast<long long>(identical), max_diff,
        static_cast<long long>(diff_samples), static_cast<long long>(first_frame), first_x, first_y, kept ? conv_ms / static_cast<double>(kept) : 0.0,
        on_gpu.gpu_frames_reason().c_str());
    return identical == compared && compared > 0 ? 0 : 1;
}
