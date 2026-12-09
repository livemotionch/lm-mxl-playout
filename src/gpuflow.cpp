#include "gpuflow.hpp"

#include "util.hpp"

#include <mxl-gpu/gpu.h>
#include <mxl/flow.h>
#include <mxl/flowinfo.h>
#include <mxl/mxl.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <ctime>
#include <filesystem>

namespace mtp {

std::optional<GpuFlows> parse_gpu_flows(std::string_view s) {
    std::string v(s);
    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "auto" || v == "on" || v == "true" || v == "1") return GpuFlows::Auto;
    if (v == "off" || v == "false" || v == "none" || v == "0") return GpuFlows::Off;
    return std::nullopt;
}

const char* gpu_flows_name(GpuFlows m) { return m == GpuFlows::Auto ? "auto" : "off"; }

std::optional<GpuFlowsHost> parse_gpu_flows_host(std::string_view s) {
    std::string v(s);
    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (v == "on-demand" || v == "on_demand" || v == "ondemand") return GpuFlowsHost::OnDemand;
    if (v == "always") return GpuFlowsHost::Always;
    return std::nullopt;
}

const char* gpu_flows_host_name(GpuFlowsHost m) { return m == GpuFlowsHost::Always ? "always" : "on-demand"; }

namespace {

// libmxl-gpu's calls the playout makes, loaded at run time (the image carries the library; a
// build or a host without it plays as before).
struct MxlGpu {
    bool ok = false;
    std::string why;
    char const* (*StatusName)(mxlGpuStatus) = nullptr;
    mxlGpuStatus (*CreateWriter)(char const*, char const*, mxlGpuWriterConfig const*, uint64_t, mxlGpuWriter*) = nullptr;
    mxlGpuStatus (*WriterBeginGrain)(mxlGpuWriter, uint64_t, uint64_t*) = nullptr;
    mxlGpuStatus (*WriterCommitGrain)(mxlGpuWriter, uint64_t) = nullptr;
    mxlGpuStatus (*WriterHasReaders)(mxlGpuWriter, bool*) = nullptr;
    uint64_t (*WriterGeneration)(mxlGpuWriter) = nullptr;
    mxlGpuStatus (*WantedSlots)(char const*, char const*, uint8_t const[16], uint32_t*) = nullptr;
    void (*ReleaseWriter)(mxlGpuWriter) = nullptr;
    mxlGpuStatus (*CudaUuid)(int, uint8_t[16]) = nullptr;
    mxlGpuStatus (*CudaAllocate)(int, uint64_t, uint32_t, mxlGpuWriterConfig*, uint64_t*, mxlGpuCudaMemory*) = nullptr;
    void (*CudaFree)(mxlGpuCudaMemory) = nullptr;

    MxlGpu() {
        void* lib = nullptr;
        for (const char* n : {"libmxl-gpu.so.0", "libmxl-gpu.so"})
            if ((lib = dlopen(n, RTLD_NOW | RTLD_LOCAL))) break;
        if (!lib) {
            why = "libmxl-gpu.so.0 not found";
            return;
        }
        bool all = true;
        auto sym = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            if (!fn) all = false;
        };
        sym(StatusName, "mxlGpuStatusName");
        sym(CreateWriter, "mxlGpuCreateWriter");
        sym(WriterBeginGrain, "mxlGpuWriterBeginGrain");
        sym(WriterCommitGrain, "mxlGpuWriterCommitGrain");
        sym(WriterHasReaders, "mxlGpuWriterHasReaders");
        sym(WriterGeneration, "mxlGpuWriterGeneration");
        sym(WantedSlots, "mxlGpuWantedSlots");  // 0.2: ring depth on request
        sym(ReleaseWriter, "mxlGpuReleaseWriter");
        sym(CudaUuid, "mxlGpuCudaUuid");
        sym(CudaAllocate, "mxlGpuCudaAllocate");
        sym(CudaFree, "mxlGpuCudaFree");
        if (!all) {
            why = "libmxl-gpu is older than 0.2.0";
            return;
        }
        ok = true;
    }
};

const MxlGpu& mg() {
    static MxlGpu m;
    return m;
}

std::string status_name(mxlGpuStatus s) { return mg().StatusName ? mg().StatusName(s) : std::to_string(static_cast<int>(s)); }

std::uint64_t tai_now() {
    timespec ts{};
    clock_gettime(CLOCK_TAI, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<std::uint64_t>(ts.tv_nsec);
}

// How long after a core reader's last read the host grains are still written: a reader that
// reads every grain, or one every few hundred ms (a preview), keeps them; one that starts gets
// a valid grain after at most one invalid one.
constexpr std::uint64_t kHostWindowNs = 1'000'000'000ull;

}  // namespace

bool mxl_gpu_available(std::string& why) {
    why = mg().why;
    return mg().ok;
}

