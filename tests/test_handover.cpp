// The handover (updates without interruption): the playout's snapshot, restored in another process,
// goes on frame for frame as the original; what refuses a freeze; the grain mapping between rates;
// a read-only library; the start-up check (presence lock in CONFIG_DIR).
#include "config.hpp"
#include "media.hpp"
#include "output.hpp"
#include "playout.hpp"

#include <doctest.h>
#include <mxl_handover.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <cstdlib>
#include <unistd.h>
#include <vector>

using namespace mtp;

namespace {

ClipSpec entry(const std::string& id, int index, EndAction end = EndAction::Next, TransitionKind tr = TransitionKind::Cut, int tr_frames = 0) {
    ClipSpec c;
    c.item_id = id;
    c.name = id;
    c.end = end;
    c.transition = tr;
    c.transition_frames = tr_frames;
    c.entry = index;
    c.entry_id = "e" + std::to_string(index);
    return c;
}

std::shared_ptr<PlaylistContext> rundown(bool loop) {
    auto ctx = std::make_shared<PlaylistContext>();
    ctx->id = "pl";
    ctx->name = "Rundown";
    ctx->loop = loop;
    ctx->entries = {entry("a", 0), entry("b", 1, EndAction::Next, TransitionKind::Mix, 6), entry("c", 2, EndAction::Next, TransitionKind::Dip, 8),
                    entry("d", 3, EndAction::Hold)};
    return ctx;
}

const std::map<std::string, std::int64_t> kLengths{{"a", 30}, {"b", 25}, {"c", 40}, {"d", 12}, {"x", 50}};

// The loader: every layer is loaded at once with its item's length.
void load_all(Playout& p) {
    for (const auto& l : p.layers())
        if (!l.ready) p.set_ready(l.id, kLengths.at(l.spec.item_id));
}

bool same(const PlayoutFrame& x, const PlayoutFrame& y) {
    auto view = [](const LayerView& v, const LayerView& w) { return v.layer == w.layer && v.frame == w.frame && v.rolling == w.rolling; };
    return view(x.a, y.a) && view(x.b, y.b) && x.a_gain == y.a_gain && x.b_gain == y.b_gain && x.a_gain0 == y.a_gain0 && x.a_gain1 == y.a_gain1 &&
           x.b_gain0 == y.b_gain0 && x.b_gain1 == y.b_gain1 && x.transition == y.transition;
}

// A playout with a looping rundown taken at frame 1000, run to `until` (the loader keeps up).
void run(Playout& p, std::int64_t until, bool auto_take = false) {
    p.set_auto_take(auto_take);
    auto ctx = rundown(true);
    p.cue(ctx->entries[0], ctx, 1000);
    load_all(p);
    p.tick(1000);
    p.take(1001);
    for (std::int64_t f = 1001; f <= until; ++f) {
        p.tick(f);
        load_all(p);
    }
}

}  // namespace

TEST_CASE("handover: a restored playout goes on frame for frame, at every point of a rundown (cuts, a mix, a dip, a hold)") {
    // Snapshots across two passes of the rundown: in clips, in transitions, held at the end.
    for (std::int64_t at = 1001; at < 1260; at += 3) {
        Playout p;
        run(p, at);
        // Through JSON text, as the handover sends it.
        const auto text = p.snapshot().dump();
        Playout q;
        std::string error;
        REQUIRE_MESSAGE(q.restore(nlohmann::json::parse(text), error), error);
        CHECK(q.snapshot() == p.snapshot());
        for (std::int64_t f = at + 1; f < at + 300; ++f) {
            const auto fp = p.tick(f);
            const auto fq = q.tick(f);
            REQUIRE_MESSAGE(same(fp, fq), "snapshot at " << at << ", frame " << f);
            load_all(p);
            load_all(q);
        }
        CHECK(p.status(at + 300, 50) == q.status(at + 300, 50));
    }
}

TEST_CASE("handover: paused, sought and looping on air (set_loop) are restored") {
    Playout p;
    run(p, 1010);
    REQUIRE(p.set_loop(1011, true));  // the clip on air loops from now on, its planned end kept
    for (std::int64_t f = 1011; f < 1100; ++f) p.tick(f);
    REQUIRE(p.pause(1100));
    REQUIRE(p.seek(1101, 7));
    p.tick(1101);
    Playout q;
    std::string error;
    REQUIRE(q.restore(nlohmann::json::parse(p.snapshot().dump()), error));
    CHECK(q.status(1102, 50) == p.status(1102, 50));
    CHECK(q.status(1102, 50)["program"].value("planned_end", "") == "next");
    REQUIRE(p.resume(1120));
    REQUIRE(q.resume(1120));
    for (std::int64_t f = 1102; f < 1300; ++f) REQUIRE(same(p.tick(f), q.tick(f)));
}

TEST_CASE("handover: a playout that is not one is refused") {
    Playout q;
    std::string error;
    CHECK_FALSE(q.restore(nlohmann::json::parse(R"({"program": null})"), error));
    CHECK(error.find("playout state") == 0);
    CHECK(q.idle());
}

