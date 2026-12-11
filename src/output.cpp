#include "output.hpp"

#include "anc.hpp"
#include "audio.hpp"
#include "decode.hpp"
#include "direct.hpp"
#include "gpu.hpp"
#include "overlay.hpp"
#include "pattern.hpp"
#include "motion.hpp"
#include "playlist.hpp"
#include "v210.hpp"

#include <mxl/time.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <unistd.h>

namespace mtp {
namespace {

namespace fs = std::filesystem;

// A grain opened to be rendered in place. `direct` when its payload has the expected size;
// otherwise the frame is rendered into a buffer and copied in at commit, as before.
struct GrainTarget {
    MxlFlow* flow = nullptr;
    std::uint8_t* payload = nullptr;
    std::size_t size = 0;
    bool direct = false;

    void open(MxlFlow& f, std::uint64_t index, std::size_t expected) {
        payload = f.open_grain(index, size);
        if (!payload) return;
        flow = &f;
        direct = size == expected;
    }
    bool opened() const { return flow != nullptr; }
    // `a` then `b` are copied in unless they were rendered in place.
    bool commit(const std::uint8_t* a, std::size_t a_bytes, const std::uint8_t* b = nullptr, std::size_t b_bytes = 0) {
        if (!direct) {
            const std::size_t na = std::min(a_bytes, size);
            std::memcpy(payload, a, na);
            const std::size_t nb = b ? std::min(b_bytes, size - na) : 0;
            if (nb > 0) std::memcpy(payload + na, b, nb);
            if (na + nb < size) std::memset(payload + na + nb, 0, size - na - nb);
        }
        return flow->commit_grain();
    }
    // The payload is left as it is: the picture is only in the flow's GPU copy (or was written
    // there by a download), `invalid` when it is not in the payload.
    bool commit_as_is(bool invalid) { return flow->commit_grain(invalid); }
};

// What one plane of a grain slot holds under the overlay: the still source (by token; null when
// unknown or rendered) and the areas the overlay drew on it last.
struct PlaneState {
    std::shared_ptr<const void> token;
    std::vector<DrawnRect> rects;
};

// A grain slot of the ring, found by its payload address (stable while the flow is open).
struct SlotState {
    PlaneState fill;   // the v210 fill, or the key for key grains
    PlaneState alpha;  // the v210a alpha plane; the overlay draws on it where it draws on the fill
};

// Puts a still source under the overlay. A grain slot that holds it already gets back only the
// areas the last overlay drew on; anything else is copied whole. A frame rendered in place
// (src.data null) leaves the slot's content unknown.
void place_still(std::uint8_t* dst, std::size_t bytes, int width, int height, const StillFrame& src, PlaneState* state) {
    if (!src.data) {
        if (state) state->token.reset();
        return;
    }
    if (state && state->token && state->token == src.token) {
        for (const auto& r : state->rects) restore_v210_rect(dst, src.data, width, height, r.x, r.y, r.w, r.h);
        return;
    }
    std::memcpy(dst, src.data, bytes);
    if (state) state->token = src.token;
}

// The same for the v210a alpha plane (always a still source).
void place_alpha(std::uint8_t* dst, std::size_t bytes, int width, int height, const StillFrame& src, PlaneState* state) {
    if (state && state->token && state->token == src.token) {
        for (const auto& r : state->rects) restore_a10_rect(dst, src.data, width, height, r.x, r.y, r.w, r.h);
        return;
    }
    std::memcpy(dst, src.data, bytes);
    if (state) state->token = src.token;
}

std::string hostname() {
    const char* announced = std::getenv("NMOS_HOST_ADDRESS");
    if (announced && *announced) return announced;
    char buf[256] = {};
    if (gethostname(buf, sizeof(buf) - 1) != 0) return "player";
    return buf;
}

std::string clock_string(bool local) {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    if (local) localtime_r(&now, &tm);
    else gmtime_r(&now, &tm);
    char b[32];
    std::strftime(b, sizeof(b), "%H:%M:%S", &tm);
    return b;
}

int parse_tc_frames(const std::string& tc, int fps) {
    // HH:MM:SS:FF or HH:MM:SS;FF
    if (tc.size() < 11) return 0;
    auto grab = [&](int i) { return (tc[i] - '0') * 10 + (tc[i + 1] - '0'); };
    Timecode t;
    t.hh = grab(0);
    t.mm = grab(3);
    t.ss = grab(6);
    t.ff = grab(9);
    t.fps = fps;
    t.drop = tc.size() > 8 && tc[8] == ';';
    return static_cast<int>(timecode_to_frames(t));
}

}  // namespace

SourceDesc source_from_json(const nlohmann::json& j) {
    SourceDesc s;
    s.type = j.value("type", "pattern");
    s.pattern = j.value("pattern", "smpte_rp219");
    s.pluge = j.value("pluge", false);
    s.audio = j.value("audio", "sine");
    s.frequency = j.value("frequency", 1000.0);
    s.level_dbfs = j.value("level_dbfs", -18.0);
    s.sync_beep = j.value("sync_beep", s.pattern == "av_sync");
    s.item_id = j.value("item_id", j.value("item", ""));
    s.playlist_id = j.value("playlist_id", j.value("playlist", ""));
    if (j.contains("entries")) {
        for (const auto& e : j.at("entries")) {
            PlaylistEntry pe;
            pe.item_id = e.value("item_id", "");
            pe.loops = e.value("loops", 1);
            pe.frames = e.value("frames", 1);
            s.entries.push_back(pe);
        }
    }
    return s;
}

nlohmann::json source_to_json(const SourceDesc& s) {
    // The entries too: the state file restores a playlist from them (it came back empty and black).
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& e : s.entries) entries.push_back(nlohmann::json{{"item_id", e.item_id}, {"loops", e.loops}, {"frames", e.frames}});
    return nlohmann::json{{"type", s.type},
                          {"pattern", s.pattern},
                          {"pluge", s.pluge},
                          {"audio", s.audio},
                          {"frequency", s.frequency},
                          {"level_dbfs", s.level_dbfs},
                          {"sync_beep", s.sync_beep},
                          {"item_id", s.item_id},
                          {"playlist_id", s.playlist_id},
                          {"entries", entries}};
}

Output::Output(int index, OutputConfig cfg, VideoFormat platform, MxlSession& mxl, Library& library, Uuid node, std::string font_dir,
               double ram_max_s, int preroll_frames, int write_ahead_grains)
    : index_(index),
      write_ahead_(static_cast<std::uint64_t>(std::max(0, write_ahead_grains))),
      mxl_(mxl),
      library_(library),
      node_(std::move(node)),
      font_dir_(std::move(font_dir)),
      platform_(std::move(platform)),
      ram_max_s_(ram_max_s),
      preroll_frames_(preroll_frames),
      cfg_(std::move(cfg)) {
    fmt_ = cfg_.format.empty() ? platform_ : *parse_format(cfg_.format);
    ids_ = derive_output_ids(node_, index_, fmt_, cfg_.audio_channels, cfg_.key_mode == KeyMode::V210a);
    loop_ = cfg_.loop;
    source_.pattern = "smpte_rp219";
    source_.audio = "sine";
    playout_.set_cue_mode(cfg_.cue_mode);
    playout_.set_auto_take(cfg_.auto_take);
    for (int i = 0; i < 2; ++i) decoders_[i] = std::make_unique<StreamDecoder>(index_, preroll_frames_);
    refresh_gains();
}

void Output::refresh_gains() {
    auto g = std::make_shared<Gains>();
    for (const auto& it : library_.list()) {
        auto map = linear_map(effective_map(it.has_audio_map, it.audio_map, it.original.value("audio_channels", 0)));
        if (it.gain_db != 0 || !map.empty()) (*g)[it.id] = ClipSound{static_cast<float>(dbfs_to_lin(it.gain_db)), std::move(map)};
    }
    gains_.store(std::move(g));
}

Output::~Output() { join(); }

void Output::start() {
    stop_ = false;
    loader_ = std::thread([this] { loader_main(); });
    for (auto& d : decoders_) d->start();
    thread_ = std::thread([this] { writer_main(); });
}

void Output::join() {
    stop_ = true;
    if (loader_.joinable()) loader_.join();
    if (thread_.joinable()) thread_.join();
    for (auto& d : decoders_)
        if (d) d->stop();
}

OutputIds Output::ids() const {
    std::lock_guard lock(mu_);
    return ids_;
}

Output::FlowDefs Output::flow_defs(const OutputIds& ids, const OutputConfig& cfg, const VideoFormat& fmt) {
    const std::string group = cfg.label;
    FlowDefs d;
    d.video = video_flow_json(ids.video_flow, cfg.label, group, "Video", fmt, cfg.key_mode == KeyMode::V210a, ids.video_source, ids.device);
    d.audio = audio_flow_json(ids.audio_flow, cfg.label + " audio", group, cfg.audio_channels, ids.audio_source, ids.device);
    if (cfg.anc) d.data = data_flow_json(ids.data_flow, cfg.label + " data", group, fmt, ids.data_source, ids.device);
    if (cfg.key_mode == KeyMode::FillKey) d.key = video_flow_json(ids.key_flow, cfg.label + " key", group, "Key", fmt, false, ids.key_source, ids.device);
    return d;
}

std::vector<std::string> Output::flow_definitions() const {
    std::lock_guard lock(mu_);
    const auto d = flow_defs(ids_, cfg_, fmt_);
    std::vector<std::string> out;
    for (const auto* s : {&d.video, &d.audio, &d.data, &d.key})
        if (!s->empty()) out.push_back(*s);
    return out;
}

VideoFormat Output::format() const {
    std::lock_guard lock(mu_);
    return fmt_;
}

AudioProgram Output::program_for(const SourceDesc& src, int channels) const {
    const auto sig = parse_audio_signal(src.audio);
    AudioProgram p;
    if (sig == AudioSignal::IdentFreq) p = make_ident_freq_program(channels, src.level_dbfs);
    else if (sig == AudioSignal::IdentBeeps) p = make_ident_beep_program(channels, src.level_dbfs);
    else if (sig == AudioSignal::IdentEbu) p = make_ebu_ident_program(channels, src.level_dbfs);
    else p = make_uniform_program(channels, sig, src.frequency, src.level_dbfs);
    p.sync_beep = src.sync_beep || src.pattern == "av_sync" || sig == AudioSignal::SyncBeep;
    return p;
}

