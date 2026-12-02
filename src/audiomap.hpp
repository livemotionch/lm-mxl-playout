#pragma once

// A clip's audio map: which output channel takes which channel of the clip, at what gain. It is
// applied at playout (no conversion), like the clip's gain, so a clip delivered with a wrong mix
// (swapped, one-sided, the programme on other channels, surround or mono) plays right without
// being converted again: output = matrix × clip. Without a map a clip plays channel n on output
// channel n, except a mono clip, which plays on output channels 1 and 2.
//
// The loudness of a clip is measured on what it plays: the map applied, on the output channels of
// the programme (PLAYER_LOUDNESS_CHANNELS, 1-2), so the automatic level is right for a
// multichannel deliverable too (§ "Clip level").

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace mtp {

// One crosspoint, 1-based: output channel `out` takes clip channel `in` at `gain_db`.
struct Crosspoint {
    int out = 1;
    int in = 1;
    double gain_db = 0;
    bool operator==(const Crosspoint& o) const { return out == o.out && in == o.in && gain_db == o.gain_db; }
};

constexpr int kAudioMapMaxChannel = 64;
constexpr int kAudioMapMaxPoints = 1024;
constexpr double kAudioMapGainMinDb = -60, kAudioMapGainMaxDb = 12;

// `audio_map` of PATCH /api/v1/library/{id}: null (none) or a list of {out, in, gain_db?}. False
// with `error` on a wrong one (channels 1..64, gain -60..+12 dB, each crosspoint once).
bool parse_audio_map(const nlohmann::json& j, std::vector<Crosspoint>& out, std::string& error);
nlohmann::json audio_map_json(const std::vector<Crosspoint>& points);

// The crosspoints a clip plays with: its map, else a mono clip on outputs 1 and 2 (a clip whose
// original has one channel), else none (each channel to its own output, as before).
std::vector<Crosspoint> effective_map(bool has_map, const std::vector<Crosspoint>& map, int original_channels);

// The map at linear gains, for the output's audio loop. Empty: channel n to output n.
struct LinearPoint {
    int out = 0;  // 0-based
    int in = 0;   // 0-based
    float gain = 1.f;
    bool operator==(const LinearPoint& o) const { return out == o.out && in == o.in && gain == o.gain; }
};
std::vector<LinearPoint> linear_map(const std::vector<Crosspoint>& points);

// Adds `count` samples of a clip (interleaved, `sch` channels; `sample(i)` points at the first
// channel of sample i, or null where there is none) to `planar` (`channels` planes of `count`)
// through `map`, each sample times `gain(i)`. An empty map adds channel n to plane n.
template <class Sample, class Gain>
void mix_mapped(float* planar, int channels, std::uint32_t count, int sch, const std::vector<LinearPoint>& map, Sample sample, Gain gain) {
    for (std::uint32_t i = 0; i < count; ++i) {
        const float* s = sample(i);
        if (!s) continue;
        const float g = gain(i);
        if (map.empty()) {
            for (int c = 0; c < channels && c < sch; ++c) planar[static_cast<std::size_t>(c) * count + i] += g * s[c];
            continue;
        }
        for (const auto& p : map)
            if (p.out < channels && p.in < sch) planar[static_cast<std::size_t>(p.out) * count + i] += g * p.gain * s[p.in];
    }
}

// "1-2", "1,2", "3-4,7": the output channels the loudness is measured on (1-based, sorted, once).
std::vector<int> parse_channel_list(const std::string& text);

// The ffmpeg `pan` filter that turns the clip's first audio stream (`in_channels`) into the output
// channels `measured` through `points` (the effective map; empty: channel n to output n), so the
// loudness is measured on what plays there. "" when the clip has no audio.
std::string measure_pan(const std::vector<Crosspoint>& points, int in_channels, const std::vector<int>& measured);

// Per channel of the clip, from ffmpeg's astats log: peak and RMS (dBFS, -inf for digital
// silence) and whether it is silent (peak below -60 dBFS).
nlohmann::json parse_astats_channels(const std::string& log);

}  // namespace mtp
