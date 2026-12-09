#pragma once

// GPU copies of the playout's video flows (PLAYER_GPU_FLOWS, mxl-gpu): each output is the native
// writer of its video flow's GPU copy (libmxl-gpu, loaded at run time). A grain whose picture is
// a clip decoded by NVDEC is converted on the GPU straight into its slot; any other grain (made on
// the CPU: stills, black, patterns, transitions, burn-ins, CPU-decoded clips) is uploaded into
// it, so every committed grain has its slot. The host grain is written only while someone reads
// it (PLAYER_GPU_FLOWS_HOST=on-demand) or always.

#include "gpu.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace mtp {

enum class GpuFlows { Auto, Off };
enum class GpuFlowsHost { OnDemand, Always };
// "auto", "off" (also "on"/"true" for auto, "false"/"none" for off); nullopt otherwise.
std::optional<GpuFlows> parse_gpu_flows(std::string_view s);
const char* gpu_flows_name(GpuFlows m);
// "on-demand", "always" (also "on_demand", "ondemand"); nullopt otherwise.
std::optional<GpuFlowsHost> parse_gpu_flows_host(std::string_view s);
const char* gpu_flows_host_name(GpuFlowsHost m);

// libmxl-gpu loaded (once per process); false with `why` when it is not there.
bool mxl_gpu_available(std::string& why);

// Whether the host grains are wanted, protocol §6 (mxl-gpu docs/protocol.md): a core MXL reader
// read the flow within the window (core MXL's lastReadTime, through a reader of our own that never
// reads grains), or a GPU reader that falls back holds ${domain}/.mxl-gpu/${flow}/host shared.
// libmxl-gpu's mxlGpuCreateHostDemandEx does the same but finds libmxl as a shared library, and
// the playout links MXL statically: this is that check with the playout's own MXL.
class HostDemand {
public:
    HostDemand(void* mxl_instance, const std::string& domain, const std::string& flow_id);
    ~HostDemand();
    HostDemand(const HostDemand&) = delete;
    HostDemand& operator=(const HostDemand&) = delete;
    bool wanted(std::uint64_t window_ns);

private:
    void* instance_ = nullptr;
    void* reader_ = nullptr;
    int host_fd_ = -1;
};

class GpuFlowWriter {
public:
    struct Options {
        std::string domain;
        std::string flow_id;
        std::uint64_t grain_size = 0;  // bytes of a host grain (fill, and the v210a alpha plane)
        std::uint32_t slots = 16;      // the ring from the start (what recorders ask for: 15)
        GpuFlowsHost host = GpuFlowsHost::OnDemand;
        void* mxl_instance = nullptr;  // the playout's MXL instance (the flow's writer)
    };

    explicit GpuFlowWriter(Options o);
    ~GpuFlowWriter();
    GpuFlowWriter(const GpuFlowWriter&) = delete;
    GpuFlowWriter& operator=(const GpuFlowWriter&) = delete;

    // Writer thread, per grain. begin: the slot of grain `index`, marked as being written; false
    // while the copy is not filled (starting, growing, failed): the grain is then host only.
    bool begin(std::uint64_t index, gpu::DevPtr& slot);
    // After the GPU work writing the slot completed: publishes it. `converted`: the picture was
    // converted on the GPU (else uploaded); `host`: the host grain carries the picture.
    void commit(std::uint64_t index, bool converted, bool host);
    // The begun grain could not be written (a GPU error): the copy stops (readers fall back).
    void abort(const std::string& why);
    gpu::Stream& stream() { return *stream_; }
    // Whether this grain's host payload is wanted (always, or on demand).
    bool host_wanted();
    bool active() const { return state_.load() == State::Active; }
    nlohmann::json status() const;

    std::uint64_t grains_converted() const { return converted_.load(); }
    std::uint64_t grains_uploaded() const { return uploaded_.load(); }
    std::uint64_t host_skipped() const { return host_skipped_.load(); }
    std::uint64_t host_written() const { return host_written_.load(); }

private:
    enum class State { Starting, Active, Failed };
    void main();
    bool open(std::uint32_t slots, std::string& why);  // mu_ held
    void close();                                       // mu_ held

    Options opt_;
    std::unique_ptr<gpu::Stream> stream_;
    std::unique_ptr<HostDemand> demand_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::condition_variable cv_;
    std::mutex cv_mu_;

    // The copy: the writer thread holds mu_ from begin to commit; the thread that (re)makes the
    // ring holds it while it does (those grains are host only).
    mutable std::mutex mu_;
    std::unique_lock<std::mutex> held_;
    void* writer_ = nullptr;   // mxlGpuWriter
    void* memory_ = nullptr;   // mxlGpuCudaMemory
    gpu::DevPtr base_ = 0;
    std::uint64_t stride_ = 0;
    std::uint32_t slots_ = 0;
    std::uint64_t generation_ = 0;
    std::uint8_t uuid_[16] = {};
    std::atomic<State> state_{State::Starting};
    std::string reason_;  // mu_: why it is starting or failed
    std::atomic<std::uint32_t> grows_{0};
    std::atomic<bool> host_last_{true};

    std::atomic<std::uint64_t> converted_{0}, uploaded_{0}, host_skipped_{0}, host_written_{0};
};

}  // namespace mtp