HostDemand::HostDemand(void* mxl_instance, const std::string& domain, const std::string& flow_id) : instance_(mxl_instance) {
    mxlFlowReader r = nullptr;
    if (mxlCreateFlowReader(static_cast<mxlInstance>(instance_), flow_id.c_str(), "", &r) == MXL_STATUS_OK) reader_ = r;
    // ${domain}/.mxl-gpu/${flow}/host (protocol §1, 0.2): probed with LOCK_EX | LOCK_NB.
    namespace fs = std::filesystem;
    const fs::path dir = fs::path(domain) / ".mxl-gpu" / flow_id;
    std::error_code ec;
    fs::create_directories(dir, ec);
    for (fs::path p = dir; !p.empty() && p != fs::path(domain); p = p.parent_path()) ::chmod(p.c_str(), 02775);
    const auto path = (dir / "host").string();
    host_fd_ = ::open(path.c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0664);
}

HostDemand::~HostDemand() {
    if (reader_) mxlReleaseFlowReader(static_cast<mxlInstance>(instance_), static_cast<mxlFlowReader>(reader_));
    if (host_fd_ >= 0) ::close(host_fd_);
}

bool HostDemand::wanted(std::uint64_t window_ns) {
    if (host_fd_ >= 0) {
        if (::flock(host_fd_, LOCK_EX | LOCK_NB) == 0) ::flock(host_fd_, LOCK_UN);
        else if (errno == EWOULDBLOCK) return true;
    }
    if (!reader_) return true;  // unknown: write them
    mxlFlowRuntimeInfo rt{};
    if (mxlFlowReaderGetRuntimeInfo(static_cast<mxlFlowReader>(reader_), &rt) != MXL_STATUS_OK) return true;
    const std::uint64_t t = tai_now();
    return rt.lastReadTime >= t || t - rt.lastReadTime < window_ns;
}

GpuFlowWriter::GpuFlowWriter(Options o) : opt_(std::move(o)) {
    stream_ = std::make_unique<gpu::Stream>();
    if (opt_.host == GpuFlowsHost::OnDemand && opt_.mxl_instance)
        demand_ = std::make_unique<HostDemand>(opt_.mxl_instance, opt_.domain, opt_.flow_id);
    reason_ = "starting";
    thread_ = std::thread([this] { main(); });
}

GpuFlowWriter::~GpuFlowWriter() {
    stop_ = true;
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (held_.owns_lock()) held_.unlock();
    std::lock_guard lock(mu_);
    close();
}