Output::Media Output::load_media(const SourceDesc& src, const VideoFormat& fmt) const {
    Media media;
    if (src.type == "pattern") {
        PatternRequest req;
        req.format = fmt;
        req.pattern = parse_video_pattern(src.pattern);
        req.pluge = src.pluge;
        if (pattern_moves(req.pattern)) return media;
        media.pattern = src.pattern;
        media.pattern_pluge = src.pluge;
        media.format = fmt.name;
        const bool sync = src.sync_beep || src.pattern == "av_sync";
        req.frame_index = 1;  // not a sync frame: av_sync flashes on frame 0 of each second
        for (int flash = 0; flash < (sync ? 2 : 1); ++flash) {
            req.flash = flash == 1;
            media.pattern_v210[flash].assign(v210_size(fmt.width, fmt.height), 0);
            render_pattern(req, media.pattern_v210[flash].data());
        }
        return media;
    }
    if (src.type != "video" && src.type != "still") return media;
    if (src.item_id.empty() || !library_.exists(src.item_id)) return media;
    LibraryItem item;
    try {
        item = library_.get(src.item_id);
    } catch (...) {
        return media;
    }
    media.name = item.name;
    media.item_id = item.id;
    media.format = fmt.name;
    const auto dir = fs::path(library_.item_dir(item.id));
    if (item.type == ItemType::Still) {
        const auto conv = item.conversions.value(fmt.name, nlohmann::json::object());
        if (conv.value("status", "") != "ready") {
            library_.ensure_format(item.id, fmt);
            return media;
        }
        if (conv.value("direct", false)) {
            // Decoded from the original now (an image takes milliseconds).
            std::string err;
            if (!render_still((dir / item.original.value("filename", "original.bin")).string(), item.fit, item.alpha_mode == "premultiplied", fmt,
                              media.still_fill, media.still_key, media.still_a10, err)) {
                media.still_fill.clear();
                media.error = err;
                return media;
            }
            media.still = true;
            media.premultiplied = item.alpha_mode == "premultiplied";
            media.ready = true;
            media.frames = 1;
            return media;
        }
        std::ifstream in(dir / ("frame-" + fmt.name + ".v210"), std::ios::binary);
        media.still_fill.assign(std::istreambuf_iterator<char>(in), {});
        std::ifstream kin(dir / ("key-" + fmt.name + ".v210"), std::ios::binary);
        media.still_key.assign(std::istreambuf_iterator<char>(kin), {});
        std::ifstream ain(dir / ("alpha-" + fmt.name + ".a10"), std::ios::binary);
        media.still_a10.assign(std::istreambuf_iterator<char>(ain), {});
        media.still = true;
        media.premultiplied = item.alpha_mode == "premultiplied";
        media.ready = !media.still_fill.empty();
        media.frames = 1;
        return media;
    }
    if (item.type == ItemType::Sprite) return load_animation(item, dir, fmt);
    if (item.type != ItemType::Video) return media;
    const auto conv = item.conversions.value(fmt.name, nlohmann::json::object());
    if (conv.value("status", "") != "ready") {
        library_.ensure_format(item.id, fmt);
        return media;
    }
    media.frames = conv.value("frames", 1);
    media.channels = conv.value("audio_channels", 0);
    if (media.channels <= 0) {
        std::lock_guard lock(mu_);
        media.channels = cfg_.audio_channels;
    }
    if (item.original.contains("timecode")) media.tc_start = item.original.value("timecode", "00:00:00:00");
    if (conv.value("direct", false)) {
        // Streams from the original, decoded and conformed while it plays.
        DirectSpec spec;
        spec.path = (dir / item.original.value("filename", "original.bin")).string();
        spec.fit = item.fit;
        spec.scan = item.original.value("scan", "progressive");
        spec.color_space = item.original.value("color_space", "");
        spec.threads = library_.decode_threads();
        spec.hw = library_.hw_decode();
        media.ready = fs::exists(spec.path);
        media.ram = false;
        media.mezz = spec.key();
        return media;
    }
    const double seconds = fmt.frame_rate.to_double() > 0 ? static_cast<double>(media.frames) / fmt.frame_rate.to_double() : 0;
    const auto mezz = dir / conv.value("mezz", "mezz-" + fmt.name + ".mov");
    const std::uint64_t bytes = static_cast<std::uint64_t>(media.frames) * v210_size(fmt.width, fmt.height);
    // In RAM when short and when it fits the process-wide budget (else it streams).
    auto hold = seconds <= ram_max_s_ ? library_.reserve_ram(bytes) : nullptr;
    if (hold) {
        std::string err;
        media.ram_hold = std::move(hold);
        if (load_mezzanine(mezz.string(), media.clip, err)) {
            media.ram = true;
            media.ready = true;
            media.frames = media.clip.frames;
            media.channels = media.clip.channels;
            return media;
        }
        log_warn("ram load failed: " + err);
        media.ram_hold.reset();
    }
    media.ready = fs::exists(mezz);
    media.ram = false;
    media.mezz = mezz.string();
    return media;
}

// An animated GIF or APNG played as a source: the frames converted for this format are read into
// RAM once (bounded by PLAYER_RAM_BUDGET_MB). One frame is a still with alpha.
Output::Media Output::load_animation(const LibraryItem& item, const fs::path& dir, const VideoFormat& fmt) const {
    Media media;
    media.name = item.name;
    media.item_id = item.id;
    media.format = fmt.name;
    const auto conv = item.conversions.value(fmt.name, nlohmann::json::object());
    if (conv.value("status", "") == "failed") {
        media.error = conv.value("error", "conversion failed");
        return media;
    }
    if (conv.value("status", "") != "ready" || !conv.contains("clip")) {
        library_.ensure_format(item.id, fmt);  // also converts a sprite from before 1.3.0 once more
        return media;
    }
    if (!conv.value("clip", false)) {
        media.error = conv.value("clip_error", "not converted as a clip");
        return media;
    }
    KeyMode key_mode;
    int key_min, key_max;
    {
        std::lock_guard lock(mu_);
        key_mode = cfg_.key_mode;
        key_min = cfg_.key_min;
        key_max = cfg_.key_max;
    }
    const bool direct = conv.value("direct", false);
    std::vector<double> durations;
    if (direct) {
        durations = item.original.value("anim_durations", std::vector<double>{});
    } else {
        try {
            std::ifstream in(dir / "sprite.json");
            nlohmann::json meta;
            in >> meta;
            for (const auto& fr : meta.value("frames", nlohmann::json::array())) durations.push_back(fr.value("duration", 0.1));
        } catch (...) {
            media.error = "sprite.json unreadable";
            return media;
        }
    }
    const std::size_t n = durations.size();
    const std::size_t full = v210_size(fmt.width, fmt.height);
    const std::size_t a10 = alpha10_size(fmt.width, fmt.height);
    const auto fill_path = dir / ("anim-" + fmt.name + ".v210");
    const auto a10_path = dir / ("anim-" + fmt.name + ".a10");
    std::error_code ec;
    std::string stamp;
    if (direct) {
        stamp = "direct|" + item.fit + "|" + item.alpha_mode;
    } else {
        stamp = std::to_string(fs::last_write_time(fill_path, ec).time_since_epoch().count());
    }
    if (n == 0 || ec) {
        media.error = direct ? item.original.value("anim_error", "the animation could not be decoded") : "clip files missing; re-convert the item";
        return media;
    }
    // A direct animation is decoded from the original once, for its fill and its alpha.
    std::vector<std::uint8_t> dec_fill, dec_a10;
    bool decoded = false;
    std::string err;
    auto decode = [&]() {
        if (decoded) return true;
        std::vector<double> d;
        decoded = render_animation((dir / item.original.value("filename", "original.bin")).string(), item.fit, item.alpha_mode == "premultiplied", fmt,
                                   library_.ram_budget(), dec_fill, dec_a10, d, err) &&
                  d.size() == n;
        if (!decoded && err.empty()) err = "the animation changed since it was uploaded; upload it again";
        return decoded;
    };
    auto read_all = [](const fs::path& p, std::vector<std::uint8_t>& out) {
        std::ifstream in(p, std::ios::binary);
        return in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())) &&
               in.gcount() == static_cast<std::streamsize>(out.size());
    };
    auto load_fill = [&](std::vector<std::uint8_t>& out) {
        if (!direct) return read_all(fill_path, out);
        if (!decode() || dec_fill.size() != out.size()) return false;
        out.swap(dec_fill);
        return true;
    };
    auto load_a10 = [&](std::vector<std::uint8_t>& out) {
        if (!direct) return read_all(a10_path, out);
        if (dec_a10.empty() || !decoded) {
            decoded = false;
            if (!decode()) return false;
        }
        if (dec_a10.size() != out.size()) return false;
        out.swap(dec_a10);
        return true;
    };
    // Shared by every output playing this item at this format: the fill, the v210a alpha, and the
    // fill_key key per key range (made from the alpha frame by frame, here and not per grain).
    const std::string base = item.id + "|" + fmt.name + "|" + stamp;
    media.anim_fill = library_.shared_blob(base + "|fill", n * full, load_fill, err);
    if (media.anim_fill && key_mode == KeyMode::V210a) {
        media.anim_alpha = library_.shared_blob(base + "|a10", n * a10, load_a10, err);
    } else if (media.anim_fill && key_mode == KeyMode::FillKey) {
        const std::string k = base + "|key|" + std::to_string(key_min) + "|" + std::to_string(key_max);
        media.anim_alpha = library_.shared_blob(k, n * full, [&](std::vector<std::uint8_t>& key) {
            std::vector<std::uint8_t> planes(n * a10);
            if (!load_a10(planes)) return false;
            std::vector<std::uint16_t> a(static_cast<std::size_t>(fmt.width)), ky(static_cast<std::size_t>(fmt.width));
            std::vector<std::uint16_t> kc(static_cast<std::size_t>(fmt.width / 2), kCMid);
            const std::uint32_t stride = v210_line_stride(fmt.width), astride = alpha10_line_stride(fmt.width);
            for (std::size_t f = 0; f < n; ++f) {
                const std::uint8_t* plane = planes.data() + f * a10;
                for (int row = 0; row < fmt.height; ++row) {
                    unpack_alpha10_line(plane + static_cast<std::size_t>(row) * astride, fmt.width, a.data());
                    for (int x = 0; x < fmt.width; ++x) ky[x] = static_cast<std::uint16_t>(alpha_to_key(a[x] / 1023.0, key_min, key_max));
                    pack_v210_line(ky.data(), kc.data(), kc.data(), fmt.width, key.data() + f * full + static_cast<std::size_t>(row) * stride);
                }
            }
            return true;
        }, err);
    }
    if (!media.anim_fill || (key_mode != KeyMode::Off && !media.anim_alpha)) {
        media.anim_fill.reset();
        media.anim_alpha.reset();
        media.error = err;
        return media;
    }
    media.premultiplied = item.alpha_mode == "premultiplied";
    media.ready = true;
    if (n == 1) {
        media.still = true;
        media.frames = 1;
        media.still_fill = media.anim_fill->data;
        if (key_mode == KeyMode::V210a) media.still_a10 = media.anim_alpha->data;
        else if (key_mode == KeyMode::FillKey) media.still_key = media.anim_alpha->data;
        media.anim_fill.reset();
        media.anim_alpha.reset();
        return media;
    }
    media.anim = true;
    media.frames = conv.value("clip_frames", animation_loop_frames(conv.value("seconds", 0.0), fmt.frame_rate));
    media.anim_durations = std::move(durations);
    return media;
}

void Output::loader_main() {
    int seen = -1;
    std::vector<std::shared_ptr<const Media>> graveyard;  // freed here once nobody else holds them
    while (!stop_) {
        std::erase_if(graveyard, [](const std::shared_ptr<const Media>& m) { return m.use_count() == 1; });
        SourceDesc src;
        VideoFormat fmt;
        int ticket = 0;
        {
            std::lock_guard lock(mu_);
            src = load_override_ ? load_src_ : source_;
            fmt = fmt_;
            ticket = media_gen_;
            for (auto& m : layer_graveyard_) graveyard.push_back(std::move(m));
            layer_graveyard_.clear();
        }
        if (load_layers(fmt, graveyard)) continue;  // one playout layer loaded: look again
        if (ticket == seen) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        Media loaded = load_media(src, fmt);
        {
            std::lock_guard lock(mu_);
            if (media_gen_ == ticket) {
                auto pub = std::make_shared<const Media>(std::move(loaded));
                ram_bytes_ = 0;
                if (pub->ram) ram_bytes_ = pub->clip.v210.size() + pub->clip.audio.size() * sizeof(float);
                if (pub->anim) ram_bytes_ = pub->anim_fill->data.size() + (pub->anim_alpha ? pub->anim_alpha->data.size() : 0);
                // The replaced media goes to the graveyard: the writer may still hold it (and grain
                // slots its frames), and freeing hundreds of MB there would cost it a frame.
                if (auto old = published_.exchange(std::move(pub))) graveyard.push_back(std::move(old));
                seen = ticket;
            }
        }
    }
}

void Output::unpin_payloads() {
    for (auto& [p, ok] : gpu_pinned_)
        if (ok) gpu::host_unregister(p);
    gpu_pinned_.clear();
}

void Output::reopen(const OutputConfig& cfg, const VideoFormat& fmt) {
    // The GPU copy goes first (its native lock), and the pinned payloads before their mappings.
    gpu_flow_.store(nullptr);
    unpin_payloads();
    if (flows_open_) {
        video_.close(mxl_);
        audio_.close(mxl_);
        data_.close(mxl_);
        key_.close(mxl_);
        flows_open_ = false;
    }
    ids_ = derive_output_ids(node_, index_, fmt, cfg.audio_channels, cfg.key_mode == KeyMode::V210a);
    const auto defs = flow_defs(ids_, cfg, fmt);
    try {
        video_.open(mxl_, defs.video);
        audio_.open(mxl_, defs.audio);
        if (!defs.data.empty()) data_.open(mxl_, defs.data);
        if (!defs.key.empty()) key_.open(mxl_, defs.key);
        flows_open_ = true;
    } catch (const std::exception& ex) {
        log_error(std::string("flow open failed: ") + ex.what());
    }
    // A handover standby fills no GPU copy: the process on air is its native writer.
    gpu_deferred_ = false;
    if (flows_open_ && handover_ && !handover_->owns_state()) {
        gpu_deferred_ = true;
        std::lock_guard lock(gpu_mu_);
        gpu_off_reason_ = "a handover standby: the GPU copy starts once this process is on air";
        return;
    }
    open_gpu_copy(fmt);
}

