#pragma once

// The playout's own CUDA work (PLAYER_GPU_FLOWS): libcuda is loaded at run time (no CUDA toolkit
// in the image), the context is device 0's primary context, which FFmpeg's CUDA device (NVDEC)
// also uses, and the conversion kernel (gpuconv.cu) is embedded at build time. Without a driver,
// a GPU or the kernel, init() says why and nothing here is used.

#include "gpuconv.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace mtp::gpu {

using DevPtr = std::uint64_t;

// Whether this build has the conversion kernel (built with nvcc, PLAYER_GPU_KERNEL).
bool kernel_built();

// Loads libcuda, takes FFmpeg's CUDA device (its primary context on device 0) and loads the
// kernel; once per process. False with `why` when the GPU path cannot run.
bool init(std::string& why);

// A CUDA stream of one thread (the calling thread gets the context current first).
// `after_default`: the stream waits for the legacy default stream, where FFmpeg's NVDEC copies
// its frames into their surfaces (a stream that reads NVDEC's frames needs it); else it runs
// independently of it.
class Stream {
public:
    explicit Stream(bool after_default = false);
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    bool ok() const { return stream_ != nullptr; }
    void* handle() const { return stream_; }
    // Waits until everything enqueued finished; false with `error` when the GPU failed.
    bool sync(std::string& error);

private:
    void* stream_ = nullptr;
};

// Device memory from a per-size pool: frames of a clip and slots of a format come and go at
// the frame rate, and cuMemFree synchronises the device.
class DeviceBuffer {
public:
    DeviceBuffer() = default;
    ~DeviceBuffer();
    DeviceBuffer(DeviceBuffer&& o) noexcept : ptr_(o.ptr_), size_(o.size_) { o.ptr_ = 0, o.size_ = 0; }
    DeviceBuffer& operator=(DeviceBuffer&& o) noexcept;
    DeviceBuffer(const DeviceBuffer&) = delete;
    DeviceBuffer& operator=(const DeviceBuffer&) = delete;
    static DeviceBuffer allocate(std::size_t size, std::string& error);
    DevPtr ptr() const { return ptr_; }
    std::size_t size() const { return size_; }
    explicit operator bool() const { return ptr_ != 0; }

private:
    DevPtr ptr_ = 0;
    std::size_t size_ = 0;
};

// A conversion plan with its filter tables on the GPU (one per clip and format).
struct DevicePlan {
    ConvertPlan plan;
    DeviceBuffer tables;
    static std::shared_ptr<const DevicePlan> make(const ConvertPlan& plan, std::string& error);
};

// A decoded frame kept on the GPU (copied out of NVDEC's surface): its planes and its plan.
struct Frame {
    std::shared_ptr<const DevicePlan> plan;
    DeviceBuffer buf;
    int y_pitch = 0;
    int uv_pitch = 0;
    std::size_t uv_offset = 0;
};

// Copies a frame's planes (device addresses, as FFmpeg's CUDA frames hold them) into a pooled
// buffer and waits for the copy. Null with `error` on a GPU failure.
std::shared_ptr<Frame> copy_frame(const std::shared_ptr<const DevicePlan>& plan, DevPtr y, int y_pitch, DevPtr uv, int uv_pitch, Stream& stream,
                                  std::string& error);

// Enqueues the conversion of `frame` to v210 lines of `stride` bytes at `out`.
bool convert(const Frame& frame, DevPtr out, std::size_t stride, Stream& stream, std::string& error);

// Copies, enqueued on `stream` (host memory registered or not).
bool upload(DevPtr dst, const void* src, std::size_t bytes, Stream& stream, std::string& error);
bool download(void* dst, DevPtr src, std::size_t bytes, Stream& stream, std::string& error);

// Pins host memory (an MXL grain's payload) for faster copies; false when the driver refuses.
bool host_register(void* p, std::size_t bytes);
void host_unregister(void* p);

// Bytes in device buffers now (frames, plans, scratch), for the status.
std::uint64_t device_bytes();

}  // namespace mtp::gpu
