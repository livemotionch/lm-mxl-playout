#pragma once

#include "format.hpp"
#include "uuid_util.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mtp {

// Creates the output domain once. Does not overwrite an existing domain_def.json
// or options.json. Returns the domain's id: an existing id that differs from
// domain_id is logged and kept.
std::string ensure_output_domain(const std::string& domain_dir, const std::string& domain_id, std::uint64_t history_duration_ns);

class MxlSession {
public:
    MxlSession() = default;
    ~MxlSession();
    MxlSession(const MxlSession&) = delete;
    MxlSession& operator=(const MxlSession&) = delete;

    void open(const std::string& domain_dir, const std::string& domain_id, std::uint64_t history_duration_ns);
    void close();
    void remove_own_domain();
    const std::string& domain_dir() const { return domain_; }
    const std::string& domain_id() const { return domain_id_; }
    void* instance() const { return instance_; }

private:
    std::string domain_;
    std::string domain_id_;
    void* instance_ = nullptr;
};

enum class FlowKind { Video, Audio, Data, Key };

class MxlFlow {
public:
    MxlFlow();
    ~MxlFlow();
    MxlFlow(const MxlFlow&) = delete;
    MxlFlow& operator=(const MxlFlow&) = delete;

    bool active() const { return writer_ != nullptr; }
    const std::string& id() const { return id_; }

    // Creates or reopens the flow. Replaces any writer already held.
    void open(MxlSession& session, const std::string& flow_json);
    void close(MxlSession& session);

    bool write_video(std::uint64_t index, const std::uint8_t* data, std::size_t size);
    // `count` samples per channel from sample `first_sample` on: MXL's sample range
    // [first_sample, first_sample + count), which MXL addresses by its end.
    bool write_audio(std::uint64_t first_sample, const float* planar, int channels, int count);
    bool write_data(std::uint64_t index, const std::uint8_t* data, std::size_t size);

    // Opens grain `index` to be written in place: returns its payload and size, or nullptr.
    // commit_grain() must follow.
    std::uint8_t* open_grain(std::uint64_t index, std::size_t& size);
    // `invalid`: committed without its payload (MXL_GRAIN_FLAG_INVALID), with index and timing: a
    // grain whose picture is only in the flow's GPU copy (PLAYER_GPU_FLOWS_HOST=on-demand).
    bool commit_grain(bool invalid = false);
    // Bytes of one grain's payload (a grain opened and cancelled); 0 when the flow is not open.
    std::size_t grain_size(Rational rate);

    std::uint64_t current_index(Rational rate) const;

private:
    struct OpenGrain;
    std::string id_;
    void* writer_ = nullptr;
    int channels_ = 0;
    std::unique_ptr<OpenGrain> open_;
};

std::string video_flow_json(const Uuid& id, const std::string& label, const std::string& group, const char* role, const VideoFormat& fmt,
                            bool v210a, const Uuid& source_id, const Uuid& device_id);
std::string audio_flow_json(const Uuid& id, const std::string& label, const std::string& group, int channels, const Uuid& source_id,
                            const Uuid& device_id);
std::string data_flow_json(const Uuid& id, const std::string& label, const std::string& group, const VideoFormat& fmt, const Uuid& source_id,
                           const Uuid& device_id);

struct GrainProbe {
    bool ok = false;
    std::uint64_t index = 0;
    int y = 0;
    int cb = 0;
    int cr = 0;
    std::uint64_t fnv = 0;
    std::vector<std::uint8_t> head;  // first min(grain size, 4096) bytes
};

GrainProbe read_grain(MxlSession& session, const std::string& flow_id, std::uint64_t index, int width, int height, int timeout_ms);

}  // namespace mtp
