#pragma once

#include "audio.hpp"
#include "format.hpp"
#include "playout.hpp"
#include "motion.hpp"
#include "pattern.hpp"
#include "timecode.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace mtp {

enum class KeyMode { Off, FillKey, V210a };
enum class AlphaMode { Straight, Premultiplied };
enum class FitMode { Fit, Fill, Center };
enum class FpsMode { RepeatDrop, Motion };
enum class PauseAudio { Silence, HoldTone };
enum class IdleKey { Opaque, Transparent };

KeyMode parse_key_mode(std::string_view s);
const char* key_mode_name(KeyMode m);

struct TextLayerConfig {
    std::string text;
    std::string anchor = "bl";  // tl tc tr ml mc mr bl bc br
    double offset_x = 0;        // percent of frame
    double offset_y = 0;
    double size = 4;            // percent of frame height
    std::string font = "DejaVu Sans";
    std::string color = "#FFFFFF";
    double opacity = 1;
    bool box = false;
    std::string box_color = "#000000";
    double box_opacity = 0.5;
    double box_padding = 0.4;  // percent of frame height
    bool outline = false;
    std::string outline_color = "#000000";
    bool shadow = false;
};

struct MovingBoxConfig {
    bool enabled = false;
    std::string content = "builtin";  // "builtin" or a library item id
    MotionParams motion;
    std::string color = "#FFCC00";
};

// Playout outputs go to air: no burn-in unless one is switched on (the test player had label,
// timecode, frame counter, item and flow id on).
struct BurnInConfig {
    bool label = false;
    std::string label_anchor = "tl";
    bool timecode = false;
    bool utc_clock = false;
    bool local_clock = false;
    bool frame_counter = false;
    bool frame_counter_absolute = true;
    bool item = false;
    bool flow_id = false;
    bool on_keyed_stills = false;
    std::vector<TextLayerConfig> texts;
    std::vector<MovingBoxConfig> boxes;  // up to 2
};

BurnInConfig burnin_from_json(const nlohmann::json& j);
nlohmann::json burnin_to_json(const BurnInConfig& b);

struct OutputConfig {
    std::string label;
    std::string format;  // empty = platform format
    int audio_channels = 0;  // 0 = platform default
    bool anc = true;
    TcSource tc_source = TcSource::Tai;
    bool drop_frame = true;
    AtcKind atc = AtcKind::Ltc;
    std::int64_t free_start_frame = 0;
    KeyMode key_mode = KeyMode::Off;
    int key_min = 64;
    int key_max = 940;
    IdleKey idle_key = IdleKey::Opaque;
    PauseAudio pause_audio = PauseAudio::Silence;
    bool loop = true;
    // Playout: a clip cued while nothing is on air is parked on air (park) or waits for the take
    // (background). PLAYER_CUE_MODE, or "cue_mode" per output in the configuration file.
    CueMode cue_mode = CueMode::Park;
    bool cue_mode_set = false;  // set per output (else PLAYER_CUE_MODE applies)
    // The cued clip is taken by itself when the program is done (Playout::set_auto_take).
    // PLAYER_AUTO_TAKE, or "auto_take" per output.
    bool auto_take = false;
    bool auto_take_set = false;
    BurnInConfig burnin;
};

// One effective setting and where it came from: "environment", "file", "argument" (--config)
// or "default". Listed by GET /api/v1/config.
struct SettingOrigin {
    std::string key;
    std::string value;
    std::string source;
};

struct Config {
    VideoFormat format;
    int outputs = 2;
    int audio_channels = 16;
    std::string library_dir = "/data/library";
    std::string import_dir;
    int convert_concurrency = 1;
    int convert_threads = 2;
    int decode_threads = 4;
    // PLAYER_HW_DECODE: auto, cuda or off (hwdecode.hpp), normalised to one of those.
    std::string hw_decode = "auto";
    // PLAYER_GPU_FLOWS: auto or off (gpuflow.hpp): each output fills its video flow's GPU copy.
    std::string gpu_flows = "auto";
    // PLAYER_GPU_FLOWS_HOST: on-demand or always: the host grains of a GPU-converted picture.
    std::string gpu_flows_host = "on-demand";
    double loudness_target_lufs = -23;  // PLAYER_LOUDNESS_TARGET: a clip's automatic level
    // PLAYER_LOUDNESS_CHANNELS: the output channels a clip's loudness is measured on (its programme),
    // after its audio map.
    std::string loudness_channels = "1-2";
    double ram_clip_max_s = 20;
    int ram_budget_mb = 4096;
    int preroll_frames = 25;
    // PLAYER_WRITE_AHEAD_GRAINS: each output renders this many grains ahead of the TAI clock
    // (2.3.0), so a grain is in its flows before its time even when rendering it takes long.
    int write_ahead_grains = 1;
    CueMode cue_mode = CueMode::Park;
    bool auto_take = false;
    std::string config_dir = "/config";
    std::string mxl_scan_path = "/Volumes/mxl";
    std::string mxl_domain_dir;
    std::string mxl_domain_id;
    std::uint64_t history_duration_ns = 1000000000ull;
    bool mxl_cleanup_on_exit = false;
    std::string nmos_registry_address;
    int nmos_registry_port = 3210;
    std::string nmos_query_address;
    int nmos_query_port = 3211;
    bool nmos_dns_sd = false;
    int nmos_port = 3282;
    std::string nmos_seed;
    std::string nmos_label = "MXL Playout";
    nlohmann::json nmos_tags = nlohmann::json::object();
    std::string nmos_host_address;
    int shutdown_timeout_s = 10;
    int web_port = 8130;
    std::string widget_frame_ancestors = "'self'";  // CSP frame-ancestors of /widget/*, CORS origins of /widgets
    std::string config_path = "/config/player.json";
    std::string state_path = "/config/state.json";
    std::string font_dir;
    std::string web_root;
    std::uint64_t upload_limit_bytes = 20ull << 30;
    int sprite_max_px = 512;
    std::vector<OutputConfig> output_configs;
    std::vector<SettingOrigin> settings;  // every setting in README order
    // Not a setting: a handover standby (LM_HANDOVER=standby) reads the library read only.
    bool library_read_only = false;
};

// env > file > defaults. Throws Error on invalid values (caller exits 78).
Config load_config(const std::string& file_path, const char* const* envp);

std::string default_domain_dir(const std::string& seed, const std::string& scan_path = "/Volumes/mxl");
bool ipv4_literal(std::string_view s);
std::string detect_announce_address();
void require_announce_address(const std::string& ip);

}  // namespace mtp