void Output::open_gpu_copy(const VideoFormat& fmt) {
    // The video flow's GPU copy (PLAYER_GPU_FLOWS=auto): the output is its native writer.
    std::string why;
    const auto mode = parse_gpu_flows(library_.gpu_flows()).value_or(GpuFlows::Auto);
    if (mode == GpuFlows::Off) why = "PLAYER_GPU_FLOWS=off";
    else if (!flows_open_) why = "the flows are not open";
    else if (fmt.interlaced()) why = "an interlaced format (its grains are fields)";
    else if (!gpu::init(why)) {
    } else if (!mxl_gpu_available(why)) {
    } else {
        GpuFlowWriter::Options o;
        o.domain = mxl_.domain_dir();
        o.flow_id = video_.id();
        o.grain_size = video_.grain_size(fmt.grain_rate());
        o.slots = 16;
        o.host = parse_gpu_flows_host(library_.gpu_flows_host()).value_or(GpuFlowsHost::OnDemand);
        o.mxl_instance = mxl_.instance();
        if (!o.grain_size) why = "the video flow's grain size is not known";
        else gpu_flow_.store(std::make_shared<GpuFlowWriter>(std::move(o)));
    }
    {
        std::lock_guard lock(gpu_mu_);
        if (why != gpu_off_reason_ && !why.empty()) log_info("output " + std::to_string(index_) + ": no GPU copy of the video flow: " + why);
        gpu_off_reason_ = why;
    }
}

nlohmann::json Output::gpu_flow_status() const {
    if (auto g = gpu_flow_.load()) {
        auto j = g->status();
        j["frames_downloaded"] = gpu_downloads_.load();
        return j;
    }
    std::lock_guard lock(gpu_mu_);
    return nlohmann::json{{"state", "off"}, {"reason", gpu_off_reason_}, {"frames_downloaded", gpu_downloads_.load()}};
}

std::uint64_t Output::gpu_grains_converted() const {
    auto g = gpu_flow_.load();
    return g ? g->grains_converted() : 0;
}

std::uint64_t Output::gpu_grains_uploaded() const {
    auto g = gpu_flow_.load();
    return g ? g->grains_uploaded() : 0;
}

std::uint64_t Output::host_grains_skipped() const {
    auto g = gpu_flow_.load();
    return g ? g->host_skipped() : 0;
}

// Loads the media of one playout layer that wants it (the program first, then the incoming clip,
// then the next). True when it loaded one.
bool Output::load_layers(const VideoFormat& fmt, std::vector<std::shared_ptr<const Media>>& graveyard) {
    int id = 0;
    ClipSpec spec;
    {
        std::lock_guard lock(mu_);
        int best = 1 << 30;
        for (auto& [k, e] : layers_) {
            if (e.load && e.order < best) {
                best = e.order;
                id = k;
            }
        }
        if (!id) return false;
        auto& e = layers_[id];
        e.load = false;
        spec = e.spec;
    }
    SourceDesc d;
    d.type = spec.type == "still" ? "still" : "video";
    d.item_id = spec.item_id;
    d.audio = "silence";
    auto pub = std::make_shared<const Media>(load_media(d, fmt));
    std::lock_guard lock(mu_);
    auto it = layers_.find(id);
    if (it == layers_.end() || it->second.load) {  // gone, or asked again meanwhile (another format)
        graveyard.push_back(std::move(pub));
        return true;
    }
    if (it->second.media) graveyard.push_back(std::move(it->second.media));
    it->second.media = pub;
    const bool streamed = pub->ready && !pub->mezz.empty() && !pub->anim;
    it->second.signalled = pub->ready && !streamed;
    if (it->second.signalled) playout_.set_ready(id, pub->frames);
    return true;
}

void Output::sync_layers() {
    const auto refs = playout_.layers();
    for (auto it = layers_.begin(); it != layers_.end();) {
        const bool alive = std::any_of(refs.begin(), refs.end(), [&](const LayerRef& r) { return r.id == it->first; });
        if (alive) {
            ++it;
            continue;
        }
        if (it->second.media) layer_graveyard_.push_back(std::move(it->second.media));
        it = layers_.erase(it);
    }
    int order = 0;
    for (const auto& r : refs) {
        auto found = layers_.find(r.id);
        if (found == layers_.end()) {
            LayerMedia e;
            e.spec = r.spec;
            // The same item loaded for another layer (a playlist that loops one clip) is shared,
            // not loaded into RAM a second time.
            for (const auto& [k, o] : layers_) {
                if (o.spec.item_id == r.spec.item_id && o.media && o.media->ready && !o.load) {
                    e.media = o.media;
                    e.load = false;
                    // A streamed video still needs its own stream primed.
                    e.signalled = o.media->mezz.empty() || o.media->anim;
                    if (e.signalled) playout_.set_ready(r.id, o.media->frames);
                    break;
                }
            }
            found = layers_.emplace(r.id, std::move(e)).first;
        }
        found->second.spec = r.spec;  // the end action can change on air (loop)
        found->second.playout_ready = r.ready;
        found->second.preroll = r.preroll;
        found->second.order = order++;
    }
}

std::int64_t Output::frame_now() const {
    const Rational gr = fmt_.grain_rate();
    mxlRational rr{gr.num, gr.den};
    // The grain the writer writes now: the current one plus the write-ahead.
    const std::uint64_t idx = mxlGetCurrentIndex(&rr) + write_ahead_;
    return static_cast<std::int64_t>(fmt_.interlaced() ? idx / 2 : idx);
}

std::int64_t Output::command_frame() const {
    // The writer writes the current frame, or the one after it when it wrote that already. Taking
    // effect one later than that would leave one more frame of the old state on air; earlier, a
    // frame of the new clip parked at its in point before it rolls.
    const std::int64_t now = frame_now();
    const std::int64_t last = playout_.last_tick();
    if (last <= 0 || last < now - 50) return now + 1;  // the writer has not run (yet) or stalled
    return std::max(last + 1, now);
}

bool Output::playout(const std::function<bool(Playout&, std::int64_t now)>& fn) {
    std::function<void()> cb;
    bool ok = false;
    {
        std::lock_guard lock(mu_);
        if (source_.type != "playout") {
            source_ = SourceDesc{};
            source_.type = "playout";
            load_override_ = false;
            origin_valid_ = false;
            media_gen_++;
        }
        ok = fn(playout_, command_frame());
        sync_layers();
        cb = on_change;
    }
    if (cb) cb();
    return ok;
}

void Output::set_auto_take(bool on) {
    std::function<void()> cb;
    {
        std::lock_guard lock(mu_);
        playout_.set_auto_take(on);
        cfg_.auto_take = on;
        cb = on_change;
    }
    if (cb) cb();
}

void Output::set_cue_mode(CueMode m) {
    std::function<void()> cb;
    {
        std::lock_guard lock(mu_);
        playout_.set_cue_mode(m);
        cfg_.cue_mode = m;
        cb = on_change;
    }
    if (cb) cb();
}