// mu_ held. Allocates `slots` slots and becomes the copy's native filler.
bool GpuFlowWriter::open(std::uint32_t slots, std::string& why) {
    const auto& m = mg();
    if (!m.ok) {
        why = m.why;
        return false;
    }
    if (!stream_ || !stream_->ok()) {
        why = "no CUDA stream";
        return false;
    }
    mxlGpuStatus s = m.CudaUuid(0, uuid_);
    if (s != MXL_GPU_OK) {
        why = "mxlGpuCudaUuid: " + status_name(s);
        return false;
    }
    mxlGpuWriterConfig cfg{};
    std::uint64_t base = 0;
    mxlGpuCudaMemory mem = nullptr;
    s = m.CudaAllocate(0, opt_.grain_size, slots, &cfg, &base, &mem);
    if (s != MXL_GPU_OK) {
        why = "mxlGpuCudaAllocate (" + std::to_string(slots) + " slots of " + std::to_string(opt_.grain_size) + " bytes): " + status_name(s);
        return false;
    }
    cfg.flags = MXL_GPU_WRITER_NATIVE;
    mxlGpuWriter w = nullptr;
    // The native lock, then up to 5 s for an agent that fills the copy to let go.
    s = m.CreateWriter(opt_.domain.c_str(), opt_.flow_id.c_str(), &cfg, 5'000'000'000ull, &w);
    ::close(cfg.fd);
    if (s != MXL_GPU_OK) {
        m.CudaFree(mem);
        why = "mxlGpuCreateWriter: " + status_name(s);
        return false;
    }
    writer_ = w;
    memory_ = mem;
    base_ = base;
    stride_ = cfg.slotStride;
    slots_ = cfg.slotCount;
    generation_ = m.WriterGeneration(w);
    return true;
}

// mu_ held.
void GpuFlowWriter::close() {
    const auto& m = mg();
    if (writer_) m.ReleaseWriter(static_cast<mxlGpuWriter>(writer_));
    if (memory_) m.CudaFree(static_cast<mxlGpuCudaMemory>(memory_));
    writer_ = nullptr;
    memory_ = nullptr;
    base_ = 0;
    slots_ = 0;
}

void GpuFlowWriter::main() {
    std::uint32_t want = std::max<std::uint32_t>(opt_.slots, 1);
    std::string last_why;
    while (!stop_) {
        const State st = state_.load();
        if (st == State::Starting) {
            std::string why;
            bool ok = false;
            {
                std::lock_guard lock(mu_);
                close();
                // What readers ask for already counts from the start.
                std::uint32_t asked = 0;
                if (mg().ok && mg().CudaUuid(0, uuid_) == MXL_GPU_OK) mg().WantedSlots(opt_.domain.c_str(), opt_.flow_id.c_str(), uuid_, &asked);
                want = std::clamp<std::uint32_t>(std::max(want, asked), 1, 64);
                ok = open(want, why);
                reason_ = ok ? "" : why;
                if (ok) state_ = State::Active;
            }
            if (ok) {
                log_info("gpu flow " + opt_.flow_id + ": filling its GPU copy (" + std::to_string(slots_) + " slots, generation " +
                         std::to_string(generation_) + ", host " + gpu_flows_host_name(opt_.host) + ")");
                last_why.clear();
            } else if (why != last_why) {
                log_warn("gpu flow " + opt_.flow_id + ": " + why + " (trying again)");
                last_why = why;
            }
        } else if (st == State::Active) {
            // A reader that needs a deeper ring (a recorder) asks for it: a new ring, a new
            // generation (readers import it again). Meanwhile the grains are host only.
            std::uint32_t asked = 0;
            if (mg().WantedSlots(opt_.domain.c_str(), opt_.flow_id.c_str(), uuid_, &asked) == MXL_GPU_OK && asked > slots_ && asked <= 64) {
                const std::uint32_t was = slots_;
                std::string why;
                bool ok;
                {
                    std::lock_guard lock(mu_);
                    close();
                    want = asked;
                    ok = open(want, why);
                    reason_ = ok ? "" : why;
                    if (!ok) state_ = State::Starting;
                }
                ++grows_;
                if (ok)
                    log_info("gpu flow " + opt_.flow_id + ": ring grown from " + std::to_string(was) + " to " + std::to_string(slots_) +
                             " slots (a reader asked for " + std::to_string(asked) + "), generation " + std::to_string(generation_));
                else
                    log_warn("gpu flow " + opt_.flow_id + ": growing the ring failed: " + why);
            }
        }
        std::unique_lock lk(cv_mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(st == State::Active ? 1000 : 2000), [&] { return stop_.load(); });
    }
}

bool GpuFlowWriter::begin(std::uint64_t index, gpu::DevPtr& slot) {
    if (held_.owns_lock()) held_.unlock();  // a grain begun and never committed
    if (state_.load() != State::Active) return false;
    std::unique_lock lock(mu_, std::try_to_lock);
    if (!lock.owns_lock() || !writer_ || state_.load() != State::Active) return false;
    std::uint64_t off = 0;
    const mxlGpuStatus s = mg().WriterBeginGrain(static_cast<mxlGpuWriter>(writer_), index, &off);
    if (s != MXL_GPU_OK) return false;
    slot = base_ + off;
    held_ = std::move(lock);
    return true;
}

void GpuFlowWriter::commit(std::uint64_t index, bool converted, bool host) {
    if (!held_.owns_lock()) return;
    mg().WriterCommitGrain(static_cast<mxlGpuWriter>(writer_), index);
    held_.unlock();
    (converted ? converted_ : uploaded_)++;
    (host ? host_written_ : host_skipped_)++;
}

void GpuFlowWriter::abort(const std::string& why) {
    if (!held_.owns_lock()) return;
    close();
    reason_ = why;
    state_ = State::Failed;
    held_.unlock();
    log_error("gpu flow " + opt_.flow_id + ": " + why + "; the GPU copy stops, grains are host only");
}

bool GpuFlowWriter::host_wanted() {
    bool want = true;
    if (opt_.host == GpuFlowsHost::OnDemand) want = !demand_ || demand_->wanted(kHostWindowNs);
    const bool was = host_last_.exchange(want);
    if (want != was) log_info("gpu flow " + opt_.flow_id + ": host grains " + (want ? "wanted (a reader reads them)" : "not read: committed without payload"));
    return want;
}

nlohmann::json GpuFlowWriter::status() const {
    const State st = state_.load();
    nlohmann::json j{{"state", st == State::Active ? "active" : st == State::Starting ? "starting" : "failed"},
                     {"host", gpu_flows_host_name(opt_.host)},
                     {"host_wanted", host_last_.load()},
                     {"grains_converted", converted_.load()},
                     {"grains_uploaded", uploaded_.load()},
                     {"host_written", host_written_.load()},
                     {"host_skipped", host_skipped_.load()},
                     {"grows", grows_.load()}};
    std::unique_lock lock(mu_, std::try_to_lock);
    if (lock.owns_lock()) {
        j["slots"] = slots_;
        j["generation"] = generation_;
        if (!reason_.empty()) j["reason"] = reason_;
        if (writer_) {
            bool readers = false;
            if (mg().WriterHasReaders(static_cast<mxlGpuWriter>(writer_), &readers) == MXL_GPU_OK) j["gpu_readers"] = readers;
        }
    }
    return j;
}

}  // namespace mtp
