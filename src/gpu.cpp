#include "gpu.hpp"

#include "hwdecode.hpp"
#include "util.hpp"

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
}

#include <dlfcn.h>

#include <atomic>
#include <map>
#include <mutex>
#include <vector>

#if defined(PLAYER_GPU_KERNEL)
#include "gpuconv_fatbin.h"  // generated: mtp_gpuconv_fatbin[] (nvcc -fatbin of gpuconv.cu)
#endif

namespace mtp::gpu {
namespace {

// The driver API, the few calls the playout makes (cuda.h is not needed: the types are plain).
using CUresult = int;
using CUdeviceptr = unsigned long long;
struct Memcpy2D {  // CUDA_MEMCPY2D (v2)
    std::size_t srcXInBytes, srcY;
    int srcMemoryType;
    const void* srcHost;
    CUdeviceptr srcDevice;
    void* srcArray;
    std::size_t srcPitch;
    std::size_t dstXInBytes, dstY;
    int dstMemoryType;
    void* dstHost;
    CUdeviceptr dstDevice;
    void* dstArray;
    std::size_t dstPitch;
    std::size_t WidthInBytes, Height;
};
constexpr int kMemDevice = 2;

struct Api {
    CUresult (*cuInit)(unsigned) = nullptr;
    CUresult (*cuDeviceGet)(int*, int) = nullptr;
    CUresult (*cuDevicePrimaryCtxRetain)(void**, int) = nullptr;
    CUresult (*cuDevicePrimaryCtxRelease)(int) = nullptr;
    CUresult (*cuCtxSetCurrent)(void*) = nullptr;
    CUresult (*cuModuleLoadData)(void**, const void*) = nullptr;
    CUresult (*cuModuleGetFunction)(void**, void*, const char*) = nullptr;
    CUresult (*cuLaunchKernel)(void*, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, void*, void**, void**) = nullptr;
    CUresult (*cuStreamCreate)(void**, unsigned) = nullptr;
    CUresult (*cuStreamDestroy)(void*) = nullptr;
    CUresult (*cuStreamSynchronize)(void*) = nullptr;
    CUresult (*cuMemAlloc)(CUdeviceptr*, std::size_t) = nullptr;
    CUresult (*cuMemFree)(CUdeviceptr) = nullptr;
    CUresult (*cuMemcpy2DAsync)(const Memcpy2D*, void*) = nullptr;
    CUresult (*cuMemcpyHtoDAsync)(CUdeviceptr, const void*, std::size_t, void*) = nullptr;
    CUresult (*cuMemcpyDtoHAsync)(void*, CUdeviceptr, std::size_t, void*) = nullptr;
    CUresult (*cuMemHostRegister)(void*, std::size_t, unsigned) = nullptr;
    CUresult (*cuMemHostUnregister)(void*) = nullptr;
    CUresult (*cuGetErrorName)(CUresult, const char**) = nullptr;
};

struct State {
    std::mutex mu;
    bool tried = false;
    bool ok = false;
    std::string why;
    Api api;
    void* ctx = nullptr;
    void* module = nullptr;
    void* kernel = nullptr;
};

State& state() {
    static State s;
    return s;
}
const Api& cu() { return state().api; }

std::string cu_error(const char* what, CUresult r) {
    const char* name = nullptr;
    if (cu().cuGetErrorName) cu().cuGetErrorName(r, &name);
    return std::string(what) + ": " + (name ? name : ("CUDA error " + std::to_string(r)));
}

// The context on the calling thread (once per thread).
bool make_current(std::string& error) {
    thread_local void* current = nullptr;
    auto& s = state();
    if (!s.ok) {
        error = s.why.empty() ? "GPU not initialised" : s.why;
        return false;
    }
    if (current == s.ctx) return true;
    const CUresult r = cu().cuCtxSetCurrent(s.ctx);
    if (r != 0) {
        error = cu_error("cuCtxSetCurrent", r);
        return false;
    }
    current = s.ctx;
    return true;
}

// The pool: free buffers by size, kept up to kPoolMax bytes in all.
constexpr std::size_t kPoolMax = std::size_t{1} << 30;
std::mutex pool_mu;
std::map<std::size_t, std::vector<CUdeviceptr>> pool;
std::size_t pooled = 0;
std::atomic<std::uint64_t> in_use{0};

}  // namespace

bool kernel_built() {
#if defined(PLAYER_GPU_KERNEL)
    return true;
#else
    return false;
#endif
}

bool init(std::string& why) {
    auto& s = state();
    std::lock_guard lock(s.mu);
    if (s.tried) {
        why = s.why;
        return s.ok;
    }
    s.tried = true;
    auto fail = [&](const std::string& w) {
        s.why = w;
        why = w;
        return false;
    };
    if (!kernel_built()) return fail("this build has no CUDA kernel (built without nvcc)");
    // FFmpeg's CUDA device first: it sets the primary context up (hwdecode.cpp asks for it), and
    // NVDEC's frames and this context are then one.
    std::string derr;
    AVBufferRef* dev = cuda_device_ref(derr);
    if (!dev) return fail(derr.empty() ? "no CUDA device" : derr);
    auto* hw = reinterpret_cast<AVHWDeviceContext*>(dev->data);
    void* ffctx = hw && hw->hwctx ? *static_cast<void**>(hw->hwctx) : nullptr;  // AVCUDADeviceContext::cuda_ctx
    av_buffer_unref(&dev);
    void* lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return fail("libcuda.so.1 not found");
    Api& a = s.api;
    bool all = true;
    auto sym = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
        if (!fn) all = false;
    };
    sym(a.cuInit, "cuInit");
    sym(a.cuDeviceGet, "cuDeviceGet");
    sym(a.cuDevicePrimaryCtxRetain, "cuDevicePrimaryCtxRetain");
    sym(a.cuDevicePrimaryCtxRelease, "cuDevicePrimaryCtxRelease_v2");
    sym(a.cuCtxSetCurrent, "cuCtxSetCurrent");
    sym(a.cuModuleLoadData, "cuModuleLoadData");
    sym(a.cuModuleGetFunction, "cuModuleGetFunction");
    sym(a.cuLaunchKernel, "cuLaunchKernel");
    sym(a.cuStreamCreate, "cuStreamCreate");
    sym(a.cuStreamDestroy, "cuStreamDestroy_v2");
    sym(a.cuStreamSynchronize, "cuStreamSynchronize");
    sym(a.cuMemAlloc, "cuMemAlloc_v2");
    sym(a.cuMemFree, "cuMemFree_v2");
    sym(a.cuMemcpy2DAsync, "cuMemcpy2DAsync_v2");
    sym(a.cuMemcpyHtoDAsync, "cuMemcpyHtoDAsync_v2");
    sym(a.cuMemcpyDtoHAsync, "cuMemcpyDtoHAsync_v2");
    sym(a.cuMemHostRegister, "cuMemHostRegister_v2");
    sym(a.cuMemHostUnregister, "cuMemHostUnregister");
    sym(a.cuGetErrorName, "cuGetErrorName");
    if (!all) return fail("libcuda.so.1 lacks a driver API call the playout uses");
    CUresult r = a.cuInit(0);
    if (r != 0) return fail(cu_error("cuInit", r));
    int device = 0;
    if ((r = a.cuDeviceGet(&device, 0)) != 0) return fail(cu_error("cuDeviceGet", r));
    void* primary = nullptr;
    if ((r = a.cuDevicePrimaryCtxRetain(&primary, device)) != 0) return fail(cu_error("cuDevicePrimaryCtxRetain", r));
    if (ffctx && ffctx != primary) {
        // FFmpeg made a context of its own (an FFmpeg without primary_ctx): NVDEC's frames are
        // still device memory of the same GPU, but libmxl-gpu maps the slots in the primary
        // context, which is the one used here.
        log_warn("gpu: FFmpeg's CUDA context is not the device's primary context");
    }
    s.ctx = primary;
    if ((r = a.cuCtxSetCurrent(primary)) != 0) return fail(cu_error("cuCtxSetCurrent", r));
#if defined(PLAYER_GPU_KERNEL)
    if ((r = a.cuModuleLoadData(&s.module, mtp_gpuconv_fatbin)) != 0) return fail(cu_error("loading the conversion kernel", r));
    if ((r = a.cuModuleGetFunction(&s.kernel, s.module, "mtp_v210_convert")) != 0) return fail(cu_error("cuModuleGetFunction", r));
#endif
    s.ok = true;
    s.why.clear();
    log_info("gpu: CUDA ready on device 0 (the conversion kernel loaded)");
    return true;
}