void Output::writer_main() {
    OverlayRenderer overlay(font_dir_);
    std::uint64_t last_index = 0;
    bool have_last = false;
    std::unordered_map<std::string, float> applied_gain;  // the level each clip was last played at (ramps a change)
    std::unordered_map<std::string, std::vector<LinearPoint>> applied_map;  // the map it was last played with (crossfades a change)
    MezzanineReader reader;
    std::string reader_path;
    std::int64_t last_loop_index = 0;
    // Two frame buffers, reused: one may be the published thumbnail frame while
    // the other is rendered. A new 5.5 MB buffer per grain cost a zero fill each.
    std::shared_ptr<Frame> frames[2];
    // Black is packed once per format: packing every line per grain was a cost of its own.
    std::vector<std::uint8_t> black;
    std::shared_ptr<const void> black_token;
    int black_w = 0;
    int black_h = 0;
    auto black_frame = [&](int w, int h) -> StillFrame {
        if (w != black_w || h != black_h) {
            black.assign(v210_size(w, h), 0);
            fill_v210(black.data(), w, h, kYBlack, kCMid, kCMid);
            black_w = w;
            black_h = h;
            black_token = std::make_shared<int>(0);
        }
        return {black.data(), black_token};
    };
    std::vector<std::uint8_t> key_idle;  // the idle key frame
    std::shared_ptr<const void> key_idle_token;
    int key_idle_y = -1;
    // The v210a alpha plane of sources without alpha, as the idle key says (packed once).
    std::vector<std::uint8_t> a10_idle;
    std::shared_ptr<const void> a10_idle_token;
    int a10_idle_v = -1;
    // The transparent pattern's key (key_min) and alpha plane (0), packed on first use.
    std::vector<std::uint8_t> key_clear, a10_clear;
    std::shared_ptr<const void> key_clear_token, a10_clear_token;
    int key_clear_y = -1;
    std::vector<std::uint8_t> key_buf;   // the key, unless it is rendered into its grain
    std::vector<std::uint8_t> a10_buf;   // the v210a alpha plane, unless rendered into the grain
    // Grain slots of the video and key flows; forgotten whenever the flows are opened again.
    std::unordered_map<const std::uint8_t*, SlotState> fill_slots;
    std::unordered_map<const std::uint8_t*, SlotState> key_slots;
    std::vector<DrawnRect> drawn;
    bool stream_held = false;
    // A warming standby's streamed clips on air (by layer): decoded ahead from a frame they reach
    // later (a seek into a long GOP takes longer than a grain), then shown from there on.
    struct WarmUp {
        const Media* media = nullptr;
        std::int64_t at = -1;     // the output frame the stream should hold `frame` by
        std::int64_t frame = -1;
        std::int64_t lead = 0;    // output frames ahead; doubled when the stream was late
        bool done = false;
    };
    std::unordered_map<int, WarmUp> warmups;
    while (!stop_) {
        OutputConfig cfg;
        SourceDesc src;
        VideoFormat fmt;
        int gen = 0;
        std::string transport;
        bool loop = true;
        bool src_alpha = false;
        {
            std::lock_guard lock(mu_);
            cfg = cfg_;
            src = source_;
            src_alpha = load_override_ ? load_src_.alpha_item : source_.alpha_item;
            fmt = fmt_;
            gen = config_gen_;
            transport = transport_;
            loop = loop_;
        }
        if (gen != applied_gen_) {
            reopen(cfg, fmt);
            fill_slots.clear();  // new writers, new grain mappings
            key_slots.clear();
            applied_gen_ = gen;
            have_last = false;
            {
                std::lock_guard lock(mu_);
                origin_valid_ = false;
                media_gen_++;
                for (auto& [id, e] : layers_) e.load = true;  // loaded for the old format
            }
            reader.close();
            reader_path.clear();
        }
        auto media = published_.load();
        if (!media) media = std::make_shared<const Media>();
        const bool playout_mode = src.type == "playout";
        for (auto& d : decoders_) d->set_format(fmt);
        // A video that streams from its mezzanine; else the stream thread lets go of the old one.
        const bool streaming = !playout_mode && !media->mezz.empty() && media->ready && media->frames > 0 && !media->anim;
        if (!playout_mode) decoder_ = streaming ? decoders_[0]->decoder() : "none";
        if (!streaming && stream_held) decoders_[0]->release();
        stream_held = streaming;
        const Rational gr = fmt.grain_rate();
        mxlRational rr{gr.num, gr.den};
        // The grain to write: `write_ahead_` grains after the current one (PLAYER_WRITE_AHEAD_GRAINS),
        // so it is in the flows before its time even when rendering it takes most of a grain;
        // it is stamped with its own time (when it airs), only rendered earlier.
        const std::uint64_t now = mxlGetCurrentIndex(&rr) + write_ahead_;
        if (have_last && now <= last_index) {
            const auto ns = mxlGetNsUntilIndex(last_index + 1 - write_ahead_, &rr);
            if (ns != MXL_UNDEFINED_INDEX && ns > 0) mxlSleepForNs(std::min<std::uint64_t>(ns, 20000000ull));
            continue;
        }
        const std::uint64_t idx = now;
        // The handover: the grains this process writes. A loaded standby (also an activated one
        // until its first grain) draws the others into nothing, so it is warm when it takes over;
        // a standby before its state, and a process that handed over, draw nothing.
        const std::uint64_t ho_grain = handover_ ? handover_grain(idx, gr, handover_rate_) : idx;
        const bool writing = !handover_ || handover_->writes(ho_grain);
        const bool warming = !writing && handover_->warms();
        if (!writing && !warming) {
            // Handed over: the playout is not ticked; an abort (it writes again) catches up first.
            if (handover_->is_releasing()) {
                std::lock_guard lock(mu_);
                catch_up_ = true;
            }
            warm_streak_ = 0;
            last_index = idx;
            have_last = true;
            continue;
        }
        if (writing) {
            warmups.clear();
            if (have_last && now > last_index + 1) underruns_ += now - last_index - 1;
            if (gpu_deferred_ && flows_open_ && handover_ && handover_->owns_state()) {
                gpu_deferred_ = false;
                open_gpu_copy(fmt);
            }
        }
        // MXL grains are opened and written only by the process that writes this grain.
        const bool flows_out = writing && flows_open_;
        const bool inter = fmt.interlaced();
        const std::uint64_t abs_frame = inter ? idx / 2 : idx;
        std::int64_t media_frame = 0;
        const StreamDecoder::Frame* streamed = nullptr;  // this grain's frame from the decode-ahead
        // field: the grain's field in time (0 first, 1 second); lines: the frame lines it carries
        // (0 top/even, 1 bottom/odd). bff writes the bottom field first.
        int field = inter ? static_cast<int>(idx & 1u) : -1;
        const int lines = inter ? fmt.field_lines(idx) : 0;
        std::int64_t loop_index = 0;
        bool idle = transport == "stop";
        // Playout: what this frame shows (layers, media frames, gains), the media of those layers,
        // their decode-ahead streams, and the next clip to preload.
        PlayoutFrame pf;
        struct Shown {
            std::shared_ptr<const Media> media;
            ClipSpec spec;
            int decoder = -1;
            int id = 0;
        } shown_a, shown_b;
        bool layers_loaded = true;  // every layer the playout counts as loaded is loaded here (a standby's warmth)
        struct Prime {
            int id = 0;
            std::shared_ptr<const Media> media;
            ClipSpec spec;
            int decoder = -1;
            std::int64_t frame = 0;
            bool signal = false;  // tell the playout it is ready once the stream holds the frame
        };
        std::vector<Prime> primes;
        bool decoder_used[2] = {false, false};
        if (playout_mode) {
            std::lock_guard lock(mu_);
            if (catch_up_) {
                // A restored playout ticks the frames since its snapshot one by one: its end
                // actions and transitions run at the frames they ran at in the old process.
                const std::int64_t from = playout_.last_tick();
                const auto to = static_cast<std::int64_t>(abs_frame);
                if (to > from + 1 && to - from < 360000)
                    for (std::int64_t f = from + 1; f < to; ++f) {
                        playout_.tick(f);
                        sync_layers();
                    }
                catch_up_ = false;
            }
            pf = playout_.tick(static_cast<std::int64_t>(abs_frame));
            sync_layers();
            auto streams = [](const LayerMedia& e) { return e.media && e.media->ready && !e.media->mezz.empty() && !e.media->anim && e.media->frames > 0; };
            for (auto& [id, e] : layers_) {
                if (e.decoder >= 0 && streams(e)) decoder_used[e.decoder] = true;
                else e.decoder = -1;
            }
            // In layer order (program, incoming, next): the next clip gets a stream only when one is free.
            std::vector<LayerMedia*> ordered;
            for (auto& [id, e] : layers_) ordered.push_back(&e);
            std::sort(ordered.begin(), ordered.end(), [](const LayerMedia* x, const LayerMedia* y) { return x->order < y->order; });
            for (auto* e : ordered) {
                if (!streams(*e) || e->decoder >= 0) continue;
                for (int d = 0; d < 2; ++d) {
                    if (!decoder_used[d]) {
                        e->decoder = d;
                        decoder_used[d] = true;
                        break;
                    }
                }
            }
            for (auto& [id, e] : layers_) {
                const bool shown = id == pf.a.layer || id == pf.b.layer;
                // A warming standby's clip on air was loaded in the old process (the playout says
                // so): its stream warms up from where it plays (warm_up), not from its preroll.
                if (warming && shown && e.playout_ready && e.media && e.media->ready) e.signalled = true;
                const bool unsignalled = e.media && e.media->ready && !e.signalled;
                if (id == pf.a.layer) shown_a = Shown{e.media, e.spec, e.decoder, id};
                else if (id == pf.b.layer) shown_b = Shown{e.media, e.spec, e.decoder, id};
                if (e.playout_ready && !(e.media && e.media->ready && (e.signalled || shown))) layers_loaded = false;
                if (e.decoder >= 0 && (!shown || unsignalled)) primes.push_back(Prime{id, e.media, e.spec, e.decoder, e.preroll, unsignalled});
            }
            idle = !pf.a.layer && !pf.b.layer;
        } else {
            decoder_used[0] = streaming;
        }
        for (int d = 0; d < 2; ++d)
            if (!decoder_used[d] && decoders_[d]->owner()) decoders_[d]->release();
        {
            std::lock_guard lock(mu_);
            if (!origin_valid_) {
                origin_frame_index_ = static_cast<std::int64_t>(abs_frame);
                play_origin_grain_ = idx;
                origin_valid_ = true;
            }
            const std::int64_t delta = static_cast<std::int64_t>(abs_frame) - origin_frame_index_;
            if (transport == "pause") media_frame = hold_frame_;
            else if (transport == "stop") media_frame = 0;
            else media_frame = origin_media_ + std::max<std::int64_t>(0, delta);
        }
        // A video that is still loading has no length yet (it counted a loop per frame).
        const std::int64_t dur = ((src.type == "video" || media->anim) && media->ready && media->frames > 0) ? media->frames : 0;
        if (dur > 0 && transport == "play") {
            if (loop) {
                loop_index = media_frame / dur;
                media_frame = media_frame % dur;
            } else if (media_frame >= dur) {
                media_frame = dur - 1;
                idle = false;
            }
        }
        const std::int64_t playhead = media_frame;
        std::int64_t item_frames = dur;
        if (src.type == "playlist" && !src.entries.empty()) {
            const auto loc = locate_playlist(src.entries, std::max<std::int64_t>(0, media_frame));
            loop_index = loc.loop_index;
            media_frame = loc.frame_in_item;
            const auto& entry = src.entries[static_cast<std::size_t>(loc.entry)];
            item_frames = std::max<std::int64_t>(1, entry.frames);
            if (media->item_id != entry.item_id) {
                std::lock_guard lock(mu_);
                if (load_src_.item_id != entry.item_id) {
                    load_src_ = src;
                    load_src_.item_id = entry.item_id;
                    load_src_.type = "video";
                    try {
                        const auto item = library_.get(entry.item_id);
                        if (item.type == ItemType::Still) load_src_.type = "still";
                        load_src_.alpha_item = item.type != ItemType::Video;
                    } catch (...) {
                    }
                    load_override_ = true;
                    media_gen_++;
                }
            }
            src.type = media->still ? "still" : (media->ready ? "video" : src.type);
            src.item_id = entry.item_id;
        }
        if (playout_mode) media_frame = pf.a.frame;
        playhead_ = playhead;
        position_ = item_frames > 0 ? media_frame : 0;
        length_ = item_frames;
        if (loop_index != last_loop_index) {
            if (loop_index > last_loop_index) loops_ += static_cast<std::uint64_t>(loop_index - last_loop_index);
            last_loop_index = loop_index;
        }

        const std::size_t full_bytes = v210_size(fmt.width, fmt.height);
        std::shared_ptr<Frame> frame;
        for (auto& f : frames) {
            if (!f || f.use_count() == 1) {
                if (!f) f = std::make_shared<Frame>();
                frame = f;
                break;
            }
        }
        if (!frame) frame = std::make_shared<Frame>();  // both held by thumbnail readers
        std::vector<std::uint8_t>& full = frame->v210;
        if (full.size() != full_bytes) full.assign(full_bytes, 0);
        const bool write_v = master_v_.load();
        const bool write_a = master_a_.load();
        const bool write_d = master_d_.load() && cfg.anc;
        const bool write_k = master_k_.load() && cfg.key_mode == KeyMode::FillKey;
        const bool v210a = cfg.key_mode == KeyMode::V210a;
        const std::size_t a10_bytes = v210a ? alpha10_size(fmt.width, fmt.height) : 0;
        // A progressive grain is rendered straight into the MXL grain (the fill, then the v210a
        // alpha plane), and the fill_key key into the key grain: copying every rendered frame into
        // its grain was most of the writer's time. Interlaced grains are fields cut from `full`.
        GrainTarget video_grain;
        GrainTarget key_grain_target;
        std::uint8_t* fill = full.data();
        if (write_v && flows_out && !inter) {
            video_grain.open(video_, idx, full_bytes + a10_bytes);
            if (video_grain.direct) fill = video_grain.payload;
        }
        // The video flow's GPU copy: this grain's slot, else (starting, growing, failed) the grain
        // is host only. The streams keep NVDEC's frames on the GPU while the copy is filled.
        const auto gpu_flow = gpu_flow_.load();
        gpu::DevPtr gpu_slot = 0;
        const bool gpu_on = gpu_flow && video_grain.direct && gpu_flow->begin(idx, gpu_slot);
        for (auto& d : decoders_) d->set_gpu(gpu_flow && gpu_flow->active());
        // The picture of a grain that is one clip decoded on the GPU: converted into the slot at
        // the commit (nothing of it on the CPU). Only without an overlay: burn-ins are drawn on the CPU.
        const gpu::Frame* gpu_pic = nullptr;
        bool overlay_draws = false;
        {
            OverlayFrame probe;
            probe.burnin = cfg.burnin;
            overlay_draws = OverlayRenderer::draws(probe);
        }
        auto gpu_fits = [&](const gpu::Frame& f) { return f.plan && f.plan->plan.out_w == fmt.width && f.plan->plan.out_h == fmt.height; };
        // A frame on the GPU that the CPU needs (a transition, a burn-in, no GPU copy this grain):
        // converted into a scratch buffer and downloaded. Null when the GPU fails (then black).
        auto gpu_to_host = [&](const gpu::Frame& f, int which) -> const std::uint8_t* {
            std::string err;
            if (!gpu_cpu_stream_) gpu_cpu_stream_ = std::make_unique<gpu::Stream>();
            if (gpu_scratch_.size() != full_bytes) gpu_scratch_ = gpu::DeviceBuffer::allocate(full_bytes, err);
            auto& host = gpu_pics_[which];
            host.resize(full_bytes);
            const bool ok = gpu_scratch_ && gpu_cpu_stream_->ok() &&
                            gpu::convert(f, gpu_scratch_.ptr(), v210_line_stride(fmt.width), *gpu_cpu_stream_, err) &&
                            gpu::download(host.data(), gpu_scratch_.ptr(), full_bytes, *gpu_cpu_stream_, err) && gpu_cpu_stream_->sync(err);
            if (!ok) {
                if (err != gpu_last_error_) log_error("output " + std::to_string(index_) + ": a GPU frame could not be brought to the CPU: " + err);
                gpu_last_error_ = err;
                return nullptr;
            }
            ++gpu_downloads_;
            return host.data();
        };
        // The fill_key key; v210a carries its alpha plane after the fill instead. The idle key
        // frame is packed once.
        const int key_y = cfg.idle_key == IdleKey::Transparent ? cfg.key_min : cfg.key_max;
        std::uint8_t* key = nullptr;
        if (cfg.key_mode == KeyMode::FillKey) {
            if (key_idle.size() != full_bytes || key_idle_y != key_y) {
                key_idle.assign(full_bytes, 0);
                fill_v210(key_idle.data(), fmt.width, fmt.height, key_y, kCMid, kCMid);
                key_idle_y = key_y;
                key_idle_token = std::make_shared<int>(0);
            }
            key_buf.resize(full_bytes);
            key = key_buf.data();
            if (write_k && flows_out && !inter) {
                key_grain_target.open(key_, idx, full_bytes);
                if (key_grain_target.direct) key = key_grain_target.payload;
            }
        }
        std::uint8_t* a10 = nullptr;
        if (v210a) {
            // Patterns, videos and black carry the idle key in the alpha plane too (it was 0).
            const int a10_v = cfg.idle_key == IdleKey::Transparent ? 0 : 1023;
            if (a10_idle.size() != a10_bytes || a10_idle_v != a10_v) {
                a10_idle.assign(a10_bytes, 0);
                fill_alpha10(a10_idle.data(), fmt.width, fmt.height, a10_v);
                a10_idle_v = a10_v;
                a10_idle_token = std::make_shared<int>(0);
            }
            if (video_grain.direct) {
                a10 = video_grain.payload + full_bytes;
            } else {
                a10_buf.resize(a10_bytes);
                a10 = a10_buf.data();
            }
        }
        // What the grain shows under the overlay. A still source (a pattern that does not move, a
        // still image, black) is not copied again into a grain slot that already holds it.
        StillFrame fill_src;
        StillFrame key_src{key_idle.data(), key_idle_token};
        StillFrame a10_src{a10_idle.data(), a10_idle_token};
        bool keyed_still = false;
        bool premultiplied = false;
        std::string item_name;
        auto transparent_key = [&] {
            if (key && (key_clear.size() != full_bytes || key_clear_y != cfg.key_min)) {
                key_clear.assign(full_bytes, 0);
                fill_v210(key_clear.data(), fmt.width, fmt.height, cfg.key_min, kCMid, kCMid);
                key_clear_y = cfg.key_min;
                key_clear_token = std::make_shared<int>(0);
            }
            if (a10 && a10_clear.size() != a10_bytes) {
                a10_clear.assign(a10_bytes, 0);
                a10_clear_token = std::make_shared<int>(0);
            }
            if (key) key_src = StillFrame{key_clear.data(), key_clear_token};
            if (a10) a10_src = StillFrame{a10_clear.data(), a10_clear_token};
        };
        // The frames of a layer: its picture and alpha (the key for fill_key, the alpha plane for
        // v210a; null: the idle key), from RAM, a still, an animation or its stream.
        struct Pic {
            const std::uint8_t* fill = nullptr;  // null: black
            const std::uint8_t* alpha = nullptr;
            bool alpha_item = false;  // an item with alpha (a still or an animation)
            std::shared_ptr<const void> token;  // set for still sources (not copied again into a slot that holds them)
            const StreamDecoder::Frame* streamed = nullptr;
            const gpu::Frame* gpu = nullptr;  // the picture is on the GPU (fill is null)
        };
        auto window = [](const Media& m, const ClipSpec& spec, std::int64_t& lo, std::int64_t& hi) {
            lo = std::clamp<std::int64_t>(spec.in, 0, std::max<std::int64_t>(0, m.frames - 1));
            hi = spec.out > 0 ? std::min(spec.out, m.frames) : m.frames;
            if (hi <= lo) hi = lo + 1;
        };
        // A warming standby's stream of a clip on air: primed at the frame it shows `lead` frames
        // later (at once when it stands still), taken from then on. False while it primes (black).
        auto warm_up = [&](StreamDecoder& dec, const Shown& l, const std::shared_ptr<const Media>& m, std::int64_t f, std::int64_t lo, std::int64_t hi,
                           bool rolling) {
            auto& w = warmups[l.id];
            if (w.media != m.get()) w = WarmUp{m.get(), -1, -1, std::max<std::int64_t>(1, std::llround(fmt.frame_rate.to_double())), false};
            if (w.done) return true;
            const auto abs = static_cast<std::int64_t>(abs_frame);
            const bool loop = l.spec.end == EndAction::Loop;
            if (w.at < 0 || abs > w.at) {
                if (w.at >= 0 && rolling) w.lead = std::min<std::int64_t>(w.lead * 2, 8 * std::llround(fmt.frame_rate.to_double()));
                const std::int64_t ahead = f + (rolling ? w.lead : 0);
                w.at = abs + (rolling ? w.lead : 0);
                w.frame = loop ? lo + (ahead - lo) % std::max<std::int64_t>(1, hi - lo) : std::min(ahead, hi - 1);
            }
            if (abs < w.at || !dec.has(m, f)) {
                dec.prime(m, m->mezz, w.frame, lo, hi, loop);
                return false;
            }
            w.done = true;
            return true;
        };
        // `rolling`: a frame missing from the stream counts as missed (not while the stream primes).
        auto layer_pic = [&](const Shown& l, std::int64_t frame, bool rolling) {
            Pic p;
            const auto& m = l.media;
            p.alpha_item = l.spec.type != "video" || (m && (m->still || m->anim));
            if (!m || !m->ready) return p;
            if (m->still) {
                if (m->still_fill.size() == full_bytes) p.fill = m->still_fill.data();
                if (key && m->still_key.size() == full_bytes) p.alpha = m->still_key.data();
                if (a10 && m->still_a10.size() == a10_bytes) p.alpha = m->still_a10.data();
                p.token = m;
                return p;
            }
            if (m->anim) {
                const std::int64_t k = std::clamp<std::int64_t>(frame, 0, std::max<std::int64_t>(0, m->frames - 1));
                const int n = static_cast<int>(m->anim_durations.size());
                const auto g = static_cast<std::size_t>(animation_frame_at(k, m->frames, m->anim_durations.data(), n));
                if (m->anim_fill && m->anim_fill->data.size() == static_cast<std::size_t>(n) * full_bytes && g < static_cast<std::size_t>(n)) {
                    p.fill = m->anim_fill->data.data() + g * full_bytes;
                    p.token = std::shared_ptr<const void>(m, p.fill);
                }
                const std::size_t alpha_bytes = key ? full_bytes : a10_bytes;
                if (alpha_bytes && m->anim_alpha && m->anim_alpha->data.size() == static_cast<std::size_t>(n) * alpha_bytes && g < static_cast<std::size_t>(n))
                    p.alpha = m->anim_alpha->data.data() + g * alpha_bytes;
                return p;
            }
            if (m->ram && m->clip.frames > 0) {
                const std::int64_t f = std::clamp<std::int64_t>(frame, 0, m->clip.frames - 1);
                const std::size_t off = static_cast<std::size_t>(f) * full_bytes;
                if (off + full_bytes <= m->clip.v210.size()) p.fill = m->clip.v210.data() + off;
                return p;
            }
            if (!m->mezz.empty() && l.decoder >= 0) {
                std::int64_t lo = 0, hi = 1;
                window(*m, l.spec, lo, hi);
                auto& dec = *decoders_[l.decoder];
                if (warming && !warm_up(dec, l, m, std::clamp<std::int64_t>(frame, 0, m->frames - 1), lo, hi, rolling)) return p;
                const auto* sf = dec.take(m, m->mezz, std::clamp<std::int64_t>(frame, 0, m->frames - 1), lo, hi, l.spec.end == EndAction::Loop);
                if (sf && (sf->gpu ? gpu_fits(*sf->gpu) : sf->v210.size() == full_bytes)) {
                    if (sf->gpu) p.gpu = sf->gpu.get();
                    else p.fill = sf->v210.data();
                    p.streamed = sf;
                } else {
                    if (rolling && writing) ++stream_missed_;
                    const auto& sh = dec.shown();
                    if (sh.gpu && gpu_fits(*sh.gpu)) p.gpu = sh.gpu.get();
                    else if (sh.v210.size() == full_bytes) p.fill = sh.v210.data();
                }
            }
            return p;
        };
        Pic pic_a, pic_b;
        if (playout_mode) {
            // The next clip decodes ahead from its in point, so the take cuts to a decoded frame.
            std::vector<int> primed;
            for (const auto& pr : primes) {
                std::int64_t lo = 0, hi = 1;
                window(*pr.media, pr.spec, lo, hi);
                const std::int64_t at = std::clamp<std::int64_t>(pr.frame, lo, hi - 1);
                auto& dec = *decoders_[pr.decoder];
                dec.prime(pr.media, pr.media->mezz, at, lo, hi, pr.spec.end == EndAction::Loop);
                if (pr.signal && dec.has(pr.media, at)) primed.push_back(pr.id);
            }
            if (!primed.empty()) {
                std::lock_guard lock(mu_);
                for (const int id : primed) {
                    auto it = layers_.find(id);
                    if (it == layers_.end() || !it->second.media) continue;
                    it->second.signalled = true;
                    playout_.set_ready(id, it->second.media->frames);
                }
            }
            if (pf.a.layer) pic_a = layer_pic(shown_a, pf.a.frame, pf.a.rolling);
            if (pf.b.layer) pic_b = layer_pic(shown_b, pf.b.frame, pf.b.rolling);
            if (warming) {
                // Warm: each layer on air drawn from its media (a streamed clip from its stream, in
                // time), every other loaded.
                auto drawn_ok = [](const Shown& l, const Pic& p, const LayerView& v) {
                    if (!v.layer) return true;
                    const auto& m = l.media;
                    if (!m || !m->ready) return false;
                    if (!m->mezz.empty() && !m->anim) return p.streamed != nullptr;
                    return p.fill != nullptr || p.gpu != nullptr;
                };
                const bool ok = layers_loaded && drawn_ok(shown_a, pic_a, pf.a) && drawn_ok(shown_b, pic_b, pf.b);
                warm_streak_ = ok ? warm_streak_.load() + 1 : 0;
            }
            // One clip on air, decoded on the GPU, no overlay: converted into the GPU copy's slot.
            // Anything else the CPU makes, with the GPU's frames brought to it.
            if (gpu_on && !idle && !pf.transition && pic_a.gpu && !pic_a.token && !pic_a.alpha && !overlay_draws) {
                gpu_pic = pic_a.gpu;
            } else {
                if (pic_a.gpu) pic_a.fill = gpu_to_host(*pic_a.gpu, 0);
                if (pic_b.gpu) pic_b.fill = gpu_to_host(*pic_b.gpu, 1);
            }
            if (shown_a.media) item_name = shown_a.media->name;
            else if (pf.a.layer) item_name = shown_a.spec.name;
            ahead_ = shown_a.decoder >= 0 ? decoders_[shown_a.decoder]->ahead() : 0;
            decoder_ = shown_a.decoder >= 0 && shown_a.media && !shown_a.media->mezz.empty() ? decoders_[shown_a.decoder]->decoder() : "none";
        }
        if (playout_mode && idle) {
            fill_src = black_frame(fmt.width, fmt.height);
        } else if (playout_mode && !pf.transition) {
            // One clip on air.
            if (gpu_pic) {
                // Converted on the GPU at the commit.
            } else if (!pic_a.fill) {
                fill_src = black_frame(fmt.width, fmt.height);
                // An item with alpha that is loading is transparent: a keyer must not show black.
                if (pic_a.alpha_item) transparent_key();
            } else if (pic_a.token) {
                keyed_still = true;
                fill_src = StillFrame{pic_a.fill, pic_a.token};
                if (pic_a.alpha) (key ? key_src : a10_src) = StillFrame{pic_a.alpha, pic_a.token};
                premultiplied = shown_a.media && shown_a.media->premultiplied;
            } else {
                std::memcpy(fill, pic_a.fill, full_bytes);
                if (pic_a.alpha && key) std::memcpy(key, pic_a.alpha, full_bytes), key_src = StillFrame{};
                if (pic_a.alpha && a10) std::memcpy(a10, pic_a.alpha, a10_bytes), a10_src = StillFrame{};
                keyed_still = pic_a.alpha_item;
                premultiplied = shown_a.media && shown_a.media->premultiplied;
            }
        } else if (playout_mode) {
            // A transition: both clips (or one and black) blended into the grain, the key or alpha too.
            mix_v210(fill, pic_a.fill, pic_b.fill, full_bytes, pf.a_gain, pf.b_gain);
            const int idle_y = cfg.idle_key == IdleKey::Transparent ? cfg.key_min : cfg.key_max;
            const int idle_a = cfg.idle_key == IdleKey::Transparent ? 0 : 1023;
            auto alpha_of = [&](const Pic& p, bool present, const std::uint8_t* idle_plane) -> const std::uint8_t* {
                if (!present) return nullptr;
                if (p.alpha) return p.alpha;
                return idle_plane;
            };
            if (key) {
                mix_v210(key, alpha_of(pic_a, pf.a.layer != 0, key_idle.data()), alpha_of(pic_b, pf.b.layer != 0, key_idle.data()), full_bytes, pf.a_gain,
                         pf.b_gain, idle_y, kCMid);
                key_src = StillFrame{};
            }
            if (a10) {
                mix_a10(a10, alpha_of(pic_a, pf.a.layer != 0, a10_idle.data()), alpha_of(pic_b, pf.b.layer != 0, a10_idle.data()), a10_bytes, pf.a_gain,
                        pf.b_gain, idle_a);
                a10_src = StillFrame{};
            }
            keyed_still = pic_a.alpha_item || pic_b.alpha_item;
        } else if (idle || src.type == "pattern" || !media->ready) {
            if (!idle && src.type == "pattern") {
                PatternRequest req;
                req.format = fmt;
                req.pattern = parse_video_pattern(src.pattern);
                req.pluge = src.pluge;
                req.frame_index = static_cast<std::uint64_t>(std::max<std::int64_t>(0, media_frame));
                // Each field of an interlaced grain is sampled at its own time: moving patterns
                // advance between the first and the second field.
                req.field = field;
                req.flash = (src.sync_beep || src.pattern == "av_sync") && is_sync_frame(req.frame_index, fmt.frame_rate);
                // A moving pattern is rendered per grain. Any other is the loader's frame; until the
                // loader has it (a few ms after a switch) the last pattern stays, or black.
                if (pattern_moves(req.pattern)) {
                    render_pattern(req, fill);
                } else {
                    const bool same = media->pattern == src.pattern && media->pattern_pluge == src.pluge && media->format == fmt.name;
                    const auto& pf = media->pattern_v210[same && req.flash && !media->pattern_v210[1].empty() ? 1 : 0];
                    if (pf.size() == full_bytes) fill_src = StillFrame{pf.data(), std::shared_ptr<const void>(media, pf.data())};
                    else fill_src = black_frame(fmt.width, fmt.height);
                }
                // Black at alpha 0, whatever the idle key: only the burn-ins are keyed.
                if (req.pattern == VideoPattern::Transparent) transparent_key();
            } else {
                fill_src = black_frame(fmt.width, fmt.height);
                // An item with alpha (a still, an animation) that is loading, converting or was
                // refused is transparent, not the idle key: a keyer must not show a black frame.
                // Stop keeps the idle key.
                if (!idle && src_alpha) transparent_key();
                // Not ready yet means the loader is still decoding. Keep black on time;
                // that wait is not an underrun.
            }
        } else if (media->still) {
            keyed_still = true;
            fill_src = media->still_fill.size() == full_bytes ? StillFrame{media->still_fill.data(), media} : black_frame(fmt.width, fmt.height);
            if (media->still_key.size() == full_bytes) key_src = StillFrame{media->still_key.data(), media};
            if (media->still_a10.size() == a10_bytes) a10_src = StillFrame{media->still_a10.data(), media};
            premultiplied = media->premultiplied;
            item_name = media->name;
        } else if (media->anim) {
            // An animated GIF or APNG as a clip: its frame for this output frame, from RAM. The
            // token is the frame's own address, so a grain slot that still holds it is not copied.
            keyed_still = true;
            const std::int64_t k = std::clamp<std::int64_t>(media_frame, 0, std::max<std::int64_t>(0, media->frames - 1));
            const int n = static_cast<int>(media->anim_durations.size());
            const auto g = static_cast<std::size_t>(animation_frame_at(k, media->frames, media->anim_durations.data(), n));
            const auto& anim_fill = media->anim_fill->data;
            if (anim_fill.size() == static_cast<std::size_t>(n) * full_bytes && g < static_cast<std::size_t>(n)) {
                const std::uint8_t* p = anim_fill.data() + g * full_bytes;
                fill_src = StillFrame{p, std::shared_ptr<const void>(media, p)};
            } else {
                fill_src = black_frame(fmt.width, fmt.height);
            }
            // Media loaded for another key mode (until the loader has reloaded it) has another size.
            const std::size_t alpha_bytes = key ? full_bytes : a10_bytes;
            if (alpha_bytes && media->anim_alpha && media->anim_alpha->data.size() == static_cast<std::size_t>(n) * alpha_bytes &&
                g < static_cast<std::size_t>(n)) {
                const std::uint8_t* p = media->anim_alpha->data.data() + g * alpha_bytes;
                (key ? key_src : a10_src) = StillFrame{p, std::shared_ptr<const void>(media, p)};
            }
            premultiplied = media->premultiplied;
            item_name = media->name;
        } else if (media->ram && media->clip.frames > 0) {
            const std::int64_t f = std::clamp<std::int64_t>(media_frame, 0, media->clip.frames - 1);
            const std::size_t off = static_cast<std::size_t>(f) * full_bytes;
            if (off + full_bytes <= media->clip.v210.size()) std::memcpy(fill, media->clip.v210.data() + off, full_bytes);
            else fill_src = black_frame(fmt.width, fmt.height);
            item_name = media->name;
        } else if (streaming) {
            // Streams from the mezzanine: the decoded frame, else (decode behind) the last one shown.
            auto& dec = *decoders_[0];
            streamed = dec.take(media, media->mezz, std::clamp<std::int64_t>(media_frame, 0, media->frames - 1), 0, media->frames, loop);
            ahead_ = dec.ahead();
            const StreamDecoder::Frame* f = streamed;
            if (!(f && (f->gpu ? gpu_fits(*f->gpu) : f->v210.size() == full_bytes))) {
                streamed = nullptr;
                if (writing) ++stream_missed_;
                f = &dec.shown();
            }
            if (f->gpu && gpu_fits(*f->gpu) && gpu_on && !overlay_draws) {
                gpu_pic = f->gpu.get();  // converted into the GPU copy's slot at the commit
            } else if (f->gpu && gpu_fits(*f->gpu)) {
                if (const auto* h = gpu_to_host(*f->gpu, 0)) std::memcpy(fill, h, full_bytes);
                else fill_src = black_frame(fmt.width, fmt.height);
            } else if (f->v210.size() == full_bytes) {
                std::memcpy(fill, f->v210.data(), full_bytes);
            } else {
                fill_src = black_frame(fmt.width, fmt.height);
            }
            item_name = media->name;
        } else {
            fill_src = black_frame(fmt.width, fmt.height);
        }
        if (warming && !playout_mode) {
            // A test source: its media loaded (a streamed video in time).
            const bool ok = idle || src.type == "pattern" || (media->ready && (!streaming || streamed));
            warm_streak_ = ok ? warm_streak_.load() + 1 : 0;
        }
        const int channels = cfg.audio_channels;
        const std::uint32_t count = samples_in_grain(idx, gr);
        const std::uint64_t sample_index = samples_until_grain(idx, gr);
        std::vector<float> planar(static_cast<std::size_t>(channels) * count, 0.f);
        const bool silence = idle || (transport == "pause" && cfg.pause_audio == PauseAudio::Silence) ||
                             (src.type == "still" && src.audio == "silence");
        // The clip's level and audio map (Library: gain_db, audio_map): a change of the level ramps
        // across one grain, a change of the map crossfades across it, so neither clicks.
        const auto gains = gains_.load();
        struct Sound {
            float l0 = 1, l1 = 1;
            const std::vector<LinearPoint>* map = nullptr;
            std::vector<LinearPoint> from;  // the map before, when it changed in this grain
            bool changed = false;
        };
        static const std::vector<LinearPoint> kNoMap;
        auto sound_of = [&](const std::string& item) {
            const auto found = gains->find(item);
            Sound snd;
            snd.l1 = found == gains->end() ? 1.f : found->second.gain;
            snd.map = found == gains->end() ? &kNoMap : &found->second.map;
            auto [at, fresh] = applied_gain.try_emplace(item, snd.l1);
            snd.l0 = at->second;
            at->second = snd.l1;
            auto [am, mfresh] = applied_map.try_emplace(item, *snd.map);
            if (!(am->second == *snd.map)) {
                snd.from = std::move(am->second);
                snd.changed = true;
                am->second = *snd.map;
            }
            return snd;
        };
        if (applied_gain.size() > 64) applied_gain.clear();
        if (applied_map.size() > 64) applied_map.clear();
        auto along = [&](std::uint32_t i) { return (static_cast<float>(i) + 0.5f) / static_cast<float>(count); };
        // A clip's samples into `planar` through its map, times `gain(i)` and its level.
        auto mix = [&](const Sound& snd, int sch, auto sample, auto gain) {
            auto level = [&](std::uint32_t i) { return gain(i) * (snd.l0 + (snd.l1 - snd.l0) * along(i)); };
            if (!snd.changed) {
                mix_mapped(planar.data(), channels, count, sch, *snd.map, sample, level);
                return;
            }
            mix_mapped(planar.data(), channels, count, sch, snd.from, sample, [&](std::uint32_t i) { return level(i) * (1 - along(i)); });
            mix_mapped(planar.data(), channels, count, sch, *snd.map, sample, [&](std::uint32_t i) { return level(i) * along(i); });
        };
        if (playout_mode) {
            // Each rolling clip's sound times its gain, ramped across the grain (a mix has no steps).
            // Paused, parked, held and ended clips are silent.
            auto add = [&](const Shown& l, const Pic& p, const LayerView& v, double g0, double g1) {
                const auto& m = l.media;
                if (!m || !m->ready || !v.rolling || (g0 <= 0 && g1 <= 0)) return;
                const auto snd = sound_of(m->item_id);
                auto gain = [&](std::uint32_t i) { return static_cast<float>(g0 + (g1 - g0) * along(i)); };
                if (m->ram && m->clip.channels > 0 && m->clip.audio_samples > 0) {
                    std::uint64_t offset = samples_until_grain(static_cast<std::uint64_t>(std::max<std::int64_t>(0, v.frame)), fmt.frame_rate);
                    if (field == 1) offset += samples_in_grain(abs_frame * 2, gr);
                    const int sch = m->clip.channels;
                    mix(snd, sch, [&](std::uint32_t i) { return &m->clip.audio[((offset + i) % m->clip.audio_samples) * static_cast<std::uint64_t>(sch)]; }, gain);
                } else if (p.streamed && p.streamed->channels > 0) {
                    std::uint32_t offset = 0;
                    if (field == 1) offset = samples_in_grain(abs_frame * 2, gr);
                    const int sch = p.streamed->channels;
                    const auto have = static_cast<std::uint32_t>(p.streamed->audio.size() / static_cast<std::size_t>(sch));
                    const float* audio = p.streamed->audio.data();
                    mix(snd, sch, [&](std::uint32_t i) { return offset + i < have ? audio + static_cast<std::size_t>(offset + i) * static_cast<std::size_t>(sch) : nullptr; }, gain);
                }
            };
            add(shown_a, pic_a, pf.a, pf.a_gain0, pf.a_gain1);
            add(shown_b, pic_b, pf.b, pf.b_gain0, pf.b_gain1);
        } else if (!silence && (src.type == "pattern" || transport == "pause")) {
            const bool flash = (src.sync_beep || src.pattern == "av_sync") && is_sync_frame(abs_frame, fmt.frame_rate) && field <= 0;
            render_audio(program_for(src, channels), sample_index, static_cast<int>(count), flash, planar.data());
        } else if (!silence && media->ram && media->clip.channels > 0 && media->clip.audio_samples > 0) {
            const Rational fr = fmt.frame_rate;
            const std::uint64_t base = samples_until_grain(static_cast<std::uint64_t>(std::max<std::int64_t>(0, media_frame)), fr);
            std::uint64_t offset = base;
            if (field == 1) offset += samples_in_grain(abs_frame * 2, gr);
            const int sch = media->clip.channels;
            mix(sound_of(media->item_id), sch, [&](std::uint32_t i) { return &media->clip.audio[((offset + i) % media->clip.audio_samples) * static_cast<std::uint64_t>(sch)]; },
                [](std::uint32_t) { return 1.f; });
        } else if (!silence && streamed && streamed->channels > 0) {
            // The streamed frame's samples (the second field takes the frame's second part).
            std::uint32_t offset = 0;
            if (field == 1) offset = samples_in_grain(abs_frame * 2, gr);
            const int sch = streamed->channels;
            const auto have = static_cast<std::uint32_t>(streamed->audio.size() / static_cast<std::size_t>(sch));
            const float* audio = streamed->audio.data();
            mix(sound_of(media->item_id), sch, [&](std::uint32_t i) { return offset + i < have ? audio + static_cast<std::size_t>(offset + i) * static_cast<std::size_t>(sch) : nullptr; },
                [](std::uint32_t) { return 1.f; });
        } else if (!silence && src.type == "still") {
            render_audio(program_for(src, channels), sample_index, static_cast<int>(count), false, planar.data());
        }
        // Written now, before the picture is placed, overlaid, converted and committed: the audio's
        // samples [t, t + grain) are then in the flow a moment after t, not after all the video work
        // (readers such as the audio mixer wait that much less, 2.2.1).
        bool audio_late = false;
        if (write_a && flows_out) {
            if (!audio_.write_audio(sample_index, planar.data(), channels, static_cast<int>(count))) audio_late = true;
        }
        SlotState* fill_slot = video_grain.direct ? &fill_slots[fill] : nullptr;
        SlotState* key_slot = key_grain_target.direct ? &key_slots[key] : nullptr;
        place_still(fill, full_bytes, fmt.width, fmt.height, fill_src, fill_slot ? &fill_slot->fill : nullptr);
        if (a10) place_alpha(a10, a10_bytes, fmt.width, fmt.height, a10_src, fill_slot ? &fill_slot->alpha : nullptr);
        if (key) place_still(key, full_bytes, fmt.width, fmt.height, key_src, key_slot ? &key_slot->fill : nullptr);

        PlaceholderVars vars;
        vars.label = cfg.label;
        vars.host = hostname();
        vars.item = item_name.empty() ? video_pattern_name(parse_video_pattern(src.pattern)) : item_name;
        vars.loop = std::to_string(loop_index);
        vars.frame = std::to_string(abs_frame);
        vars.utc = clock_string(false);
        vars.local = clock_string(true);
        vars.flow = ids_.video_flow.str().substr(0, 8);
        vars.tai = std::to_string(index_to_timestamp_ns(idx, gr));
        TimecodeQuery tq;
        tq.source = cfg.tc_source;
        tq.drop_frame = cfg.drop_frame;
        tq.free_start_frame = cfg.free_start_frame;
        tq.since_start_frame = std::max<std::int64_t>(0, media_frame);
        tq.media_frame = std::max<std::int64_t>(0, media_frame);
        tq.media_start_frame = parse_tc_frames(media->tc_start, timecode_fps(fmt.frame_rate));
        std::tm tm{};
        const std::time_t wall = std::time(nullptr);
        localtime_r(&wall, &tm);
        tq.tz_offset_seconds = static_cast<int>(tm.tm_gmtoff);
        const Timecode tc = timecode_for_grain(idx, fmt, tq);
        vars.timecode = tc.format();

        OverlayFrame of;
        of.format = fmt;
        of.burnin = cfg.burnin;
        of.vars = vars;
        of.keyed_still = keyed_still;
        of.premultiplied = premultiplied;
        of.grain_index = idx;
        for (int i = 0; i < std::min(2, static_cast<int>(cfg.burnin.boxes.size())); ++i) {
            const auto& box = cfg.burnin.boxes[static_cast<std::size_t>(i)];
            if (!box.enabled || box.content == "builtin" || box.content.empty()) continue;
            if (sprites_[i].id != box.content) {
                sprites_[i] = {};
                sprites_[i].id = box.content;
                try {
                    const auto dir = fs::path(library_.item_dir(box.content));
                    std::ifstream in(dir / "sprite.json");
                    nlohmann::json meta;
                    in >> meta;
                    sprites_[i].w = meta.value("w", 0);
                    sprites_[i].h = meta.value("h", 0);
                    for (const auto& fr : meta.value("frames", nlohmann::json::array())) {
                        std::ifstream f(dir / "sprite" / fr.value("file", ""), std::ios::binary);
                        std::vector<std::uint8_t> px(std::istreambuf_iterator<char>(f), {});
                        // A frame of another size (a file cut short) is skipped, not read past.
                        if (px.size() != static_cast<std::size_t>(sprites_[i].w) * sprites_[i].h * 4) continue;
                        sprites_[i].frames.push_back(std::move(px));
                        sprites_[i].durations.push_back(fr.value("duration", 0.1));
                    }
                } catch (...) {
                    sprites_[i].frames.clear();
                }
            }
            if (!sprites_[i].frames.empty()) {
                double total = 0;
                const double t = static_cast<double>(index_to_timestamp_ns(idx, gr)) / 1e9;
                const int fi = sprite_frame_at_time(t, sprites_[i].durations.data(), static_cast<int>(sprites_[i].durations.size()), total);
                of.sprites[i].rgba = sprites_[i].frames[static_cast<std::size_t>(fi)].data();
                of.sprites[i].w = sprites_[i].w;
                of.sprites[i].h = sprites_[i].h;
            }
        }
        // Every burn-in also goes into the alpha (v210a) or the key (fill_key), with its opacity.
        AlphaTarget alpha;
        if (a10) alpha = {AlphaTarget::Kind::A10, a10, cfg.key_min, cfg.key_max};
        else if (key) alpha = {AlphaTarget::Kind::Key, key, cfg.key_min, cfg.key_max};
        drawn.clear();
        overlay.apply(fill, alpha, of, &drawn);
        if (fill_slot) fill_slot->fill.rects = drawn;
        if (fill_slot && a10) fill_slot->alpha.rects = drawn;
        if (key_slot) key_slot->fill.rects = drawn;

        // A thumbnail frame is published every 5th grain; rendered in place, it is copied out
        // of the grain only when thumbnail() asked for one.
        const bool publish_thumb = (idx % 5) == 0 && (!video_grain.direct || thumb_wanted_.exchange(false));
        if (publish_thumb && video_grain.direct && !gpu_pic) std::memcpy(full.data(), fill, full_bytes);

        bool late = false;
        if (gpu_on) {
            // The GPU copy's slot: the clip's frame converted on the GPU, or what the CPU made
            // uploaded; committed once the GPU finished. The host grain then carries the picture
            // when it was made on the CPU, or when someone reads the host grains (a download of
            // the slot), else it is committed without payload, flagged invalid.
            auto& st = gpu_flow->stream();
            std::string gerr;
            auto pin = [&](std::uint8_t* p, std::size_t n) {
                if (!gpu_pinned_.count(p)) gpu_pinned_[p] = gpu::host_register(p, (n + 4095) & ~std::size_t{4095});
            };
            bool host = true;
            bool ok;
            pin(video_grain.payload, video_grain.size);
            if (gpu_pic) {
                host = gpu_flow->host_wanted();
                ok = gpu::convert(*gpu_pic, gpu_slot, v210_line_stride(fmt.width), st, gerr);
                if (ok && a10) ok = gpu::upload(gpu_slot + full_bytes, a10, a10_bytes, st, gerr);
                if (ok && host) ok = gpu::download(video_grain.payload, gpu_slot, full_bytes, st, gerr);
                if (ok && publish_thumb) ok = gpu::download(full.data(), gpu_slot, full_bytes, st, gerr);
            } else {
                ok = gpu::upload(gpu_slot, video_grain.payload, full_bytes + a10_bytes, st, gerr);
            }
            if (ok) ok = st.sync(gerr);
            if (ok) {
                gpu_flow->commit(idx, gpu_pic != nullptr, host);
            } else {
                gpu_flow->abort(gerr);
                if (gpu_pic) {
                    // The picture was on the GPU only: black in the host grain, this once.
                    fill_v210_black(video_grain.payload, fmt.width, fmt.height);
                    if (publish_thumb) std::memcpy(full.data(), video_grain.payload, full_bytes);
                    host = true;
                }
            }
            late = !video_grain.commit_as_is(!host);
        } else if (video_grain.opened()) {
            late = !video_grain.commit(full.data(), full_bytes, a10, a10_bytes);
        } else if (write_v && flows_out && !inter && !v210a) {
            late = !video_.write_video(idx, full.data(), full_bytes); // the grain did not open: fails the same way
        } else if (write_v && flows_out) {
            // An interlaced grain is one field cut from the frame.
            std::vector<std::uint8_t> grain;
            if (inter) {
                grain.resize(v210_size(fmt.width, fmt.field_height()));
                extract_v210_field(full.data(), fmt.width, fmt.height, lines, grain.data());
            } else {
                grain.assign(full.begin(), full.end());
            }
            if (v210a) {
                const int gh = inter ? fmt.field_height() : fmt.height;
                const std::size_t asz = alpha10_size(fmt.width, gh);
                std::vector<std::uint8_t> apart(asz);
                if (inter) {
                    const std::uint32_t stride = alpha10_line_stride(fmt.width);
                    int o = 0;
                    for (int y = lines; y < fmt.height; y += 2) {
                        if (static_cast<std::size_t>(y + 1) * stride <= a10_bytes)
                            std::memcpy(apart.data() + static_cast<std::size_t>(o) * stride, a10 + static_cast<std::size_t>(y) * stride, stride);
                        ++o;
                    }
                } else if (a10_bytes >= asz) {
                    std::memcpy(apart.data(), a10, asz);
                }
                grain.insert(grain.end(), apart.begin(), apart.end());
            }
            late = !video_.write_video(idx, grain.data(), grain.size());
        }
        if (key_grain_target.opened()) {
            key_grain_target.commit(key_buf.data(), full_bytes);
        } else if (write_k && flows_out && !inter) {
            key_.write_video(idx, key, full_bytes);
        } else if (write_k && flows_out) {
            std::vector<std::uint8_t> field_key(v210_size(fmt.width, fmt.field_height()));
            extract_v210_field(key, fmt.width, fmt.height, lines, field_key.data());
            key_.write_video(idx, field_key.data(), field_key.size());
        }

        if (audio_late) late = true;
        if (write_d && flows_out) {
            // Same index as the video grain: at an interlaced format each field has its own ANC grain.
            auto grain_anc = encode_anc_grain(anc_packet_for_grain(idx, fmt, tc, cfg.atc));
            data_.write_data(idx, grain_anc.data(), grain_anc.size());
        }
        if (writing) {
            if (late) underruns_++;
            grains_++;
            if (handover_) handover_->wrote(ho_grain);
        }
        last_index = idx;
        have_last = true;
        if (publish_thumb) {
            frame->width = fmt.width;
            frame->height = fmt.height;
            frame->index = idx;
            thumb_frame_.store(frame);
        }
        {
            std::lock_guard lock(meter_mu_);
            meters_.assign(static_cast<std::size_t>(channels), 0.f);
            for (int c = 0; c < channels; ++c) {
                float peak = 0;
                const float* p = planar.data() + static_cast<std::size_t>(c) * count;
                for (std::uint32_t i = 0; i < count; ++i) peak = std::max(peak, std::fabs(p[i]));
                meters_[static_cast<std::size_t>(c)] = peak;
            }
        }
    }
    gpu_flow_.store(nullptr);
    unpin_payloads();
    if (flows_open_) {
        video_.close(mxl_);
        audio_.close(mxl_);
        data_.close(mxl_);
        key_.close(mxl_);
        flows_open_ = false;
    }
}

