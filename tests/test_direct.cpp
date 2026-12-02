// Direct play: an original decoded and conformed while it plays (direct.cpp), and uploads that
// play without a conversion (media.cpp).
#include "decode.hpp"
#include "direct.hpp"
#include "format.hpp"
#include "hwdecode.hpp"
#include "media.hpp"
#include "v210.hpp"

#include <doctest.h>
#include <nlohmann/json.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
}

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <unistd.h>

using namespace mtp;

namespace {

constexpr int kSrcFps = 30;
constexpr int kSrcFrames = 45;  // 1.5 s
constexpr int kSrcRate = 44100;

// Source frame i is flat grey with 8-bit luma 20 + 4 i.
int src_luma(int i) { return 20 + 4 * i; }

// A test file written with libavformat (the image build has no ffmpeg program): MPEG-4 video at
// 160x90, 30 fps, a key frame every 12 frames and B-frames (so a seek decodes forward to its
// frame), and 44.1 kHz stereo PCM, the left channel at 0.25, the right at -0.5.
bool write_clip(const std::string& path, bool video, bool audio) {
    AVFormatContext* oc = nullptr;
    if (avformat_alloc_output_context2(&oc, nullptr, "matroska", path.c_str()) < 0) return false;
    AVCodecContext* venc = nullptr;
    AVCodecContext* aenc = nullptr;
    AVStream* vs = nullptr;
    AVStream* as = nullptr;
    if (video) {
        const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
        if (!c) return false;
        vs = avformat_new_stream(oc, nullptr);
        venc = avcodec_alloc_context3(c);
        venc->width = 160;
        venc->height = 90;
        venc->pix_fmt = AV_PIX_FMT_YUV420P;
        venc->time_base = AVRational{1, kSrcFps};
        venc->framerate = AVRational{kSrcFps, 1};
        venc->gop_size = 12;
        venc->max_b_frames = 2;
        venc->bit_rate = 400000;
        if (oc->oformat->flags & AVFMT_GLOBALHEADER) venc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (avcodec_open2(venc, c, nullptr) < 0) return false;
        avcodec_parameters_from_context(vs->codecpar, venc);
        vs->time_base = venc->time_base;
    }
    if (audio) {
        const AVCodec* c = avcodec_find_encoder(AV_CODEC_ID_PCM_S16LE);
        as = avformat_new_stream(oc, nullptr);
        aenc = avcodec_alloc_context3(c);
        aenc->sample_fmt = AV_SAMPLE_FMT_S16;
        aenc->sample_rate = kSrcRate;
        av_channel_layout_default(&aenc->ch_layout, 2);
        aenc->time_base = AVRational{1, kSrcRate};
        if (avcodec_open2(aenc, c, nullptr) < 0) return false;
        avcodec_parameters_from_context(as->codecpar, aenc);
        as->time_base = aenc->time_base;
    }
    if (avio_open(&oc->pb, path.c_str(), AVIO_FLAG_WRITE) < 0) return false;
    if (avformat_write_header(oc, nullptr) < 0) return false;
    AVPacket* pkt = av_packet_alloc();
    auto drain = [&](AVCodecContext* enc, AVStream* st) {
        while (avcodec_receive_packet(enc, pkt) == 0) {
            av_packet_rescale_ts(pkt, enc->time_base, st->time_base);
            pkt->stream_index = st->index;
            av_interleaved_write_frame(oc, pkt);
        }
    };
    if (video) {
        AVFrame* f = av_frame_alloc();
        f->format = AV_PIX_FMT_YUV420P;
        f->width = 160;
        f->height = 90;
        av_frame_get_buffer(f, 0);
        for (int i = 0; i < kSrcFrames; ++i) {
            av_frame_make_writable(f);
            for (int y = 0; y < 90; ++y) std::memset(f->data[0] + y * f->linesize[0], src_luma(i), 160);
            for (int y = 0; y < 45; ++y) {
                std::memset(f->data[1] + y * f->linesize[1], 128, 80);
                std::memset(f->data[2] + y * f->linesize[2], 128, 80);
            }
            f->pts = i;
            avcodec_send_frame(venc, f);
            drain(venc, vs);
        }
        avcodec_send_frame(venc, nullptr);
        drain(venc, vs);
        av_frame_free(&f);
    }
    if (audio) {
        AVFrame* f = av_frame_alloc();
        f->format = AV_SAMPLE_FMT_S16;
        f->sample_rate = kSrcRate;
        av_channel_layout_default(&f->ch_layout, 2);
        f->nb_samples = 1024;
        av_frame_get_buffer(f, 0);
        const int total = kSrcRate * kSrcFrames / kSrcFps;
        for (int s = 0; s < total; s += 1024) {
            av_frame_make_writable(f);
            f->nb_samples = std::min(1024, total - s);
            auto* d = reinterpret_cast<std::int16_t*>(f->data[0]);
            for (int i = 0; i < f->nb_samples; ++i) {
                d[2 * i] = 8192;
                d[2 * i + 1] = -16384;
            }
            f->pts = s;
            avcodec_send_frame(aenc, f);
            drain(aenc, as);
        }
        avcodec_send_frame(aenc, nullptr);
        drain(aenc, as);
        av_frame_free(&f);
    }
    av_write_trailer(oc);
    av_packet_free(&pkt);
    if (venc) avcodec_free_context(&venc);
    if (aenc) avcodec_free_context(&aenc);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    return true;
}

int center_luma(const std::vector<std::uint8_t>& v210, const VideoFormat& fmt) {
    std::vector<std::uint16_t> y(static_cast<std::size_t>(fmt.width)), cb(static_cast<std::size_t>(fmt.width / 2)), cr(cb.size());
    unpack_v210_line(v210.data() + static_cast<std::size_t>(fmt.height / 2) * v210_line_stride(fmt.width), fmt.width, y.data(), cb.data(), cr.data());
    return y[static_cast<std::size_t>(fmt.width / 2)];
}

// The source frame a 10-bit luma came from.
int source_frame(int luma10) { return static_cast<int>(std::lround((luma10 / 4.0 - 20) / 4.0)); }

std::filesystem::path temp_dir(const char* name) {
    const auto dir = std::filesystem::temp_directory_path() / (std::string(name) + "-" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

}  // namespace

TEST_CASE("direct spec keys round-trip, and a mezzanine path is not one") {
    DirectSpec s;
    s.path = "/data/library/x/original.mp4";
    s.fit = "fill";
    s.scan = "interlaced_tff";
    s.color_space = "bt470bg";
    s.threads = 3;
    DirectSpec back;
    REQUIRE(DirectSpec::parse(s.key(), back));
    CHECK(back.path == s.path);
    CHECK(back.fit == "fill");
    CHECK(back.scan == "interlaced_tff");
    CHECK(back.color_space == "bt470bg");
    CHECK(back.threads == 3);
    CHECK_FALSE(DirectSpec::parse("/data/library/x/mezz-1080p50.mov", back));
    CHECK(direct_frames(1.5, *parse_format("720p25")) == 38);
    CHECK(direct_frames(0, *parse_format("720p25")) == 1);
    // The conversion and direct play conform with the same filters.
    const auto i50 = conform_filter("fit", "drop", "interlaced_tff", "smpte170m", *parse_format("1080i25"));
    CHECK(i50.find("bwdif") != std::string::npos);
    CHECK(i50.find("colorspace=all=bt709") != std::string::npos);
    CHECK(i50.find("fps=50/1") != std::string::npos);
    CHECK(i50.find("tinterlace=mode=interleave_top") != std::string::npos);
    CHECK(conform_filter("fill", "drop", "progressive", "", *parse_format("720p25")).find("force_original_aspect_ratio=increase") != std::string::npos);
}

TEST_CASE("a direct video plays any frame: frame-rate conformed, seek to the same picture, the last frame held, its audio at 48 kHz") {
    const auto dir = temp_dir("mtp-direct");
    const auto path = (dir / "clip.mkv").string();
    REQUIRE(write_clip(path, true, true));
    const VideoFormat fmt = *parse_format("720p25");
    DirectSpec spec;
    spec.path = path;
    DirectReader reader;
    std::string err;
    REQUIRE(reader.open(spec, fmt, err));
    CHECK(reader.channels() == 2);
    const std::int64_t frames = direct_frames(1.5, fmt);  // 38 output frames
    std::vector<std::uint8_t> v210(v210_size(fmt.width, fmt.height));
    std::vector<int> seq;
    int prev = -1;
    for (std::int64_t k = 0; k < frames; ++k) {
        REQUIRE_MESSAGE(reader.read(k, v210.data(), nullptr, 0, 0, err), err);
        const int luma = center_luma(v210, fmt);
        seq.push_back(luma);
        const int src = source_frame(luma);
        INFO("frame " << k << " luma " << luma << " source frame " << src);
        // 30 to 25 fps: output frame k shows the source frame at its time (k * 1.2), one either side.
        CHECK(std::abs(src - static_cast<int>(std::lround(k * 1.2))) <= 1);
        CHECK(src >= prev);
        prev = src;
    }
    // A seek (backwards and forwards, into a GOP) gives the frame a sequential read gave.
    for (std::int64_t k : {10, 3, 31, 17, 0, 37}) {
        REQUIRE_MESSAGE(reader.read(k, v210.data(), nullptr, 0, 0, err), err);
        INFO("seek to frame " << k);
        CHECK(center_luma(v210, fmt) == seq[static_cast<std::size_t>(k)]);
    }
    // After the end of the file the last frame is held.
    REQUIRE(reader.read(frames + 5, v210.data(), nullptr, 0, 0, err));
    CHECK(center_luma(v210, fmt) == seq.back());
    // Audio of frame 12 (samples from 23040 on), resampled to 48 kHz: left 0.25, right -0.5.
    const int count = static_cast<int>(samples_in_grain(12, fmt.frame_rate));
    std::vector<float> audio(static_cast<std::size_t>(count) * 2);
    REQUIRE(reader.read(12, v210.data(), audio.data(), samples_until_grain(12, fmt.frame_rate), count, err));
    CHECK(count == 1920);
    CHECK(audio[static_cast<std::size_t>(count)] == doctest::Approx(0.25).epsilon(0.01));
    CHECK(audio[static_cast<std::size_t>(count) + 1] == doctest::Approx(-0.5).epsilon(0.01));
    CHECK(center_luma(v210, fmt) == seq[12]);
    // And sequentially on, without a gap in the samples.
    REQUIRE(reader.read(13, v210.data(), audio.data(), samples_until_grain(13, fmt.frame_rate), count, err));
    CHECK(audio[0] == doctest::Approx(0.25).epsilon(0.01));
    CHECK(audio[2 * static_cast<std::size_t>(count) - 1] == doctest::Approx(-0.5).epsilon(0.01));
    std::filesystem::remove_all(dir);
}

TEST_CASE("a direct video decodes the same pictures with PLAYER_HW_DECODE off and cuda (on the CPU when no GPU is usable)") {
    const auto dir = temp_dir("mtp-direct-hw");
    const auto path = (dir / "clip.mkv").string();
    REQUIRE(write_clip(path, true, true));
    const VideoFormat fmt = *parse_format("720p25");
    std::vector<std::uint8_t> v210(v210_size(fmt.width, fmt.height));
    std::string err;
    std::vector<int> cpu, cuda;
    for (const char* mode : {"off", "cuda"}) {
        DirectSpec spec;
        spec.path = path;
        spec.hw = mode;
        DirectReader reader;
        REQUIRE(reader.open(spec, fmt, err));
        const std::string decoder = reader.decoder();
        if (std::string(mode) == "off") CHECK(decoder == "cpu");
        else CHECK((decoder == "cpu" || decoder == "nvdec"));
        auto& seq = std::string(mode) == "off" ? cpu : cuda;
        for (std::int64_t k : {0, 1, 2, 3, 20, 7, 30}) {
            REQUIRE_MESSAGE(reader.read(k, v210.data(), nullptr, 0, 0, err), err);
            seq.push_back(center_luma(v210, fmt));
        }
        CHECK(std::string(reader.decoder()) != "none");
    }
    REQUIRE(cpu.size() == cuda.size());
    for (std::size_t i = 0; i < cpu.size(); ++i) CHECK(std::abs(cpu[i] - cuda[i]) <= 4);
    std::filesystem::remove_all(dir);
}

TEST_CASE("a GPU decode that fails mid-clip goes on on the CPU with the same pictures (checked where a GPU is usable)") {
    const auto dir = temp_dir("mtp-direct-hw-fault");
    const auto path = (dir / "clip.mkv").string();
    REQUIRE(write_clip(path, true, true));
    const VideoFormat fmt = *parse_format("720p25");
    std::vector<std::uint8_t> v210(v210_size(fmt.width, fmt.height));
    std::string err;
    std::vector<int> want;
    {
        DirectSpec spec;
        spec.path = path;
        spec.hw = "off";
        DirectReader reader;
        REQUIRE(reader.open(spec, fmt, err));
        for (std::int64_t k = 0; k < 20; ++k) {
            REQUIRE(reader.read(k, v210.data(), nullptr, 0, 0, err));
            want.push_back(center_luma(v210, fmt));
        }
    }
    set_hw_decode_fault_after(6);
    DirectSpec spec;
    spec.path = path;
    spec.hw = "cuda";
    DirectReader reader;
    REQUIRE(reader.open(spec, fmt, err));
    set_hw_decode_fault_after(-1);
    const bool gpu = std::string(reader.decoder()) == "nvdec";
    const auto before = hw_decode_fallbacks();
    for (std::int64_t k = 0; k < 20; ++k) {
        REQUIRE_MESSAGE(reader.read(k, v210.data(), nullptr, 0, 0, err), err);
        INFO("frame " << k << (gpu ? " (GPU)" : " (no GPU: CPU)"));
        CHECK(std::abs(center_luma(v210, fmt) - want[static_cast<std::size_t>(k)]) <= 4);
    }
    CHECK(std::string(reader.decoder()) == "cpu");
    if (gpu) CHECK(hw_decode_fallbacks() == before + 1);
    std::filesystem::remove_all(dir);
}

TEST_CASE("a direct file of audio only plays black with its audio") {
    const auto dir = temp_dir("mtp-direct-audio");
    const auto path = (dir / "sound.mkv").string();
    REQUIRE(write_clip(path, false, true));
    const VideoFormat fmt = *parse_format("720p25");
    DirectSpec spec;
    spec.path = path;
    DirectReader reader;
    std::string err;
    REQUIRE(reader.open(spec, fmt, err));
    CHECK(reader.channels() == 2);
    std::vector<std::uint8_t> v210(v210_size(fmt.width, fmt.height));
    std::vector<float> audio(1920 * 2);
    REQUIRE(reader.read(5, v210.data(), audio.data(), samples_until_grain(5, fmt.frame_rate), 1920, err));
    CHECK(center_luma(v210, fmt) == kYBlack);
    CHECK(audio[1920] == doctest::Approx(0.25).epsilon(0.01));
    std::filesystem::remove_all(dir);
}

TEST_CASE("an upload plays as it is: no conversion job, a direct entry per format; convert or an option that needs it converts") {
    const auto dir = temp_dir("mtp-direct-library");
    const auto clip = (dir / "clip.mkv").string();
    REQUIRE(write_clip(clip, true, true));
    Config cfg;
    cfg.library_dir = (dir / "library").string();
    const VideoFormat fmt = *parse_format("720p25");
    Library library(cfg);  // not started: a conversion would stay queued
    const auto item = library.ingest_file(clip, "clip.mkv", nlohmann::json::object(), fmt);
    CHECK(item.direct);
    CHECK(item.type == ItemType::Video);
    const auto conv = library.get(item.id).conversions.at(fmt.name);
    CHECK(conv.at("status") == "ready");
    CHECK(conv.at("direct") == true);
    CHECK(conv.at("frames") == 38);
    CHECK(conv.at("audio_channels") == 2);
    CHECK(library.jobs().empty());
    CHECK(std::filesystem::exists(std::filesystem::path(library.item_dir(item.id)) / "thumb.jpg"));
    // Another output format: an entry with its frame count, still no job.
    library.ensure_format(item.id, *parse_format("1080p50"));
    CHECK(library.get(item.id).conversions.at("1080p50").at("frames") == 75);
    CHECK(library.jobs().empty());
    // To a conversion and back to direct.
    std::string err;
    REQUIRE(library.reconvert(item.id, {{"direct", false}}, fmt, err));
    CHECK_FALSE(library.get(item.id).direct);
    CHECK(library.jobs().size() == 1);
    CHECK_FALSE(library.reconvert(item.id, {{"direct", true}}, fmt, err));  // its conversion is queued
    // An option only a conversion applies converts.
    std::filesystem::copy_file(clip, dir / "loud.mkv");
    const auto loud = library.ingest_file((dir / "loud.mkv").string(), "loud", {{"fps_mode", "motion"}}, fmt);
    CHECK_FALSE(loud.direct);
    CHECK(library.get(loud.id).conversions.at(fmt.name).at("status") == "queued");
    // Not a media file: refused with a reason, not "ready".
    std::ofstream(dir / "junk.bin") << "not media";
    const auto junk = library.ingest_file((dir / "junk.bin").string(), "junk", nlohmann::json::object(), fmt);
    CHECK(library.get(junk.id).conversions.at(fmt.name).at("status") == "failed");
    std::filesystem::remove_all(dir);
}

TEST_CASE("the loudness summary of ebur128 is read, and the gain to the target keeps the true peak at -1 dBTP") {
    const std::string log = "[Parsed_ebur128_0 @ 0x1] Summary:\n\n  Integrated loudness:\n    I:         -18.3 LUFS\n    Threshold: -28.4 LUFS\n\n"
                            "  Loudness range:\n    LRA:         4.2 LU\n    Threshold:  -38.0 LUFS\n\n  True peak:\n    Peak:       -6.5 dBFS\n";
    nlohmann::json m;
    REQUIRE(parse_ebur128(log, m));
    CHECK(m.at("integrated_lufs") == doctest::Approx(-18.3));
    CHECK(m.at("lra_lu") == doctest::Approx(4.2));
    CHECK(m.at("true_peak_dbtp") == doctest::Approx(-6.5));
    CHECK_FALSE(m.contains("silent"));
    nlohmann::json quiet;
    REQUIRE(parse_ebur128("Summary:\n    I:         -70.0 LUFS\n    LRA:   0.0 LU\n    Peak:       -inf dBFS\n", quiet));
    CHECK(quiet.value("silent", false));
    CHECK(quiet.at("true_peak_dbtp").is_null());
    nlohmann::json none;
    CHECK_FALSE(parse_ebur128("Output file is empty, nothing was encoded", none));

    bool limited = true;
    CHECK(gain_to_target(-18.3, -6.5, -23, &limited) == doctest::Approx(-4.7));
    CHECK_FALSE(limited);
    CHECK(gain_to_target(-35, -5, -23, &limited) == doctest::Approx(4));  // +12 would peak at +7 dBTP
    CHECK(limited);
    CHECK(gain_to_target(-90, -80, -23) == doctest::Approx(kGainMaxDb));
    CHECK(gain_to_target(0, std::nan(""), -23) == doctest::Approx(-23));
}

TEST_CASE("a clip's level: gain by hand, the automatic level from the measurement, checked input, kept in the library") {
    const auto dir = temp_dir("mtp-level");
    const auto clip = (dir / "clip.mkv").string();
    REQUIRE(write_clip(clip, true, true));
    Config cfg;
    cfg.library_dir = (dir / "library").string();
    const VideoFormat fmt = *parse_format("720p25");
    std::string id;
    {
        Library library(cfg);  // not started: the measurement stays queued
        const auto item = library.ingest_file(clip, "clip.mkv", {{"loudness", true}}, fmt);
        id = item.id;
        CHECK(item.direct);  // the level needs no conversion
        CHECK(library.get(id).level.at("status") == "queued");
        CHECK(library.get(id).gain_db == 0);  // automatic, but not measured yet
        std::string err;
        REQUIRE(library.set_level(id, {{"gain_db", -6.5}}, err));
        CHECK(library.get(id).gain_db == -6.5);
        CHECK_FALSE(library.get(id).loudness);  // a gain by hand ends the automatic level
        CHECK_FALSE(library.set_level(id, {{"gain_db", 30}}, err));
        CHECK_FALSE(library.set_level(id, {{"gain_db", "loud"}}, err));
        CHECK(library.get(id).gain_db == -6.5);
        CHECK_FALSE(library.set_level("nope", {{"gain_db", 0}}, err));
        // A video without audio has no level.
        std::filesystem::path silent = dir / "silent.mkv";
        REQUIRE(write_clip(silent.string(), true, false));
        CHECK(library.get(library.ingest_file(silent.string(), "silent", nlohmann::json::object(), fmt).id).level.at("status") == "none");
        CHECK_FALSE(library.set_level(library.list().back().id, {{"measure", true}}, err));
    }
    {
        Library library(cfg);  // the gain is kept; the measurement is still queued
        CHECK(library.get(id).gain_db == -6.5);
        CHECK(library.get(id).level.at("status") == "queued");
    }
    // With ffmpeg (the runtime image, not the build stage): measured, and the automatic level set.
    if (std::system("ffmpeg -hide_banner -version > /dev/null 2>&1") == 0) {
        const auto tone = (dir / "tone.wav").string();
        REQUIRE(std::system(("ffmpeg -hide_banner -loglevel error -y -f lavfi -i sine=frequency=1000:duration=3:sample_rate=48000 -af volume=-12dB -ac 2 " + tone).c_str()) == 0);
        Library library(cfg);
        const auto item = library.ingest_file(tone, "tone", {{"loudness", true}}, fmt);
        library.start();
        for (int i = 0; i < 200 && library.get(item.id).level.value("status", "") != "ready"; ++i) usleep(50000);
        const auto got = library.get(item.id);
        library.stop();
        REQUIRE(got.level.at("status") == "ready");
        const double lufs = got.level.at("integrated_lufs").get<double>();
        // A 1 kHz sine at -30 dBFS peak, upmixed to two channels at -3 dB each: -33 LUFS.
        CHECK(lufs == doctest::Approx(-33.0).epsilon(0.02));
        CHECK(lufs + got.gain_db == doctest::Approx(-23).epsilon(0.01));
    }
    std::filesystem::remove_all(dir);
}

TEST_CASE("an item converted with loudnorm before the clip level is converted again, and measured") {
    const auto dir = temp_dir("mtp-level-legacy");
    std::filesystem::create_directories(dir / "library");
    nlohmann::json old = nlohmann::json::array({{{"id", "old"},
                                                 {"name", "old"},
                                                 {"type", "video"},
                                                 {"original", {{"filename", "original.mp4"}, {"audio_codec", "aac"}, {"audio_channels", 2}}},
                                                 {"loudness", true},
                                                 {"conversions", {{"720p25", {{"status", "ready"}, {"frames", 25}}}}}}});
    std::ofstream(dir / "library" / "index.json") << old.dump();
    Config cfg;
    cfg.library_dir = (dir / "library").string();
    Library library(cfg);
    const auto it = library.get("old");
    CHECK(it.loudness);
    CHECK(it.conversions.at("720p25").value("status", "") == "");  // made again, without loudnorm
    CHECK(it.level.at("status") == "queued");
    std::filesystem::remove_all(dir);
}

TEST_CASE("an audio map: checked, sorted, kept; a mono clip plays on 1 and 2; none plays channel n on n") {
    std::vector<Crosspoint> m;
    std::string err;
    REQUIRE(parse_audio_map(nlohmann::json::parse(R"([{"out":2,"in":1},{"out":1,"in":2,"gain_db":-3}])"), m, err));
    REQUIRE(m.size() == 2);
    CHECK(m[0].out == 1);
    CHECK(m[0].gain_db == -3);
    CHECK(audio_map_json(m) == nlohmann::json::parse(R"([{"out":1,"in":2,"gain_db":-3.0},{"out":2,"in":1}])"));
    CHECK(parse_audio_map(nullptr, m, err));
    CHECK(m.empty());
    CHECK_FALSE(parse_audio_map(nlohmann::json::parse(R"([{"out":0,"in":1}])"), m, err));
    CHECK_FALSE(parse_audio_map(nlohmann::json::parse(R"([{"out":1,"in":65}])"), m, err));
    CHECK_FALSE(parse_audio_map(nlohmann::json::parse(R"([{"out":1,"in":1,"gain_db":20}])"), m, err));
    CHECK_FALSE(parse_audio_map(nlohmann::json::parse(R"([{"out":1,"in":1},{"out":1,"in":1,"gain_db":-1}])"), m, err));
    CHECK_FALSE(parse_audio_map(nlohmann::json::parse(R"({"out":1})"), m, err));

    CHECK(effective_map(false, {}, 2).empty());
    CHECK(effective_map(false, {}, 1) == std::vector<Crosspoint>{{1, 1, 0}, {2, 1, 0}});
    CHECK(effective_map(true, {}, 1).empty());  // an empty map is silence, not the default
    CHECK(effective_map(true, {{1, 2, 0}}, 2) == std::vector<Crosspoint>{{1, 2, 0}});
}

TEST_CASE("mixing through an audio map: swap, one side on both, a downmix, and none") {
    // Two samples of a 3-channel clip.
    const std::vector<float> clip = {0.1f, 0.2f, 0.4f, 0.1f, 0.2f, 0.4f};
    auto run = [&](const std::vector<Crosspoint>& points, int channels) {
        std::vector<float> planar(static_cast<std::size_t>(channels) * 2, 0.f);
        mix_mapped(planar.data(), channels, 2, 3, linear_map(points), [&](std::uint32_t i) { return clip.data() + i * 3; }, [](std::uint32_t) { return 1.f; });
        return planar;  // plane by plane
    };
    auto swap = run({{1, 2, 0}, {2, 1, 0}}, 2);
    CHECK(swap[0] == doctest::Approx(0.2f));
    CHECK(swap[2] == doctest::Approx(0.1f));
    auto left = run({{1, 1, 0}, {2, 1, 0}}, 2);
    CHECK(left[2] == doctest::Approx(0.1f));
    auto mono = run({{1, 1, -6.0206}, {1, 2, -6.0206}}, 2);
    CHECK(mono[0] == doctest::Approx(0.15f).epsilon(0.001));
    CHECK(mono[2] == 0.f);  // output 2 takes nothing
    auto as_is = run({}, 2);  // channel n on n, the third left out
    CHECK(as_is[0] == doctest::Approx(0.1f));
    CHECK(as_is[2] == doctest::Approx(0.2f));
    auto wide = run({{4, 3, 0}}, 2);  // an output the output does not have is left out
    CHECK(wide[0] == 0.f);
}

TEST_CASE("the loudness is measured on the programme's channels through the map; astats per channel is read") {
    CHECK(parse_channel_list("1-2") == std::vector<int>{1, 2});
    CHECK(parse_channel_list("3,1-2, 9") == std::vector<int>{1, 2, 3, 9});
    CHECK(parse_channel_list("x").empty());
    CHECK(measure_pan({}, 16, {1, 2}) == "pan=stereo|c0=c0|c1=c1");
    CHECK(measure_pan({}, 1, {1, 2}) == "pan=stereo|c0=c0|c1=0*c0");
    CHECK(measure_pan({{1, 2, 0}, {2, 2, 0}}, 2, {1, 2}) == "pan=stereo|c0=1.000000*c1|c1=1.000000*c1");
    CHECK(measure_pan({{1, 3, -6.0206}, {1, 4, -6.0206}}, 6, {1}) == "pan=mono|c0=0.500000*c2+0.500000*c3");

    const std::string log = "[Parsed_astats_3 @ 0x1] Channel: 1\n[Parsed_astats_3 @ 0x1] Peak level dB: -18.0\n[Parsed_astats_3 @ 0x1] RMS level dB: -21.0\n"
                            "[Parsed_astats_3 @ 0x1] Channel: 2\n[Parsed_astats_3 @ 0x1] Peak level dB: -inf\n[Parsed_astats_3 @ 0x1] RMS level dB: -inf\n"
                            "[Parsed_astats_3 @ 0x1] Channel: 3\n[Parsed_astats_3 @ 0x1] Peak level dB: -75.5\n";
    const auto ch = parse_astats_channels(log);
    REQUIRE(ch.size() == 3);
    CHECK(ch[0].at("peak_dbfs") == doctest::Approx(-18.0));
    CHECK_FALSE(ch[0].at("silent").get<bool>());
    CHECK(ch[1].at("peak_dbfs").is_null());
    CHECK(ch[1].at("silent").get<bool>());
    CHECK(ch[2].at("silent").get<bool>());  // under -60 dBFS
}

TEST_CASE("a clip's audio map: set, checked, kept, measured again; a 16-channel deliverable is measured on 1-2") {
    const auto dir = temp_dir("mtp-audiomap");
    Config cfg;
    cfg.library_dir = (dir / "library").string();
    const VideoFormat fmt = *parse_format("720p25");
    const bool have_ffmpeg = std::system("ffmpeg -hide_banner -version > /dev/null 2>&1") == 0;
    if (!have_ffmpeg) {
        std::filesystem::remove_all(dir);
        return;
    }
    // The programme (a 1 kHz tone) on 1-2, the same tone on 3-16 (stems, international sound).
    const auto wide = (dir / "wide.wav").string();
    REQUIRE(std::system(("ffmpeg -hide_banner -loglevel error -y -f lavfi -i sine=frequency=1000:duration=3:sample_rate=48000 -filter_complex "
                         "\"[0]volume=-12dB,asplit=16[a0][a1][a2][a3][a4][a5][a6][a7][a8][a9][a10][a11][a12][a13][a14][a15];"
                         "[a0][a1][a2][a3][a4][a5][a6][a7][a8][a9][a10][a11][a12][a13][a14][a15]amerge=inputs=16\" " + wide).c_str()) == 0);
    // A mono tone.
    const auto mono = (dir / "mono.wav").string();
    REQUIRE(std::system(("ffmpeg -hide_banner -loglevel error -y -f lavfi -i sine=frequency=1000:duration=3:sample_rate=48000 -af volume=-12dB " + mono).c_str()) == 0);
    std::string err, wide_id, mono_id;
    double wide_lufs = 0;
    {
        Library library(cfg);
        wide_id = library.ingest_file(wide, "wide", {{"loudness", true}}, fmt).id;
        mono_id = library.ingest_file(mono, "mono", {{"loudness", true}}, fmt).id;
        library.start();
        auto wait = [&](const std::string& id) {
            for (int i = 0; i < 200 && library.get(id).level.value("status", "") != "ready"; ++i) usleep(50000);
            return library.get(id);
        };
        auto w = wait(wide_id);
        REQUIRE(w.level.at("status") == "ready");
        // -30 dBFS peak tone on two channels: -30 LUFS as stereo (on all 16 it read about -20.6).
        wide_lufs = w.level.at("integrated_lufs").get<double>();
        CHECK(wide_lufs == doctest::Approx(-30.0).epsilon(0.02));
        CHECK(w.level.at("measured_on").at("channels") == nlohmann::json::array({1, 2}));
        CHECK(w.level.at("channels").size() == 16);
        CHECK(w.original.contains("audio_layout"));
        auto m = wait(mono_id);
        REQUIRE(m.level.at("status") == "ready");
        // Played on 1 and 2: measured as both sides, as the stereo one.
        CHECK(m.level.at("integrated_lufs").get<double>() == doctest::Approx(-30.0).epsilon(0.02));
        CHECK(m.level.at("measured_on").at("mapped").get<bool>());

        // Only channel 1, on both sides at -6 dB: measured again, 6 dB lower.
        REQUIRE(library.set_level(wide_id, {{"audio_map", nlohmann::json::parse(R"([{"out":1,"in":1,"gain_db":-6},{"out":2,"in":1,"gain_db":-6}])")}}, err));
        CHECK(library.get(wide_id).has_audio_map);
        auto again = wait(wide_id);
        REQUIRE(again.level.at("status") == "ready");
        CHECK(again.level.at("integrated_lufs").get<double>() == doctest::Approx(wide_lufs - 6).epsilon(0.02));
        CHECK(again.level.at("integrated_lufs").get<double>() + again.gain_db == doctest::Approx(-23).epsilon(0.01));
        CHECK_FALSE(library.set_level(wide_id, {{"audio_map", "LR"}}, err));
        library.stop();
    }
    {
        Library library(cfg);  // kept
        const auto it = library.get(wide_id);
        CHECK(it.has_audio_map);
        CHECK(it.audio_map.size() == 2);
        CHECK(library.to_json(it).at("audio_map").size() == 2);
        std::string e;
        REQUIRE(library.set_level(wide_id, {{"audio_map", nullptr}}, e));  // back to as it is
        CHECK_FALSE(library.get(wide_id).has_audio_map);
        CHECK(library.to_json(library.get(wide_id)).at("audio_map").is_null());
    }
    std::filesystem::remove_all(dir);
}