Stream::Stream(bool after_default) {
    std::string err;
    if (!make_current(err)) return;
    void* s = nullptr;
    // CU_STREAM_DEFAULT (0) synchronises with the legacy default stream, CU_STREAM_NON_BLOCKING (1) not.
    if (cu().cuStreamCreate(&s, after_default ? 0u : 1u) == 0) stream_ = s;
}

Stream::~Stream() {
    std::string err;
    if (stream_ && make_current(err)) cu().cuStreamDestroy(stream_);
}

bool Stream::sync(std::string& error) {
    if (!stream_) {
        error = "no CUDA stream";
        return false;
    }
    if (!make_current(error)) return false;
    const CUresult r = cu().cuStreamSynchronize(stream_);
    if (r != 0) {
        error = cu_error("cuStreamSynchronize", r);
        return false;
    }
    return true;
}

DeviceBuffer::~DeviceBuffer() {
    if (!ptr_) return;
    in_use -= size_;
    std::lock_guard lock(pool_mu);
    if (pooled + size_ <= kPoolMax) {
        pool[size_].push_back(ptr_);
        pooled += size_;
    } else {
        std::string err;
        if (make_current(err)) cu().cuMemFree(ptr_);
    }
}

DeviceBuffer& DeviceBuffer::operator=(DeviceBuffer&& o) noexcept {
    if (this != &o) {
        DeviceBuffer gone(std::move(*this));
        ptr_ = o.ptr_;
        size_ = o.size_;
        o.ptr_ = 0;
        o.size_ = 0;
    }
    return *this;
}

