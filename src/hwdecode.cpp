#include "hwdecode.hpp"

extern "C" {
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
}

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>

#include <dlfcn.h>

namespace mtp {

namespace {

std::atomic<std::uint64_t> g_fallbacks{0};
std::atomic<std::uint64_t> g_gpu_opens{0};
std::atomic<int> g_fault_after{-1};

std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    out.erase(0, out.find_first_not_of(" \t"));
    out.erase(out.find_last_not_of(" \t") + 1);
    return out;
}

bool one_of(const std::string& v, std::initializer_list<const char*> list) {
    return std::any_of(list.begin(), list.end(), [&](const char* x) { return v == x; });
}

}  // namespace

std::optional<HwDecode> parse_hw_decode(std::string_view s) {
    const auto v = lower(s);
    if (v == "auto" || v.empty()) return HwDecode::Auto;
    if (v == "cuda" || v == "nvdec") return HwDecode::Cuda;
    if (v == "off" || v == "cpu" || v == "none" || v == "false") return HwDecode::Off;
    return std::nullopt;
}

const char* hw_decode_name(HwDecode m) {
    switch (m) {
        case HwDecode::Cuda: return "cuda";
        case HwDecode::Off: return "off";
        default: return "auto";
    }
}

std::string nvdec_unsupported_reason(const HwStreamInfo& s) {
    // Chroma format and bit depth from the pixel format ("" not known: the driver decides).
    const std::string& p = s.pix_fmt;
    const bool known = !p.empty();
    const bool c420_8 = one_of(p, {"yuv420p", "yuvj420p", "nv12"});
    const bool c420_10 = one_of(p, {"yuv420p10le", "yuv420p10be", "p010le"});
    const bool c420_12 = one_of(p, {"yuv420p12le", "yuv420p12be"});
    const bool c444_8 = one_of(p, {"yuv444p", "yuvj444p"});
    const bool c444_10 = one_of(p, {"yuv444p10le", "yuv444p10be"});
    const bool c444_12 = one_of(p, {"yuv444p12le", "yuv444p12be"});
    int min_w = 48, min_h = 16, max_w = 4096, max_h = 4096;
    bool fmt_ok = false;
    const auto& c = s.codec;
    if (c == "h264") {
        fmt_ok = c420_8;
    } else if (c == "hevc") {
        fmt_ok = c420_8 || c420_10 || c420_12 || c444_8 || c444_10 || c444_12;
        min_w = min_h = 144;
        max_w = max_h = 8192;
    } else if (c == "vp9") {
        fmt_ok = c420_8 || c420_10 || c420_12;
        min_w = min_h = 128;
        max_w = max_h = 8192;
    } else if (c == "av1") {
        fmt_ok = c420_8 || c420_10;
        min_w = min_h = 128;
        max_w = max_h = 8192;
    } else if (one_of(c, {"mpeg1video", "mpeg2video", "mpeg4", "vc1", "wmv3"})) {
        fmt_ok = c420_8;
        max_w = max_h = 4080;
    } else if (c == "vp8") {
        fmt_ok = c420_8;
    } else {
        return "NVDEC does not decode " + (c.empty() ? std::string("this codec") : c);
    }
    if (known && !fmt_ok) return "NVDEC does not decode " + c + " " + p;
    if (s.width > 0 && s.height > 0 && (s.width < min_w || s.height < min_h || s.width > max_w || s.height > max_h)) {
        return "NVDEC does not decode " + c + " at " + std::to_string(s.width) + "x" + std::to_string(s.height);
    }
    return {};
}

HwPlan plan_hw_decode(HwDecode mode, bool build_has_cuda, const std::string& unsupported, bool device_ok, const std::string& device_error) {
    HwPlan plan;
    if (mode == HwDecode::Off) return plan;
    std::string why;
    if (!build_has_cuda) why = "this FFmpeg has no CUDA decoder for the codec";
    else if (!unsupported.empty()) why = unsupported;
    else if (!device_ok) why = "no usable NVIDIA device" + (device_error.empty() ? std::string() : " (" + device_error + ")");
    if (why.empty()) {
        plan.gpu = true;
        plan.log = HwLog::Info;
        plan.message = "decoding on the GPU (NVDEC)";
        return plan;
    }
    plan.log = mode == HwDecode::Cuda ? HwLog::Warn : HwLog::Info;
    plan.message = "decoding on the CPU: " + why;
    return plan;
}

bool hw_error_needs_fallback(int averror) {
    if (averror >= 0 || averror == AVERROR(EAGAIN) || averror == AVERROR_EOF) return false;
    if (averror == AVERROR_INVALIDDATA) return false;
    return true;
}

AVBufferRef* cuda_device_ref(std::string& error) {
    static std::mutex mu;
    static bool tried = false;
    static AVBufferRef* device = nullptr;
    static std::string device_error;
    std::lock_guard lock(mu);
    if (!tried) {
        tried = true;
        // Without the driver's library (no --gpus, no NVIDIA driver) FFmpeg would log its own
        // errors on every start; the one line the caller logs says it.
        if (void* lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL)) {
            dlclose(lib);
        } else {
            device_error = "libcuda.so.1 not found (no NVIDIA driver, or the container runs without --gpus)";
            error = device_error;
            return nullptr;
        }
        // The device's primary context: the GPU copies of flows (gpu.cpp, libmxl-gpu) use it too,
        // so NVDEC's frames, the conversion kernel and the copies' memory share one context.
        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "primary_ctx", "1", 0);
        const int r = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_CUDA, nullptr, opts, 0);
        av_dict_free(&opts);
        if (r < 0) {
            char buf[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(r, buf, sizeof(buf));
            device_error = std::string("CUDA device: ") + buf;
            device = nullptr;
        }
    }
    if (!device) {
        error = device_error;
        return nullptr;
    }
    return av_buffer_ref(device);
}

std::uint64_t hw_decode_fallbacks() { return g_fallbacks.load(); }
std::uint64_t hw_decode_gpu_opens() { return g_gpu_opens.load(); }
void count_hw_fallback() { ++g_fallbacks; }
void count_hw_gpu_open() { ++g_gpu_opens; }
void set_hw_decode_fault_after(int frames) { g_fault_after = frames; }
int hw_decode_fault_after() { return g_fault_after.load(); }

}  // namespace mtp