TEST_CASE("handover: a freeze waits for what each process could do differently") {
    const std::int64_t horizon = 500;  // 10 s at 50p
    SUBCASE("idle, or one clip that ends with nothing after it: free") {
        Playout p;
        CHECK(p.handover_busy(0, horizon).empty());
        ClipSpec c = entry("x", -1, EndAction::Stop);
        c.entry = -1;
        p.cue(c, nullptr, 10);
        load_all(p);
        p.tick(10);
        p.take(11);
        p.tick(11);
        CHECK(p.handover_busy(12, horizon).empty());
    }
    SUBCASE("a clip loading, a clip about to start, a transition") {
        Playout p;
        ClipSpec c = entry("x", -1, EndAction::Loop);
        p.cue(c, nullptr, 10);
        p.tick(10);
        CHECK(p.handover_busy(10, horizon) == "the clip on air is loading");
        load_all(p);
        p.take(20);
        CHECK(p.handover_busy(15, horizon) == "a clip is about to start");
        p.tick(20);
        CHECK(p.handover_busy(21, horizon).empty());  // it loops: nothing changes by itself
        p.cue(entry("a", -1), nullptr, 30);
        load_all(p);
        p.take(31, TransitionKind::Mix, 10);
        p.tick(31);
        CHECK(p.handover_busy(32, horizon) == "a transition runs");
        for (std::int64_t f = 32; f <= 41; ++f) p.tick(f);
        CHECK(p.handover_busy(42, horizon).empty());
        p.stop(50, TransitionKind::Mix, 10);
        p.tick(50);
        CHECK(p.handover_busy(51, horizon) == "a fade to black runs");
    }
    SUBCASE("a rundown: free while the clip after the next one is far, busy when two changes come within the window") {
        Playout p;
        run(p, 1001);
        // a (30) then b (25): two changes within 500 frames at once.
        CHECK(p.handover_busy(1002, horizon) == "two clip changes come within the handover window");
        // A wide window refuses nothing more, a narrow one lets the first change through.
        CHECK(p.handover_busy(1002, 40).empty());
        CHECK(p.handover_busy(1002, 70) == "two clip changes come within the handover window");
    }
    SUBCASE("the next clip not loaded while the program ends soon") {
        Playout p;
        auto ctx = rundown(false);
        p.cue(ctx->entries[0], ctx, 0);
        for (const auto& l : p.layers())
            if (l.spec.item_id == "a") p.set_ready(l.id, 30);
        p.tick(0);
        p.take(1);
        p.tick(1);
        CHECK(p.handover_busy(2, horizon) == "the next clip is loading and the clip on air ends soon");
        CHECK(p.handover_busy(2, 10).empty());
    }
}

TEST_CASE("handover: grains of another rate map to the handover's grains, each written by one process") {
    const Rational r50{50, 1}, r25{25, 1}, r5994{60000, 1001};
    CHECK(handover_grain(12345, r50, r50) == 12345);
    CHECK(handover_grain(100, r25, r50) == 200);
    CHECK(handover_grain(101, r50, r25) == 51);  // 101/50 s: the first 25p grain at or after it
    // The grain it maps to starts at or after the grain, less than a reference grain later.
    for (std::uint64_t n = 1000000; n < 1000500; ++n) {
        const std::uint64_t m = handover_grain(n, r5994, r50);
        const long double t = static_cast<long double>(n) * 1001 / 60000, tm = static_cast<long double>(m) / 50;
        CHECK(tm >= t - 1e-12L);
        CHECK(tm - t < 1.0L / 50);
    }
}

TEST_CASE("handover: a read-only library writes nothing (a standby reads the running process's library)") {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("mtp-ro-lib-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir / "item1");
    // An item missing from index.json: the library restores it and writes index.json again.
    std::ofstream(dir / "item1" / "item.json") << R"({"id": "item1", "name": "one", "type": "video"})";
    Config cfg;
    cfg.library_dir = dir.string();
    cfg.library_read_only = true;
    {
        Library lib(cfg);
        CHECK(lib.exists("item1"));
        CHECK_FALSE(fs::exists(dir / "index.json"));
        VideoFormat fmt;
        fmt.name = "1080p50";
        lib.ensure_format("item1", fmt);  // would queue a conversion
        CHECK(lib.jobs().empty());
        CHECK_FALSE(fs::exists(dir / "index.json"));
        lib.set_read_only(false);
        lib.reload();
        CHECK(fs::exists(dir / "index.json"));
    }
    fs::remove_all(dir);
}

TEST_CASE("handover: a standby sees the running process by its presence lock in CONFIG_DIR, whatever flows it writes") {
    namespace fs = std::filesystem;
    using mxl_handover::Handover;
    using mxl_handover::Presence;
    using mxl_handover::Start;
    const fs::path root = fs::temp_directory_path() / ("mtp-presence-" + std::to_string(::getpid()));
    fs::remove_all(root);
    const std::string config = (root / "config").string();
    // The output domain has no flow the standby could find (the running process writes flows of
    // another format, or none yet): only the presence lock tells.
    const std::string domain = (root / "domain").string();
    fs::create_directories(domain);
    ::unsetenv(mxl_handover::env);
    {
        Presence running;
        CHECK(Handover::start(config, domain, running) == Start::active);  // no LM_HANDOVER: active
        CHECK(running.held());
        CHECK(fs::exists(fs::path(config) / mxl_handover::presence_file));
        ::setenv(mxl_handover::env, "standby", 1);
        Presence next;
        CHECK(Handover::start(config, domain, next) == Start::standby);
        CHECK(next.held());
        // A third one (an update started again while a standby waits) is a standby too.
        Presence third;
        CHECK(Handover::start(config, domain, third) == Start::standby);
    }
    {
        // Both gone (a reboot, or the old process stopped): a standby starts active.
        Presence alone;
        CHECK(Handover::start(config, domain, alone) == Start::active);
        // Another instance (its own CONFIG_DIR) does not count.
        Presence other;
        CHECK(Handover::start((root / "other").string(), domain, other) == Start::active);
    }
    ::unsetenv(mxl_handover::env);
    fs::remove_all(root);
}
