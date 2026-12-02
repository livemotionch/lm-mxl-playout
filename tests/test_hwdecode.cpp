// GPU decoding (PLAYER_HW_DECODE): the setting, which streams NVDEC takes, the fallback decision,
// and a direct clip that decodes on the CPU when no GPU is usable (the suite runs without one).
#include "config.hpp"
#include "direct.hpp"
#include "hwdecode.hpp"
#include "util.hpp"

#include <doctest.h>

extern "C" {
#include <libavutil/error.h>
}

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

using namespace mtp;

TEST_CASE("PLAYER_HW_DECODE parses auto, cuda and off") {
    CHECK(parse_hw_decode("auto") == HwDecode::Auto);
    CHECK(parse_hw_decode("") == HwDecode::Auto);
    CHECK(parse_hw_decode("cuda") == HwDecode::Cuda);
    CHECK(parse_hw_decode(" CUDA ") == HwDecode::Cuda);
    CHECK(parse_hw_decode("nvdec") == HwDecode::Cuda);
    CHECK(parse_hw_decode("off") == HwDecode::Off);
    CHECK(parse_hw_decode("cpu") == HwDecode::Off);
    CHECK_FALSE(parse_hw_decode("vaapi").has_value());
    CHECK_FALSE(parse_hw_decode("on").has_value());
    CHECK(std::string(hw_decode_name(HwDecode::Auto)) == "auto");
    CHECK(std::string(hw_decode_name(HwDecode::Cuda)) == "cuda");
    CHECK(std::string(hw_decode_name(HwDecode::Off)) == "off");
}

TEST_CASE("PLAYER_HW_DECODE from the environment and the config file, auto by default, a bad value refused") {
    const auto file = std::filesystem::temp_directory_path() / ("mtp-hw-" + std::to_string(::getpid()) + ".json");
    const auto value_of = [](const Config& c) {
        for (const auto& s : c.settings)
            if (s.key == "PLAYER_HW_DECODE") return s.value + "/" + s.source;
        return std::string("missing");
    };
    {
        const char* env[] = {"NMOS_SEED=hw-unit", "NMOS_HOST_ADDRESS=10.0.0.1", nullptr};
        const auto cfg = load_config("/tmp/does-not-exist-player.json", env);
        CHECK(cfg.hw_decode == "auto");
        CHECK(value_of(cfg) == "auto/default");
    }
    {
        std::ofstream(file) << R"({"hw_decode": "off"})";
        const char* env[] = {"NMOS_SEED=hw-unit", "NMOS_HOST_ADDRESS=10.0.0.1", nullptr};
        const auto cfg = load_config(file.string(), env);
        CHECK(cfg.hw_decode == "off");
        CHECK(value_of(cfg) == "off/file");
        const char* env2[] = {"NMOS_SEED=hw-unit", "NMOS_HOST_ADDRESS=10.0.0.1", "PLAYER_HW_DECODE=NVDEC", nullptr};
        const auto cfg2 = load_config(file.string(), env2);
        CHECK(cfg2.hw_decode == "cuda");  // normalised
        CHECK(value_of(cfg2) == "cuda/environment");
    }
    const char* bad[] = {"NMOS_SEED=hw-unit", "NMOS_HOST_ADDRESS=10.0.0.1", "PLAYER_HW_DECODE=gpu", nullptr};
    CHECK_THROWS_AS(load_config("/tmp/does-not-exist-player.json", bad), ConfigError);
    std::filesystem::remove(file);
}

