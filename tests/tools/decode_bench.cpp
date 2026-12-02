// Lab tool: decodes a file as a clip that plays as uploaded (DirectReader: decode, conform filters,
// v210, audio) and reports the CPU time it took, to compare PLAYER_HW_DECODE modes.
//
//   player_decode_bench <file> [--hw auto|cuda|off] [--format 1080p50] [--frames N]
//                       [--threads 4] [--realtime] [--fail-after N]
//
// --realtime reads at the format's frame rate (as an output plays it), so the CPU use is the
// share of cores playing the clip takes; without it, it decodes as fast as it can. --fail-after
// makes the GPU decoder fail after N frames, to see the clip go on on the CPU.
#include "direct.hpp"
#include "format.hpp"
#include "hwdecode.hpp"
#include "util.hpp"
#include "v210.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>

using namespace mtp;

namespace {

double cpu_seconds() {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    return static_cast<double>(ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) / 1e6;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <file> [--hw auto|cuda|off] [--format 1080p50] [--frames N] [--threads 4] [--realtime]\n", argv[0]);
        return 2;
    }
    DirectSpec spec;
    spec.path = argv[1];
    std::string format = "1080p50";
    std::int64_t frames = 1000;
    bool realtime = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--hw") spec.hw = next();
        else if (a == "--format") format = next();
        else if (a == "--frames") frames = std::atoll(next().c_str());
        else if (a == "--threads") spec.threads = std::atoi(next().c_str());
        else if (a == "--realtime") realtime = true;
        else if (a == "--fail-after") set_hw_decode_fault_after(std::atoi(next().c_str()));
        else {
            std::fprintf(stderr, "unknown argument %s\n", a.c_str());
            return 2;
        }
    }
    if (!parse_hw_decode(spec.hw)) {
        std::fprintf(stderr, "--hw must be auto, cuda or off\n");
        return 2;
    }
    const auto fmt = parse_format(format);
    if (!fmt) {
        std::fprintf(stderr, "unknown format %s\n", format.c_str());
        return 2;
    }
    DirectReader reader;
    std::string err;
    const double cpu0 = cpu_seconds();
    const auto t0 = std::chrono::steady_clock::now();
    if (!reader.open(spec, *fmt, err)) {
        std::fprintf(stderr, "open: %s\n", err.c_str());
        return 1;
    }
    const std::string opened_on = reader.decoder();
    std::vector<std::uint8_t> v210(v210_size(fmt->width, fmt->height));
    const int ch = std::max(1, reader.channels());
    std::vector<float> audio(static_cast<std::size_t>(2000) * ch);
    const auto period = std::chrono::duration<double>(1.0 / fmt->frame_rate.to_double());
    auto due = std::chrono::steady_clock::now();
    std::int64_t late = 0;
    std::uint64_t hash = 14695981039346656037ull;  // of every frame's v210, to compare the modes' pictures
    for (std::int64_t k = 0; k < frames; ++k) {
        const int count = static_cast<int>(samples_in_grain(static_cast<std::uint64_t>(k), fmt->frame_rate));
        if (!reader.read(k, v210.data(), reader.channels() > 0 ? audio.data() : nullptr, samples_until_grain(static_cast<std::uint64_t>(k), fmt->frame_rate), count, err)) {
            std::fprintf(stderr, "frame %lld: %s\n", static_cast<long long>(k), err.c_str());
            return 1;
        }
        hash = (hash ^ fnv1a64(v210.data(), v210.size())) * 1099511628211ull;
        if (realtime) {
            due += std::chrono::duration_cast<std::chrono::steady_clock::duration>(period);
            const auto now = std::chrono::steady_clock::now();
            if (now > due) ++late;
            else std::this_thread::sleep_until(due);
        }
    }
    const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double cpu = cpu_seconds() - cpu0;
    std::printf("file=%s format=%s hw=%s threads=%d decoder_at_open=%s decoder_at_end=%s frames=%lld wall_s=%.2f cpu_s=%.2f "
                "fps=%.1f cores=%.2f cpu_ms_per_frame=%.2f late=%lld fallbacks=%llu v210_hash=%016llx\n",
                spec.path.c_str(), fmt->name.c_str(), spec.hw.c_str(), spec.threads, opened_on.c_str(), reader.decoder(),
                static_cast<long long>(frames), wall, cpu, frames / wall, cpu / wall, 1000.0 * cpu / frames, static_cast<long long>(late),
                static_cast<unsigned long long>(hw_decode_fallbacks()), static_cast<unsigned long long>(hash));
    return 0;
}