nlohmann::json Output::status() const {
    std::lock_guard lock(mu_);
    auto media = published_.load();
    if (!media) media = std::make_shared<const Media>();
    const double fps = fmt_.frame_rate.to_double();
    // Frame within the current item (a video, or a playlist's entry) and the item's length.
    const std::int64_t length = length_.load();
    const std::int64_t position = std::clamp<std::int64_t>(position_.load(), 0, std::max<std::int64_t>(0, length - 1));
    double progress = 0;
    double remain = 0;
    if (length > 1 && fps > 0) {
        progress = static_cast<double>(position) / static_cast<double>(length);
        remain = static_cast<double>(length - position) / fps;
    }
    nlohmann::json j{{"index", index_},
                          {"label", cfg_.label},
                          {"format", fmt_.name},
                          {"audio_channels", cfg_.audio_channels},
                          {"transport", transport_},
                          {"loop", loop_},
                          {"source", source_to_json(source_)},
                          {"burnin", burnin_to_json(cfg_.burnin)},
                          {"key_mode", key_mode_name(cfg_.key_mode)},
                          {"master_video", master_v_.load()},
                          {"master_audio", master_a_.load()},
                          {"master_data", master_d_.load()},
                          {"master_key", master_k_.load()},
                          {"anc", cfg_.anc},
                          {"tc_source", tc_source_name(cfg_.tc_source)},
                          {"drop_frame", cfg_.drop_frame},
                          {"atc", atc_kind_name(cfg_.atc)},
                          {"video_flow_id", ids_.video_flow.str()},
                          {"audio_flow_id", ids_.audio_flow.str()},
                          {"data_flow_id", ids_.data_flow.str()},
                          {"key_flow_id", ids_.key_flow.str()},
                          {"video_sender_id", ids_.video_sender.str()},
                          {"audio_sender_id", ids_.audio_sender.str()},
                          {"data_sender_id", ids_.data_sender.str()},
                          {"key_sender_id", ids_.key_sender.str()},
                          {"grains", grains_.load()},
                          {"underruns", underruns_.load()},
                          {"loops", loops_.load()},
                          {"decode_ahead", ahead_.load()},
                          {"decoder", decoder_.load()},
                          {"gpu_flow", gpu_flow_status()},
                          {"stream_missed", stream_missed_.load()},
                          {"ram_bytes", ram_bytes_.load()},
                          {"progress", progress},
                          {"remaining_s", remain},
                          {"position", length > 1 ? position : 0},
                          {"frames", length > 1 ? length : 0},
                          {"pause_audio", cfg_.pause_audio == PauseAudio::HoldTone ? "hold_tone" : "silence"},
                          {"idle_key", cfg_.idle_key == IdleKey::Transparent ? "transparent" : "opaque"},
                          {"media_ready", media->ready},
                          {"media_error", media->error},
                          {"item", media->name}};
    if (source_.type == "playout") {
        auto po = playout_.status(frame_now(), fps);
        const auto& prog = po["program"];
        const std::string state = po.value("state", "idle");
        j["transport"] = (state == "playing" || state == "transition" || state == "fading") ? "play" : state == "idle" ? "stop" : "pause";
        const bool has = prog.is_object();
        const std::int64_t frames = has ? prog.value("frames", std::int64_t{0}) : 0;
        const std::int64_t pos = has ? prog.value("position", std::int64_t{0}) : 0;
        j["position"] = frames > 1 ? std::min(pos, frames - 1) : 0;
        j["frames"] = frames > 1 ? frames : 0;
        j["progress"] = frames > 1 ? static_cast<double>(std::min(pos, frames)) / static_cast<double>(frames) : 0.0;
        j["remaining_s"] = has ? prog.value("remaining_s", 0.0) : 0.0;
        j["item"] = has ? prog.value("name", "") : "";
        j["loop"] = has && prog.value("end", "") == "loop";
        // The program's media (not the test player's single source).
        for (const auto& [id, e] : layers_) {
            if (has && id == prog.value("layer", 0)) {
                j["media_ready"] = e.media && e.media->ready;
                j["media_error"] = e.media ? e.media->error : "";
            }
        }
        po["cue_mode"] = cue_mode_name(playout_.cue_mode());
        po["auto_take"] = playout_.auto_take();
        j["playout"] = std::move(po);
    }
    return j;
}

