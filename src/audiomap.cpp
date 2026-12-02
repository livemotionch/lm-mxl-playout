#include "audiomap.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <limits>
#include <set>
#include <sstream>

namespace mtp {

using json = nlohmann::json;

bool parse_audio_map(const json& j, std::vector<Crosspoint>& out, std::string& error) {
    out.clear();
    if (j.is_null()) return true;
    if (!j.is_array()) {
        error = "audio_map must be null or a list of {out, in, gain_db}";
        return false;
    }
    if (j.size() > static_cast<std::size_t>(kAudioMapMaxPoints)) {
        error = "audio_map has more than " + std::to_string(kAudioMapMaxPoints) + " crosspoints";
        return false;
    }
    std::set<std::pair<int, int>> seen;
    for (const auto& el : j) {
        if (!el.is_object() || !el.contains("out") || !el.contains("in") || !el.at("out").is_number_integer() || !el.at("in").is_number_integer()) {
            error = "each crosspoint of audio_map needs whole numbers out and in";
            return false;
        }
        Crosspoint p;
        p.out = el.at("out").get<int>();
        p.in = el.at("in").get<int>();
        if (p.out < 1 || p.out > kAudioMapMaxChannel || p.in < 1 || p.in > kAudioMapMaxChannel) {
            error = "audio_map channels count from 1 to " + std::to_string(kAudioMapMaxChannel);
            return false;
        }
        if (el.contains("gain_db")) {
            const auto& g = el.at("gain_db");
            if (!g.is_number() || !(g.get<double>() >= kAudioMapGainMinDb && g.get<double>() <= kAudioMapGainMaxDb)) {
                error = "audio_map gain_db must be a number from -60 to 12";
                return false;
            }
            p.gain_db = g.get<double>();
        }
        if (!seen.insert({p.out, p.in}).second) {
            error = "audio_map has out " + std::to_string(p.out) + " in " + std::to_string(p.in) + " twice";
            return false;
        }
        out.push_back(p);
    }
    std::sort(out.begin(), out.end(), [](const Crosspoint& a, const Crosspoint& b) { return a.out != b.out ? a.out < b.out : a.in < b.in; });
    return true;
}

json audio_map_json(const std::vector<Crosspoint>& points) {
    json arr = json::array();
    for (const auto& p : points) {
        json el{{"out", p.out}, {"in", p.in}};
        if (p.gain_db != 0) el["gain_db"] = p.gain_db;
        arr.push_back(el);
    }
    return arr;
}

std::vector<Crosspoint> effective_map(bool has_map, const std::vector<Crosspoint>& map, int original_channels) {
    if (has_map) return map;
    if (original_channels == 1) return {{1, 1, 0}, {2, 1, 0}};
    return {};
}

std::vector<LinearPoint> linear_map(const std::vector<Crosspoint>& points) {
    std::vector<LinearPoint> out;
    out.reserve(points.size());
    for (const auto& p : points) out.push_back({p.out - 1, p.in - 1, static_cast<float>(std::pow(10.0, p.gain_db / 20.0))});
    return out;
}

std::vector<int> parse_channel_list(const std::string& text) {
    std::set<int> set;
    std::stringstream ss(text);
    std::string part;
    while (std::getline(ss, part, ',')) {
        part.erase(std::remove_if(part.begin(), part.end(), [](unsigned char c) { return std::isspace(c); }), part.end());
        if (part.empty()) continue;
        const auto dash = part.find('-');
        try {
            const int a = std::stoi(part.substr(0, dash));
            const int b = dash == std::string::npos ? a : std::stoi(part.substr(dash + 1));
            for (int c = std::min(a, b); c <= std::max(a, b); ++c)
                if (c >= 1 && c <= kAudioMapMaxChannel) set.insert(c);
        } catch (...) {
        }
    }
    return {set.begin(), set.end()};
}

std::string measure_pan(const std::vector<Crosspoint>& points, int in_channels, const std::vector<int>& measured) {
    if (in_channels <= 0 || measured.empty()) return "";
    const auto n = measured.size();
    // A layout ebur128 weighs right: mono and stereo as such, 5.1 with its surrounds; else each
    // channel at 1.
    std::string layout = n == 1 ? "mono" : n == 2 ? "stereo" : n == 6 ? "5.1" : std::to_string(n) + "c";
    std::ostringstream os;
    os << "pan=" << layout;
    for (std::size_t k = 0; k < n; ++k) {
        const int out = measured[k];
        os << "|c" << k << "=";
        bool any = false;
        if (points.empty()) {
            if (out <= in_channels) {
                os << "c" << (out - 1);
                any = true;
            }
        } else {
            for (const auto& p : points) {
                if (p.out != out || p.in > in_channels) continue;
                char g[32];
                std::snprintf(g, sizeof g, "%.6f", std::pow(10.0, p.gain_db / 20.0));
                os << (any ? "+" : "") << g << "*c" << (p.in - 1);
                any = true;
            }
        }
        if (!any) os << "0*c0";  // nothing plays there: silence
    }
    return os.str();
}

json parse_astats_channels(const std::string& log) {
    json out = json::array();
    std::istringstream in(log);
    std::string line;
    auto value = [](const std::string& l, const std::string& key, double& v) {
        const auto at = l.find(key);
        if (at == std::string::npos) return false;
        const auto text = l.substr(at + key.size());
        if (text.find("-inf") != std::string::npos) v = -std::numeric_limits<double>::infinity();
        else {
            try {
                v = std::stod(text);
            } catch (...) {
                return false;
            }
        }
        return true;
    };
    while (std::getline(in, line)) {
        if (line.find("Parsed_astats") == std::string::npos) continue;
        double v = 0;
        if (line.find("] Channel: ") != std::string::npos) {
            out.push_back(json::object());
        } else if (!out.empty() && value(line, "Peak level dB: ", v)) {
            out.back()["peak_dbfs"] = std::isfinite(v) ? json(v) : json(nullptr);
            out.back()["silent"] = !std::isfinite(v) || v < -60;
        } else if (!out.empty() && value(line, "RMS level dB: ", v)) {
            out.back()["rms_dbfs"] = std::isfinite(v) ? json(v) : json(nullptr);
        }
    }
    return out;
}

}  // namespace mtp
