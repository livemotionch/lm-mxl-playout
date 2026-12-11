// Lab tool of tests/integration/handover.py: reads every grain of a flow for a while, from the
// current grain on, and prints one line per grain: `index hash flags` (FNV-1a 64 of the payload,
// the grain's flags). A grain it could not read is `index missing`. An audio flow is read as the
// sample ranges of the grains at `--rate` (the video's grain rate): grain n is the samples
// [n * 48000 / rate, (n + 1) * 48000 / rate), its hash over every channel, then the range's
// first four samples of channel 1.
//
//   player_grain_sums <domain dir> <flow id> <seconds> [--rate 50/1]
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <string>

namespace {

std::uint64_t fnv(std::uint64_t h, const void* data, std::size_t n) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    for (std::size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// As src/format.cpp: the samples before grain n at 48 kHz (truncating, exact over the cadence).
std::uint64_t samples_until(std::uint64_t n, std::int64_t num, std::int64_t den) {
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(n) * 48000u * static_cast<std::uint64_t>(den)) / static_cast<std::uint64_t>(num));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <domain dir> <flow id> <seconds> [--rate N/D]\n", argv[0]);
        return 2;
    }
    const double seconds = std::atof(argv[3]);
    std::int64_t rnum = 50, rden = 1;
    for (int i = 4; i + 1 < argc; i += 2)
        if (std::string(argv[i]) == "--rate") std::sscanf(argv[i + 1], "%ld/%ld", &rnum, &rden);
    mxlInstance inst = mxlCreateInstance(argv[1], "");
    if (!inst) return 3;
    mxlFlowReader reader = nullptr;
    if (mxlCreateFlowReader(inst, argv[2], "", &reader) != MXL_STATUS_OK || !reader) return 4;
    mxlFlowInfo info{};
    if (mxlFlowReaderGetInfo(reader, &info) != MXL_STATUS_OK) return 5;
    const bool audio = info.config.common.format == MXL_DATA_FORMAT_AUDIO;
    const mxlRational rate = audio ? mxlRational{rnum, rden} : info.config.common.grainRate;
    const std::uint64_t period = mxlIndexToTimestamp(&rate, 1) - mxlIndexToTimestamp(&rate, 0);
    std::uint64_t i = mxlGetCurrentIndex(&rate);
    const std::uint64_t end = i + static_cast<std::uint64_t>(seconds * static_cast<double>(rate.numerator) / static_cast<double>(rate.denominator));
    for (; i < end; ++i) {
        if (audio) {
            const std::uint64_t first = samples_until(i, rate.numerator, rate.denominator);
            const std::uint64_t last = samples_until(i + 1, rate.numerator, rate.denominator);
            mxlWrappedMultiBufferSlice s{};
            // Up to 3 grains late before it counts as missing; the range is addressed by its end.
            if (mxlFlowReaderGetSamples(reader, last, last - first, 3 * period, &s) != MXL_STATUS_OK) {
                std::printf("%llu missing\n", static_cast<unsigned long long>(i));
                continue;
            }
            std::uint64_t h = 1469598103934665603ull;
            for (std::size_t c = 0; c < s.count; ++c)
                for (const auto& f : s.base.fragments)
                    if (f.pointer && f.size) h = fnv(h, static_cast<const std::uint8_t*>(f.pointer) + c * s.stride, f.size);
            // The first samples of channel 1 too (a level or an offset shows in them).
            float first4[4] = {0, 0, 0, 0};
            const auto& f0 = s.base.fragments[0];
            if (f0.pointer) std::memcpy(first4, f0.pointer, std::min<std::size_t>(sizeof first4, f0.size));
            std::printf("%llu %016llx 0 %.6f %.6f %.6f %.6f\n", static_cast<unsigned long long>(i), static_cast<unsigned long long>(h), first4[0], first4[1],
                        first4[2], first4[3]);
            continue;
        }
        mxlGrainInfo gi{};
        std::uint8_t* payload = nullptr;
        if (mxlFlowReaderGetGrain(reader, i, 3 * period, &gi, &payload) != MXL_STATUS_OK || !payload) {
            std::printf("%llu missing\n", static_cast<unsigned long long>(i));
            continue;
        }
        std::printf("%llu %016llx %u\n", static_cast<unsigned long long>(i), static_cast<unsigned long long>(fnv(1469598103934665603ull, payload, gi.grainSize)),
                    static_cast<unsigned>(gi.flags));
    }
    std::fflush(stdout);
    mxlReleaseFlowReader(inst, reader);
    mxlDestroyInstance(inst);
    return 0;
}