nlohmann::json Output::ids_json() const { return status(); }

void Output::command(const std::string& action) {
    std::function<void()> cb;
    {
        std::lock_guard lock(mu_);
        if (source_.type == "playout") {
            // The test player's transport on a playout output: play rolls (or takes the next clip),
            // pause holds, stop goes to black, restart plays from the in point, step moves one frame.
            const std::int64_t now = command_frame();
            if (action == "play" || action == "take") {
                if (action == "take" || !playout_.resume(now)) playout_.take(now);
            } else if (action == "pause") {
                playout_.pause(now);
            } else if (action == "stop") {
                playout_.stop(now);
            } else if (action == "restart") {
                playout_.seek(now, 0);
                playout_.resume(now);
            } else if (action == "step") {
                const auto st = playout_.status(now, fmt_.frame_rate.to_double());
                const std::int64_t pos = st["program"].is_object() ? st["program"].value("position", 0) : 0;
                playout_.pause(now);
                playout_.seek(now, pos + 1);
            }
            sync_layers();
            cb = on_change;
        } else if (action == "play") {
            transport_ = "play";
            origin_valid_ = false;
            origin_media_ = hold_frame_;
        } else if (action == "pause") {
            // Hold the frame on air (it used to show the last seek or step point).
            if (transport_ == "play") hold_frame_ = playhead_.load();
            transport_ = "pause";
        } else if (action == "stop") {
            transport_ = "stop";
            hold_frame_ = 0;
            origin_media_ = 0;
            origin_valid_ = false;
        } else if (action == "restart") {
            transport_ = "play";
            origin_media_ = 0;
            hold_frame_ = 0;
            origin_valid_ = false;
        } else if (action == "step") {
            if (transport_ == "play") hold_frame_ = playhead_.load();
            transport_ = "pause";
            hold_frame_++;
        }
        cb = on_change;
    }
    if (cb) cb();
}