DeviceBuffer DeviceBuffer::allocate(std::size_t size, std::string& error) {
    DeviceBuffer b;
    if (size == 0) return b;
    {
        std::lock_guard lock(pool_mu);
        auto it = pool.find(size);
        if (it != pool.end() && !it->second.empty()) {
            b.ptr_ = it->second.back();
            it->second.pop_back();
            pooled -= size;
            b.size_ = size;
            in_use += size;
            return b;
        }
    }
    if (!make_current(error)) return b;
    CUdeviceptr p = 0;
    CUresult r = cu().cuMemAlloc(&p, size);
    if (r != 0) {
        // Out of memory with buffers of other sizes in the pool: give them back and try again.
        std::vector<CUdeviceptr> spare;
        {
            std::lock_guard lock(pool_mu);
            for (auto& [sz, v] : pool) spare.insert(spare.end(), v.begin(), v.end());
            pool.clear();
            pooled = 0;
        }
        for (auto q : spare) cu().cuMemFree(q);
        r = cu().cuMemAlloc(&p, size);
    }
    if (r != 0) {
        error = cu_error("cuMemAlloc", r);
        return b;
    }
    b.ptr_ = p;
    b.size_ = size;
    in_use += size;
    return b;
}

std::uint64_t device_bytes() { return in_use.load(); }

std::shared_ptr<const DevicePlan> DevicePlan::make(const ConvertPlan& plan, std::string& error) {
    auto dp = std::make_shared<DevicePlan>();
    dp->plan = plan;
    const auto tables = pack_filter_tables(plan);
    dp->tables = DeviceBuffer::allocate(tables.size(), error);
    if (!dp->tables) return nullptr;
    // A plan is made once per clip: a synchronous copy (the default stream) is fine.
    if (!make_current(error)) return nullptr;
    void* s = nullptr;
    if (cu().cuStreamCreate(&s, 1) != 0) {
        error = "cuStreamCreate failed";
        return nullptr;
    }
    CUresult r = cu().cuMemcpyHtoDAsync(dp->tables.ptr(), tables.data(), tables.size(), s);
    if (r == 0) r = cu().cuStreamSynchronize(s);
    cu().cuStreamDestroy(s);
    if (r != 0) {
        error = cu_error("uploading the filter tables", r);
        return nullptr;
    }
    return dp;
}