TEST_CASE("NVDEC takes H.264 4:2:0 8-bit, HEVC and VP9 up to 12-bit, AV1 up to 10-bit; not 4:2:2, ProRes or DNxHD") {
    CHECK(nvdec_unsupported_reason({"h264", 1920, 1080, "yuv420p"}).empty());
    CHECK(nvdec_unsupported_reason({"h264", 1920, 1080, "yuvj420p"}).empty());
    CHECK(nvdec_unsupported_reason({"h264", 1920, 1080, ""}).empty());  // not known: the driver decides
    CHECK_FALSE(nvdec_unsupported_reason({"h264", 1920, 1080, "yuv420p10le"}).empty());  // High 10
    CHECK_FALSE(nvdec_unsupported_reason({"h264", 1920, 1080, "yuv422p"}).empty());      // High 4:2:2
    CHECK_FALSE(nvdec_unsupported_reason({"h264", 4096 + 16, 2160, "yuv420p"}).empty());
    CHECK(nvdec_unsupported_reason({"hevc", 3840, 2160, "yuv420p10le"}).empty());
    CHECK(nvdec_unsupported_reason({"hevc", 3840, 2160, "yuv444p12le"}).empty());
    CHECK_FALSE(nvdec_unsupported_reason({"hevc", 3840, 2160, "yuv422p10le"}).empty());
    CHECK_FALSE(nvdec_unsupported_reason({"hevc", 128, 72, "yuv420p"}).empty());  // under 144x144
    CHECK(nvdec_unsupported_reason({"vp9", 1920, 1080, "yuv420p10le"}).empty());
    CHECK_FALSE(nvdec_unsupported_reason({"vp9", 1920, 1080, "yuv444p"}).empty());
    CHECK(nvdec_unsupported_reason({"av1", 1920, 1080, "yuv420p10le"}).empty());
    CHECK_FALSE(nvdec_unsupported_reason({"av1", 1920, 1080, "yuv420p12le"}).empty());
    CHECK(nvdec_unsupported_reason({"mpeg2video", 1920, 1080, "yuv420p"}).empty());
    CHECK_FALSE(nvdec_unsupported_reason({"mpeg2video", 1920, 1080, "yuv422p"}).empty());
    CHECK(nvdec_unsupported_reason({"mpeg4", 160, 90, "yuv420p"}).empty());
    CHECK_FALSE(nvdec_unsupported_reason({"prores", 1920, 1080, "yuv422p10le"}).empty());
    CHECK_FALSE(nvdec_unsupported_reason({"dnxhd", 1920, 1080, "yuv422p"}).empty());
    CHECK(nvdec_unsupported_reason({"prores", 1920, 1080, "yuv422p10le"}).find("prores") != std::string::npos);
}

TEST_CASE("the fallback decision: off never tries the GPU, auto falls back with an info line, cuda with a warning") {
    // off: CPU, nothing logged, whatever the GPU.
    auto p = plan_hw_decode(HwDecode::Off, true, "", true);
    CHECK_FALSE(p.gpu);
    CHECK(p.log == HwLog::None);
    // Everything there: the GPU, in auto and in cuda.
    for (auto m : {HwDecode::Auto, HwDecode::Cuda}) {
        p = plan_hw_decode(m, true, "", true);
        CHECK(p.gpu);
        CHECK(p.log == HwLog::Info);
    }
    // No device: CPU; auto says so once at info level, cuda warns.
    p = plan_hw_decode(HwDecode::Auto, true, "", false, "CUDA device: Operation not permitted");
    CHECK_FALSE(p.gpu);
    CHECK(p.log == HwLog::Info);
    CHECK(p.message.find("no usable NVIDIA device") != std::string::npos);
    CHECK(p.message.find("Operation not permitted") != std::string::npos);
    p = plan_hw_decode(HwDecode::Cuda, true, "", false);
    CHECK_FALSE(p.gpu);
    CHECK(p.log == HwLog::Warn);
    // The stream is not one NVDEC decodes, or this FFmpeg has no CUDA decoder for it.
    p = plan_hw_decode(HwDecode::Cuda, true, "NVDEC does not decode prores", true);
    CHECK_FALSE(p.gpu);
    CHECK(p.log == HwLog::Warn);
    CHECK(p.message.find("prores") != std::string::npos);
    p = plan_hw_decode(HwDecode::Auto, false, "", true);
    CHECK_FALSE(p.gpu);
    CHECK(p.log == HwLog::Info);
    CHECK(p.message.find("CUDA decoder") != std::string::npos);
}

TEST_CASE("a GPU decode error falls back; a damaged packet, EAGAIN and EOF do not") {
    CHECK(hw_error_needs_fallback(AVERROR_EXTERNAL));
    CHECK(hw_error_needs_fallback(AVERROR(ENOMEM)));
    CHECK(hw_error_needs_fallback(AVERROR(ENOSYS)));
    CHECK(hw_error_needs_fallback(AVERROR_BUG));
    CHECK_FALSE(hw_error_needs_fallback(AVERROR_INVALIDDATA));
    CHECK_FALSE(hw_error_needs_fallback(AVERROR(EAGAIN)));
    CHECK_FALSE(hw_error_needs_fallback(AVERROR_EOF));
    CHECK_FALSE(hw_error_needs_fallback(0));
}

TEST_CASE("the decode mode is part of a direct clip's key") {
    DirectSpec a;
    a.path = "/x/original.mp4";
    DirectSpec b = a;
    b.hw = "off";
    CHECK(a.key() != b.key());
    DirectSpec back;
    REQUIRE(DirectSpec::parse(b.key(), back));
    CHECK(back.hw == "off");
    // A key written before the setting existed decodes as auto.
    REQUIRE(DirectSpec::parse(R"(direct:{"path":"/x/original.mp4"})", back));
    CHECK(back.hw == "auto");
}