void Output::library_changed() {
    refresh_gains();  // before mu_: the library is never asked under it
    std::lock_guard lock(mu_);
    const auto media = published_.load();
    const SourceDesc& src = load_override_ ? load_src_ : source_;
    // Only an output still waiting for its item: one that plays loaded media keeps it.
    if ((src.type == "video" || src.type == "still") && !src.item_id.empty() && (!media || !media->ready)) media_gen_++;
    for (auto& [id, e] : layers_)
        if (!e.media || !e.media->ready) e.load = true;
}

void Output::set_source(const SourceDesc& src) {
    std::function<void()> cb;
    bool alpha_item = false;
    if ((src.type == "video" || src.type == "still") && !src.item_id.empty()) {
        try {
            alpha_item = library_.get(src.item_id).type != ItemType::Video;
        } catch (...) {
        }
    }
    {
        std::lock_guard lock(mu_);
        source_ = src;
        source_.alpha_item = alpha_item;
        if (src.pattern == "av_sync") source_.sync_beep = true;
        origin_valid_ = false;
        origin_media_ = 0;
        hold_frame_ = 0;
        load_override_ = false;
        // Reload the picture without recreating MXL flows.
        media_gen_++;
        cb = on_change;
    }
    if (cb) cb();
}

void Output::set_burnin(const BurnInConfig& b) {
    std::function<void()> cb;
    {
        std::lock_guard lock(mu_);
        cfg_.burnin = b;
        if (cfg_.burnin.texts.size() > 8) cfg_.burnin.texts.resize(8);
        if (cfg_.burnin.boxes.size() > 2) cfg_.burnin.boxes.resize(2);
        cb = on_change;
    }
    if (cb) cb();
}