std::shared_ptr<Frame> copy_frame(const std::shared_ptr<const DevicePlan>& plan, DevPtr y, int y_pitch, DevPtr uv, int uv_pitch, Stream& stream,
                                  std::string& error) {
    if (!make_current(error)) return nullptr;
    const auto& p = plan->plan;
    const std::size_t row = static_cast<std::size_t>(p.src_w) * static_cast<std::size_t>(p.bytes);
    const std::size_t pitch = (row + 255) & ~std::size_t{255};
    const std::size_t crow = static_cast<std::size_t>((p.src_w + 1) / 2) * 2 * static_cast<std::size_t>(p.bytes);
    const std::size_t ch = static_cast<std::size_t>((p.src_h + 1) / 2);
    auto f = std::make_shared<Frame>();
    f->plan = plan;
    f->y_pitch = static_cast<int>(pitch);
    f->uv_pitch = static_cast<int>(pitch);
    f->uv_offset = pitch * static_cast<std::size_t>(p.src_h);
    f->buf = DeviceBuffer::allocate(f->uv_offset + pitch * ch, error);
    if (!f->buf) return nullptr;
    Memcpy2D c{};
    c.srcMemoryType = kMemDevice;
    c.srcDevice = y;
    c.srcPitch = static_cast<std::size_t>(y_pitch);
    c.dstMemoryType = kMemDevice;
    c.dstDevice = f->buf.ptr();
    c.dstPitch = pitch;
    c.WidthInBytes = row;
    c.Height = static_cast<std::size_t>(p.src_h);
    CUresult r = cu().cuMemcpy2DAsync(&c, stream.handle());
    if (r == 0) {
        c.srcDevice = uv;
        c.srcPitch = static_cast<std::size_t>(uv_pitch);
        c.dstDevice = f->buf.ptr() + f->uv_offset;
        c.WidthInBytes = crow;
        c.Height = ch;
        r = cu().cuMemcpy2DAsync(&c, stream.handle());
    }
    if (r != 0) {
        error = cu_error("copying the decoded frame", r);
        return nullptr;
    }
    if (!stream.sync(error)) return nullptr;
    return f;
}

bool convert(const Frame& frame, DevPtr out, std::size_t stride, Stream& stream, std::string& error) {
    if (!make_current(error)) return false;
    const auto& plan = frame.plan->plan;
    GcParams p = gc_params(plan, stride);
    gc_bind(plan, reinterpret_cast<const std::uint8_t*>(frame.plan->tables.ptr()), p);
    p.y = reinterpret_cast<const unsigned char*>(frame.buf.ptr());
    p.uv = reinterpret_cast<const unsigned char*>(frame.buf.ptr() + frame.uv_offset);
    p.y_pitch = frame.y_pitch;
    p.uv_pitch = frame.uv_pitch;
    p.out = reinterpret_cast<unsigned char*>(out);
    const unsigned threads = 128;
    const unsigned groups = static_cast<unsigned>(stride / 16);
    void* args[] = {&p};
    const CUresult r = cu().cuLaunchKernel(state().kernel, (groups + threads - 1) / threads, static_cast<unsigned>(plan.out_h), 1, threads, 1, 1, 0,
                                           stream.handle(), args, nullptr);
    if (r != 0) {
        error = cu_error("launching the conversion", r);
        return false;
    }
    return true;
}

bool upload(DevPtr dst, const void* src, std::size_t bytes, Stream& stream, std::string& error) {
    if (!make_current(error)) return false;
    const CUresult r = cu().cuMemcpyHtoDAsync(dst, src, bytes, stream.handle());
    if (r != 0) {
        error = cu_error("upload", r);
        return false;
    }
    return true;
}

bool download(void* dst, DevPtr src, std::size_t bytes, Stream& stream, std::string& error) {
    if (!make_current(error)) return false;
    const CUresult r = cu().cuMemcpyDtoHAsync(dst, src, bytes, stream.handle());
    if (r != 0) {
        error = cu_error("download", r);
        return false;
    }
    return true;
}

bool host_register(void* p, std::size_t bytes) {
    std::string err;
    if (!make_current(err)) return false;
    return cu().cuMemHostRegister(p, bytes, 0) == 0;
}

void host_unregister(void* p) {
    std::string err;
    if (make_current(err)) cu().cuMemHostUnregister(p);
}

}  // namespace mtp::gpu
