#pragma once

// GPU video decoding (NVIDIA NVDEC through FFmpeg's CUDA hwaccel) for clips that play as
// uploaded (DirectReader). PLAYER_HW_DECODE: auto (the GPU when one is usable and the stream is
// one NVDEC decodes, else the CPU), cuda (the same, with a warning when it falls back), off (the
// CPU only). The decoded surface is copied to system memory (NV12, P010, ...) and goes through the
// same filters as a CPU-decoded frame; any GPU failure, also mid-clip, decodes the clip on the CPU.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

struct AVBufferRef;

namespace mtp {

enum class HwDecode { Auto, Cuda, Off };

// "auto", "cuda", "off" (also "nvdec" for cuda, "cpu"/"none"/"false" for off); nullopt otherwise.
std::optional<HwDecode> parse_hw_decode(std::string_view s);
const char* hw_decode_name(HwDecode m);

// What NVDEC is asked to decode: the stream's codec (FFmpeg name: "h264", "hevc", ...), its size,
// and its software pixel format (FFmpeg name, "" when not known), which carries the profile's
// chroma format and bit depth (H.264 High 10 is yuv420p10le, HEVC Main 4:2:2 10 yuv422p10le).
struct HwStreamInfo {
    std::string codec;
    int width = 0;
    int height = 0;
    std::string pix_fmt;
};

// Why NVDEC cannot decode the stream ("" when it can): codecs, chroma formats and bit depths of
// NVDEC on Turing/Ampere (H.264 4:2:0 8-bit up to 4096x4096; HEVC 4:2:0/4:4:4 and VP9 4:2:0 up
// to 12-bit, AV1 4:2:0 up to 10-bit, up to 8192x8192; MPEG-1/2/4, VC-1, VP8 8-bit 4:2:0; no 4:2:2,
// no ProRes or DNxHD). The driver's own
// check (FFmpeg's hwaccel init) still runs; this one avoids a GPU open that would fail anyway.
std::string nvdec_unsupported_reason(const HwStreamInfo& s);

enum class HwLog { None, Info, Warn };

struct HwPlan {
    bool gpu = false;
    HwLog log = HwLog::None;
    std::string message;  // what is logged ("" with HwLog::None)
};

// The decision for one clip. `build_has_cuda`: libavcodec's decoder for the codec has a CUDA
// hwaccel; `unsupported`: nvdec_unsupported_reason(); `device_ok`: a CUDA device context was
// made (not asked when an earlier condition already decides). auto falls back with an info line,
// cuda with a warning, off says nothing.
HwPlan plan_hw_decode(HwDecode mode, bool build_has_cuda, const std::string& unsupported, bool device_ok, const std::string& device_error = {});

// Whether an error of the GPU decoder (avcodec_send_packet / avcodec_receive_frame) means the
// GPU path is broken and the clip is decoded on the CPU from here on. AVERROR_INVALIDDATA (a
// damaged packet) is skipped as on the CPU; EAGAIN and EOF are not errors.
bool hw_error_needs_fallback(int averror);

// The process's CUDA device context (made once, on first use, shared by every clip): a new
// reference, or null with `error` when no NVIDIA device is usable.
AVBufferRef* cuda_device_ref(std::string& error);

// GPU decodes that fell back to the CPU (at open or mid-clip), and clips opened on the GPU, since
// the process started.
std::uint64_t hw_decode_fallbacks();
std::uint64_t hw_decode_gpu_opens();
void count_hw_fallback();
void count_hw_gpu_open();

// Lab and test hook: the GPU decoder of every clip opened after this fails after `frames` GPU
// frames (as a decode error would), -1 never. player_decode_bench --fail-after.
void set_hw_decode_fault_after(int frames);
int hw_decode_fault_after();

}  // namespace mtp