void Output::patch(const nlohmann::json& body) {
    std::function<void()> cb;
    {
    std::lock_guard lock(mu_);
    bool reopen = false;
    if (body.contains("label")) {
        cfg_.label = body.at("label").get<std::string>();
        reopen = true;
    }
    if (body.contains("format")) {
        cfg_.format = body.at("format").get<std::string>();
        auto f = parse_format(cfg_.format);
        if (!f) throw Error("invalid format");
        fmt_ = *f;
        reopen = true;
    }
    if (body.contains("audio_channels")) {
        cfg_.audio_channels = body.at("audio_channels").get<int>();
        reopen = true;
    }
    if (body.contains("key_mode")) {
        cfg_.key_mode = parse_key_mode(body.at("key_mode").get<std::string>());
        reopen = true;
    }
    if (body.contains("anc")) {
        cfg_.anc = body.at("anc").get<bool>();
        reopen = true;
    }
    if (body.contains("tc_source")) cfg_.tc_source = parse_tc_source(body.at("tc_source").get<std::string>());
    if (body.contains("drop_frame")) cfg_.drop_frame = body.at("drop_frame").get<bool>();
    if (body.contains("atc")) cfg_.atc = parse_atc_kind(body.at("atc").get<std::string>());
    if (body.contains("loop")) loop_ = cfg_.loop = body.at("loop").get<bool>();
    if (body.contains("pause_audio")) {
        const auto s = body.at("pause_audio").get<std::string>();
        cfg_.pause_audio = (s == "hold" || s == "hold_tone") ? PauseAudio::HoldTone : PauseAudio::Silence;
    }
    if (body.contains("idle_key")) cfg_.idle_key = body.at("idle_key").get<std::string>() == "transparent" ? IdleKey::Transparent : IdleKey::Opaque;
    if (body.contains("burnin")) cfg_.burnin = burnin_from_json(body.at("burnin"));
    // IS-05 master_enable of this output's senders, as PATCH .../staged on NMOS_PORT sets it.
    if (body.contains("master_video")) master_v_ = body.at("master_video").get<bool>();
    if (body.contains("master_audio")) master_a_ = body.at("master_audio").get<bool>();
    if (body.contains("master_data")) master_d_ = body.at("master_data").get<bool>();
    if (body.contains("master_key")) master_k_ = body.at("master_key").get<bool>();
    if (reopen) {
        ids_ = derive_output_ids(node_, index_, fmt_, cfg_.audio_channels, cfg_.key_mode == KeyMode::V210a);
        config_gen_++;
        origin_valid_ = false;
    }
    cb = on_change;
    }
    if (cb) cb();
}

void Output::seek(std::int64_t frame) {
    std::function<void()> cb;
    {
        std::lock_guard lock(mu_);
        if (frame < 0) frame = 0;
        if (source_.type == "playout") playout_.seek(command_frame(), frame);  // from the program's in point
        origin_media_ = frame;
        hold_frame_ = frame;
        origin_valid_ = false;
        cb = on_change;
    }
    if (cb) cb();
}

void Output::set_master(const std::string& sender_id, bool enabled) {
    OutputIds id;
    {
        std::lock_guard lock(mu_);
        id = ids_;
    }
    if (sender_id == id.video_sender.str()) master_v_ = enabled;
    else if (sender_id == id.audio_sender.str()) master_a_ = enabled;
    else if (sender_id == id.data_sender.str()) master_d_ = enabled;
    else if (sender_id == id.key_sender.str()) master_k_ = enabled;
}

std::vector<std::uint8_t> Output::thumbnail() const {
    // The writer copies a frame for the thumbnail at its next 5th grain; wait for it briefly.
    thumb_wanted_.store(true);
    for (int i = 0; i < 20; ++i) {
        const auto f = thumb_frame_.load();
        {
            std::lock_guard lock(thumb_mu_);
            if (f && f->index != thumb_index_) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto frame = thumb_frame_.load();
    std::lock_guard lock(thumb_mu_);
    if (frame && frame->index != thumb_index_ && frame->v210.size() == v210_size(frame->width, frame->height)) {
        // Encoded here, in the caller's thread, and only when a newer frame exists.
        const std::string path = std::string("/tmp/mtp-thumb-") + std::to_string(index_) + ".jpg";
        if (v210_to_jpeg(path, frame->v210.data(), frame->width, frame->height, 320)) {
            std::ifstream in(path, std::ios::binary);
            thumb_.assign(std::istreambuf_iterator<char>(in), {});
            thumb_index_ = frame->index;
        }
    }
    return thumb_;
}

std::uint64_t handover_grain(std::uint64_t index, Rational rate, Rational reference) {
    if (rate == reference || rate.num <= 0 || rate.den <= 0 || reference.num <= 0 || reference.den <= 0) return index;
    // ceil(index * reference / rate)
    const unsigned __int128 num = static_cast<unsigned __int128>(index) * static_cast<std::uint64_t>(reference.num) * static_cast<std::uint64_t>(rate.den);
    const unsigned __int128 den = static_cast<unsigned __int128>(static_cast<std::uint64_t>(reference.den)) * static_cast<std::uint64_t>(rate.num);
    return static_cast<std::uint64_t>((num + den - 1) / den);
}

void Output::set_handover(mxl_handover::Handover* handover, Rational reference) {
    std::lock_guard lock(mu_);
    handover_ = handover;
    handover_rate_ = reference;
}

nlohmann::json Output::handover_snapshot() const {
    std::lock_guard lock(mu_);
    nlohmann::json load_src = source_to_json(load_src_);
    load_src["alpha_item"] = load_src_.alpha_item;
    nlohmann::json src = source_to_json(source_);
    src["alpha_item"] = source_.alpha_item;
    return nlohmann::json{{"index", index_},
                          {"format", fmt_.name},
                          {"playout", playout_.snapshot()},
                          // The test player's source: its origin on the output's frames.
                          {"test",
                           nlohmann::json{{"source", std::move(src)},
                                          {"transport", transport_},
                                          {"loop", loop_},
                                          {"origin_valid", origin_valid_},
                                          {"origin_frame", origin_frame_index_},
                                          {"origin_media", origin_media_},
                                          {"hold_frame", hold_frame_},
                                          {"play_origin_grain", play_origin_grain_},
                                          {"load_override", load_override_},
                                          {"load_source", std::move(load_src)}}}};
}

bool Output::handover_restore(const nlohmann::json& j, std::string& error) {
    std::lock_guard lock(mu_);
    try {
        if (j.at("format").get<std::string>() != fmt_.name) {
            error = "output " + std::to_string(index_ + 1) + " plays " + j.at("format").get<std::string>() + ", this one " + fmt_.name;
            return false;
        }
        const auto& t = j.at("test");
        SourceDesc src = source_from_json(t.at("source"));
        src.alpha_item = t.at("source").value("alpha_item", false);
        SourceDesc load_src = source_from_json(t.at("load_source"));
        load_src.alpha_item = t.at("load_source").value("alpha_item", false);
        const std::string transport = t.at("transport").get<std::string>();
        const bool loop = t.at("loop").get<bool>();
        const bool origin_valid = t.at("origin_valid").get<bool>();
        const auto origin_frame = t.at("origin_frame").get<std::int64_t>();
        const auto origin_media = t.at("origin_media").get<std::int64_t>();
        const auto hold_frame = t.at("hold_frame").get<std::int64_t>();
        const auto play_origin = t.at("play_origin_grain").get<std::uint64_t>();
        const bool load_override = t.at("load_override").get<bool>();
        if (!playout_.restore(j.at("playout"), error)) return false;
        source_ = std::move(src);
        load_src_ = std::move(load_src);
        load_override_ = load_override;
        transport_ = transport;
        loop_ = cfg_.loop = loop;
        origin_valid_ = origin_valid;
        origin_frame_index_ = origin_frame;
        origin_media_ = origin_media;
        hold_frame_ = hold_frame;
        play_origin_grain_ = play_origin;
        cfg_.cue_mode = playout_.cue_mode();
        cfg_.auto_take = playout_.auto_take();
    } catch (const std::exception& ex) {
        error = "output " + std::to_string(index_ + 1) + ": " + ex.what();
        return false;
    }
    // Its media loads again (this process's own), the playout's layers first.
    media_gen_++;
    for (auto& [id, e] : layers_)
        if (e.media) layer_graveyard_.push_back(std::move(e.media));
    layers_.clear();
    sync_layers();
    catch_up_ = true;
    warm_streak_ = 0;
    return true;
}

std::string Output::handover_busy(double horizon_s) const {
    std::lock_guard lock(mu_);
    const std::string who = "output " + std::to_string(index_ + 1) + ": ";
    if (source_.type == "playout") {
        const auto horizon = static_cast<std::int64_t>(std::llround(horizon_s * fmt_.frame_rate.to_double()));
        const auto why = playout_.handover_busy(frame_now(), horizon);
        return why.empty() ? why : who + why;
    }
    // The test player's source: its origin is set by the writer's next grain.
    if (!origin_valid_) return who + "the test source is starting";
    return "";
}

std::vector<float> Output::meters() const {
    std::lock_guard lock(meter_mu_);
    return meters_;
}

}  // namespace mtp
