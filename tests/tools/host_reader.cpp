// Lab tool: a core MXL reader of a video flow's host grains, as a function that knows nothing of
// GPU copies reads them: grain after grain at the flow's rate for a while, counting the grains it
// got with their payload, the ones committed without (MXL_GRAIN_FLAG_INVALID: the picture was only
// in the GPU copy, PLAYER_GPU_FLOWS_HOST=on-demand) and the ones it missed.
//
//   player_host_reader <domain dir> <flow id> <seconds> [--every N]
//
// --every N reads one grain in N (a preview). Prints one JSON line; invalid_before_first_valid is
// what a reader that starts sees before the writer notices it (at most 1 expected).
#include <mxl/flow.h>
#include <mxl/mxl.h>
#include <mxl/time.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s <domain dir> <flow id> <seconds> [--every N]\n", argv[0]);
        return 2;
    }
    const double seconds = std::atof(argv[3]);
    std::uint64_t every = 1;
    for (int i = 4; i + 1 < argc; i += 2)
        if (std::string(argv[i]) == "--every") every = std::max<std::uint64_t>(1, std::strtoull(argv[i + 1], nullptr, 10));
    mxlInstance inst = mxlCreateInstance(argv[1], "");
    if (!inst) return 3;
    mxlFlowReader reader = nullptr;
    if (mxlCreateFlowReader(inst, argv[2], "", &reader) != MXL_STATUS_OK || !reader) return 4;
    mxlFlowInfo info{};
    if (mxlFlowReaderGetInfo(reader, &info) != MXL_STATUS_OK) return 5;
    const mxlRational rate = info.config.common.grainRate;
    const std::uint64_t period = mxlIndexToTimestamp(&rate, 1) - mxlIndexToTimestamp(&rate, 0);
    std::uint64_t i = mxlGetCurrentIndex(&rate);
    const std::uint64_t end = i + static_cast<std::uint64_t>(seconds * static_cast<double>(rate.numerator) / static_cast<double>(rate.denominator));
    std::uint64_t valid = 0, invalid = 0, missed = 0, before = 0, after = 0;
    bool seen_valid = false;
    for (; i < end; i += every) {
        mxlGrainInfo gi{};
        std::uint8_t* payload = nullptr;
        if (mxlFlowReaderGetGrain(reader, i, 3 * period, &gi, &payload) != MXL_STATUS_OK) {
            ++missed;
            const std::uint64_t cur = mxlGetCurrentIndex(&rate);
            if (cur > i + 4) i = cur - every;
            continue;
        }
        if (gi.flags & MXL_GRAIN_FLAG_INVALID) {
            ++invalid;
            (seen_valid ? after : before)++;
        } else {
            ++valid;
            seen_valid = true;
        }
        if (every > 1) mxlSleepUntil(mxlIndexToTimestamp(&rate, i + every));
    }
    std::printf("{\"valid\":%llu,\"invalid\":%llu,\"missed\":%llu,\"invalid_before_first_valid\":%llu,\"invalid_after_first_valid\":%llu,\"every\":%llu}\n",
                static_cast<unsigned long long>(valid), static_cast<unsigned long long>(invalid), static_cast<unsigned long long>(missed),
                static_cast<unsigned long long>(before), static_cast<unsigned long long>(after), static_cast<unsigned long long>(every));
    mxlReleaseFlowReader(inst, reader);
    mxlDestroyInstance(inst);
    return 0;
}
