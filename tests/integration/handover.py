#!/usr/bin/env python3
"""An update without interruption, end to end (the handover, src/app.cpp, mxl_handover.hpp).

Player A plays two clips: Out 1 an H.264 clip as uploaded (decoded while it plays, one GOP, 4 s
looping), Out 2 a converted clip from RAM (2 s looping). Player B starts as a standby on the same
output domain, seed, library and state file, with ports of its own (as the orchestrator starts the
new version), takes over A's state and A's flows at a grain, and A stops. Before that, a standby
whose flows differ from A's (another format, one output; in A's output domain and in an empty one)
is still a standby: A holds its presence lock in CONFIG_DIR (mxl-handover 0.3), and stopping that
standby leaves A and its output domain alone. `player_grain_sums`
reads every video grain and every grain's audio samples of both outputs meanwhile: none may be
missing or invalid, and from the switch on B's grains must be A's (the clips loop: grain i shows
what grain i - loop showed, bit for bit, picture and sound).

    python3 tests/integration/handover.py            # after cmake --build build

Exit status 0 when every check passes. Needs ffmpeg. MXL flows under /tmp (HANDOVER_ROOT).
"""
import ctypes
import json
import os
import shutil
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / os.environ.get("BUILD_DIR", "build")
WORK = Path(os.environ.get("HANDOVER_ROOT", "/tmp/lm-playout-handover"))
FMT, FPS = "720p50", 50
PORTS = {"a": (18150, 18151), "b": (18152, 18153), "c": (18154, 18155)}
LOOP_A, LOOP_B = 200, 100  # the clips' lengths in frames
procs, failures = [], []
libc = ctypes.CDLL(None)


class Ts(ctypes.Structure):
    _fields_ = [("sec", ctypes.c_long), ("nsec", ctypes.c_long)]


def tai_grain():
    t = Ts()
    libc.clock_gettime(11, ctypes.byref(t))  # CLOCK_TAI
    return (t.sec * 10**9 + t.nsec) * FPS // 10**9


def call(name, method, path, body=None, ok=(200,), raw=None, timeout=30):
    data = raw if raw is not None else (None if body is None else json.dumps(body).encode())
    req = urllib.request.Request(f"http://127.0.0.1:{PORTS[name][0]}{path}", data, {"content-type": "application/json"}, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            b = r.read()
            return r.status, (json.loads(b) if b[:1] in (b"{", b"[") else b.decode()), dict(r.headers)
    except urllib.error.HTTPError as e:
        b = e.read().decode()
        if e.code in ok:
            return e.code, (json.loads(b) if b[:1] in ("{", "[") else b), dict(e.headers)
        raise RuntimeError(f"{name} {method} {path}: {e.code} {b}")


def ho(name):
    return call(name, "GET", "/api/v1/handover")[1]


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + (f"  ({detail})" if detail != "" else ""), flush=True)
    if not ok:
        failures.append(name)


def wait(what, f, timeout=20):
    end = time.time() + timeout
    while time.time() < end:
        try:
            v = f()
            if v:
                return v
        except Exception:
            pass
        time.sleep(0.02)
    raise RuntimeError(f"timed out waiting for {what}")


def player(name, env, extra=None):
    e = dict(env)
    e.update({"WEB_PORT": str(PORTS[name][0]), "NMOS_PORT": str(PORTS[name][1])})
    e.update(extra or {})
    p = subprocess.Popen([str(BUILD / "lm-mxl-playout"), "--config", str(WORK / "missing.json")], env=e,
                         stdout=open(WORK / f"{name}.log", "a"), stderr=subprocess.STDOUT)
    procs.append(p)
    wait(f"player {name}", lambda: call(name, "GET", "/livez")[0] == 200)
    return p


def stop(p):
    p.send_signal(signal.SIGTERM)
    p.wait(20)
    procs.remove(p)


def make_clip(path, size, seconds, extra=()):
    # testsrc draws the frame number: every frame differs. One GOP for the whole clip (x264's
    # default keyint 250): a standby that joins it mid-clip decodes from its start.
    subprocess.check_call(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y",
                           "-f", "lavfi", "-i", f"testsrc=size={size}:rate={FPS}:duration={seconds}",
                           "-f", "lavfi", "-i", f"sine=frequency=997:sample_rate=48000:duration={seconds}",
                           "-c:v", "libx264", "-pix_fmt", "yuv420p", *extra, "-c:a", "aac", "-ac", "2", str(path)])


def upload(name, path, convert):
    meta = call(name, "POST", "/api/v1/uploads", {"name": path.name, "size": path.stat().st_size,
                                                    "options": {"fit": "fill", "convert": convert}}, ok=(201,))[1]
    call(name, "PUT", f"/api/v1/uploads/{meta['id']}/chunks/0", raw=path.read_bytes())
    item = call(name, "POST", f"/api/v1/uploads/{meta['id']}/complete", {}, ok=(201,))[1]

    def ready():
        conv = call(name, "GET", f"/api/v1/library/{item['id']}")[1]["conversions"].get(FMT, {})
        if conv.get("status") == "failed":
            raise SystemExit(f"conversion failed: {conv}")
        return conv.get("status") == "ready" and conv
    conv = wait(f"{path.name} ready", ready, timeout=180)
    # Its loudness measured and its automatic level set: a level that changes while the clips
    # play would change their sound from one loop to the next (and the measurement forks ffmpeg).
    wait(f"{path.name} measured", lambda: call(name, "GET", f"/api/v1/library/{item['id']}")[1]["level"].get("status") in ("ready", "none", "failed"),
         timeout=120)
    return item["id"], conv


def playout(name, out, body, ok=(200,)):
    return call(name, "POST", f"/api/v1/outputs/{out}/playout", body, ok=ok)


def sums(flow, seconds):
    p = subprocess.Popen([str(BUILD / "player_grain_sums"), str(WORK / "domain"), flow, str(seconds), "--rate", f"{FPS}/1"],
                         stdout=subprocess.PIPE, text=True)
    procs.append(p)
    return p


def analyse(label, p, at, loop):
    out, _ = p.communicate(timeout=60)
    procs.remove(p)
    rows = [l.split() for l in out.splitlines() if l.strip()]
    idx = [int(r[0]) for r in rows]
    missing = [int(r[0]) for r in rows if r[1] == "missing"]
    invalid = [r for r in rows if r[1] != "missing" and r[2] != "0"]
    gaps = [(a, b) for a, b in zip(idx, idx[1:]) if b != a + 1]
    check(f"{label}: grains around the switch", bool(idx) and idx[0] <= at - loop and idx[-1] >= at + loop,
          f"{idx[:1]}..{idx[-1:]}, switch at {at}")
    check(f"{label}: no grain missing", not missing and not gaps, (missing[:5], gaps[:5]))
    check(f"{label}: no grain invalid", not invalid, invalid[:5])
    h = {int(r[0]): r[1] for r in rows if r[1] != "missing"}
    extra = {int(r[0]): r[3:] for r in rows if len(r) > 3}
    # From the switch on, B's grains are what A drew one loop earlier (the clip goes on exactly).
    pairs = [(i, h.get(i), h.get(i - loop)) for i in range(at, at + loop)]
    diff = [p for p in pairs if not p[1] or p[1] != p[2]]
    check(f"{label}: B continues A's clip bit for bit ({loop} grains from the switch)", not diff,
          f"{len(diff)} differ, from switch + {diff[0][0] - at if diff else 0}: {diff[:3]}"
          + (f"; same at switch + {[i - at for i, x, y in pairs if x and x == y][:10]}; samples {[(extra.get(i), extra.get(i - loop)) for i, _, _ in diff[:2]]}" if diff else ""))
    moving = len({h.get(i) for i in range(at - loop, at)})
    check(f"{label}: the clip moves (distinct grains per loop)", moving > loop // 2, moving)
    return len(rows)


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    make_clip(WORK / "direct.mp4", "1280x720", LOOP_A / FPS)
    make_clip(WORK / "ram.mp4", "640x360", LOOP_B / FPS)
    env = dict(os.environ)
    for k in ["NMOS_REGISTRY_ADDRESS", "LM_HANDOVER"]:
        env.pop(k, None)
    env.update({
        "PLAYER_FORMAT": FMT, "PLAYER_OUTPUTS": "2", "PLAYER_AUDIO_CHANNELS": "2",
        "PLAYER_LIBRARY_DIR": str(WORK / "lib"), "CONFIG_DIR": str(WORK / "config"), "PLAYER_STATE": str(WORK / "config" / "state.json"),
        "PLAYER_FONT_DIR": str(ROOT / "assets" / "fonts"), "PLAYER_WEB_ROOT": str(ROOT / "web" / "dist"),
        "MXL_OUTPUT_DOMAIN_DIR": str(WORK / "domain"), "MXL_HISTORY_DURATION_NS": "4000000000",
        "MXL_CLEANUP_ON_EXIT": "true", "NMOS_SEED": "handover-playout",
        "PLAYER_HW_DECODE": "off", "PLAYER_GPU_FLOWS": "off", "PLAYER_DECODE_THREADS": "2",
        # Three grains ahead (60 ms): a shared build machine stalls a process now and then for
        # longer than one grain, which is not what this test is about (A's late grains are counted).
        "PLAYER_WRITE_AHEAD_GRAINS": os.environ.get("PLAYER_WRITE_AHEAD_GRAINS", "3"),
    })

    # A standby with nobody writing its flows starts active (a restart after the old one is gone).
    lonely = player("b", env, {"LM_HANDOVER": "standby"})
    check("a standby without another writer starts active", ho("b")["phase"] in ("active", "activating"), ho("b")["phase"])
    stop(lonely)
    shutil.rmtree(WORK / "config", ignore_errors=True)

    a = player("a", env)
    check("A is active", ho("a")["phase"] in ("active", "activating"))
    direct, conv = upload("a", WORK / "direct.mp4", False)
    check("the H.264 clip plays as uploaded", conv.get("direct") is True and conv.get("frames") == LOOP_A, conv)
    ram, conv = upload("a", WORK / "ram.mp4", True)
    check("the other clip is converted", not conv.get("direct") and conv.get("frames") == LOOP_B, conv)
    playout("a", 0, {"action": "cue", "item_id": direct, "end": "loop", "take": True})
    playout("a", 1, {"action": "cue", "item_id": ram, "end": "loop", "take": True})
    wait("both playing", lambda: all(call("a", "GET", f"/api/v1/outputs/{o}")[1]["playout"]["state"] == "playing" for o in (0, 1)))

    # A standby whose flows differ from A's (another format, one output: none of A's flow ids) is
    # still a standby: A holds the presence lock in CONFIG_DIR. Once in A's output domain, once in
    # an empty one (only the presence lock tells). Stopping it leaves A and A's domain alone.
    check("A holds its presence lock", (WORK / "config" / ".mxl-handover.lock").exists())
    a_flows = {call("a", "GET", f"/api/v1/outputs/{o}")[1]["video_flow_id"] for o in (0, 1)}
    for label, domain in (("in A's output domain", WORK / "domain"), ("in another output domain", WORK / "domain-c")):
        c = player("c", env, {"LM_HANDOVER": "standby", "PLAYER_FORMAT": "1080p25", "PLAYER_OUTPUTS": "1",
                              "MXL_OUTPUT_DOMAIN_DIR": str(domain)})
        st = ho("c")
        c_flow = call("c", "GET", "/api/v1/outputs/0")[1]["video_flow_id"]
        check(f"a standby with other flows {label} is a standby", st["phase"] == "standby" and not st["registered"],
              (st["phase"], st["registered"]))
        check(f"its flows are not A's ({label})", c_flow not in a_flows, c_flow)
        code, _, _ = call("c", "POST", "/api/v1/outputs/0/playout", {"action": "pause"}, ok=(503,))
        check(f"it refuses control ({label})", code == 503)
        before = ho("a")["last_written"]
        stop(c)
        log = (WORK / "c.log").read_text()
        check(f"stopping it leaves A's output domain ({label})",
              (WORK / "domain" / "domain_def.json").exists() and "removed own MXL domain" not in log)
        wait("A writes on", lambda: ho("a")["last_written"] > before + FPS // 2)
        check(f"A is still active and writes ({label})", ho("a")["phase"] == "active")
        (WORK / "c.log").rename(WORK / f"c-{domain.name}.log")

    # Something moving: no freeze until it ended (a 1 s mix into the clip again, from its start).
    playout("a", 0, {"action": "cue", "item_id": direct, "end": "loop"})
    playout("a", 0, {"action": "take", "transition": "mix", "transition_frames": 50})
    code, body, _ = call("a", "POST", "/api/v1/handover/freeze", {}, ok=(409,))
    check("no freeze while a mix runs", code == 409 and body.get("code") == "busy", body)
    check("busy says why", "transition" in body.get("error", ""), body.get("error"))
    wait("the mix to end", lambda: not ho("a")["busy"])
    check("A still has control", playout("a", 0, {"action": "clear"})[0] == 200)
    st0 = call("a", "GET", "/api/v1/outputs/0")[1]
    flows = [(f"Out {o + 1} {kind}", call("a", "GET", f"/api/v1/outputs/{o}")[1][f"{kind}_flow_id"], loop)
             for o, loop in ((0, LOOP_A), (1, LOOP_B)) for kind in ("video", "audio")]

    # Every grain from now on, over the whole handover.
    grabs = [(label, sums(flow, 16), loop) for label, flow, loop in flows]
    time.sleep(5)

    b = player("b", env, {"LM_HANDOVER": "standby"})
    st = ho("b")
    check("B is a standby", st["phase"] == "standby" and not st["registered"], st)
    code, _, headers = call("b", "POST", "/api/v1/outputs/0/playout", {"action": "pause"}, ok=(503,))
    check("a standby refuses control", code == 503 and headers.get("Retry-After") == "1", (code, headers.get("Retry-After")))
    code, _, _ = call("b", "PATCH", "/api/v1/playlists/x", {}, ok=(503,))
    check("a standby refuses every change", code == 503)

    # A handover given up before the switch: A takes control again, B is a standby again.
    snap = wait("freeze", lambda: call("a", "POST", "/api/v1/handover/freeze", {"timeout_ms": 20000}, ok=(200,))[1])
    call("b", "POST", "/api/v1/handover/load", snap["snapshot"])
    wait("B ready", lambda: ho("b")["ready"], timeout=30)
    call("a", "POST", "/api/v1/handover/abort", {})
    call("b", "POST", "/api/v1/handover/abort", {})
    check("after an abort A has control again", playout("a", 0, {"action": "clear"})[0] == 200 and not ho("a")["frozen"])
    st = ho("b")
    check("after an abort B is a standby again", st["phase"] == "standby" and not st["loaded"], st)

    late_a = [call("a", "GET", f"/api/v1/outputs/{o}")[1]["underruns"] for o in (0, 1)]
    print(f"     A's late grains before the handover (both outputs, since its start): {late_a}", flush=True)
    t0 = time.time()
    snap = wait("freeze", lambda: call("a", "POST", "/api/v1/handover/freeze", {"timeout_ms": 20000}, ok=(200,))[1])
    code, _, _ = call("a", "POST", "/api/v1/outputs/0/playout", {"action": "pause"}, ok=(503,))
    check("a frozen player refuses control", code == 503)
    progs = [o["playout"]["program"] for o in snap["snapshot"]["outputs"]]
    check("the snapshot anchors each clip to an output frame", all(p and p["started"] and p["origin_frame"] > 0 for p in progs),
          [(p["spec"]["name"], p["origin_frame"], p["origin_pos"]) for p in progs])
    loaded = call("b", "POST", "/api/v1/handover/load", snap["snapshot"])[1]
    check("state loaded without warnings", loaded["warnings"] == [], loaded["warnings"])
    t1 = time.time()
    wait("B ready", lambda: ho("b")["ready"], timeout=30)
    ready_s = time.time() - t1
    st = ho("a")
    at = st["index"] + FPS
    call("a", "POST", "/api/v1/handover/release", {"at": at})
    call("b", "POST", "/api/v1/handover/activate", {"at": at})
    wait("B writes", lambda: ho("b")["last_written"] >= at)
    st_a = ho("a")
    check("A released at the grain", st_a["phase"] == "released" and st_a["last_written"] == at - 1, st_a)
    g_stop = tai_grain()
    stop(a)
    g_stopped = tai_grain()
    call("b", "POST", "/api/v1/handover/register", {})
    g_reg = tai_grain()
    print(f"     A stopped at grains {g_stop}..{g_stopped}, B registered at {g_reg}", flush=True)
    took = time.time() - t0
    check("B is active and registered", ho("b")["phase"] == "active" and ho("b")["registered"], ho("b"))
    check("the output domain stayed", (WORK / "domain" / "domain_def.json").exists())
    print(f"     switch at grain {at}; B ready {ready_s:.2f} s after the load, {took:.2f} s from freeze to register", flush=True)

    n = sum(analyse(label, p, at, loop) for label, p, loop in grabs)
    print(f"     {n} grains read", flush=True)

    after = call("b", "GET", "/api/v1/outputs/0")[1]
    check("B plays A's clip on Out 1", after["playout"]["state"] == "playing" and after["item"] == st0["item"], after["playout"]["state"])
    check("B has no missed stream frames since it writes", after["stream_missed"] == 0, after["stream_missed"])
    check("B wrote every grain in time", all(call("b", "GET", f"/api/v1/outputs/{o}")[1]["underruns"] == 0 for o in (0, 1)),
          [call("b", "GET", f"/api/v1/outputs/{o}")[1]["underruns"] for o in (0, 1)])
    check("B takes control", playout("b", 0, {"action": "pause"})[0] == 200)
    time.sleep(0.3)
    state = json.loads((WORK / "config" / "state.json").read_text())
    check("B keeps the state file", len(state.get("outputs", [])) == 2)
    log = (WORK / "a.log").read_text()
    check("A left the state and the domain to B", "leaving the state and the output domain" in log)
    check("A did not remove the output domain", "removed own MXL domain" not in log)


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        failures.append(str(e))
        print(f"FAIL {e}", flush=True)
        for name in ("a", "b"):
            try:
                print(name, json.dumps([o["playout"] for o in call(name, "GET", "/api/v1/outputs")[1]])[:1500])
            except Exception:
                pass
            if (WORK / f"{name}.log").exists():
                print(f"--- {name}.log", *(WORK / f"{name}.log").read_text().splitlines()[-25:], sep="\n")
    finally:
        for p in procs:
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for p in procs:
            try:
                p.wait(10)
            except Exception:
                p.kill()
    print(f"{len(failures)} failure(s)")
    sys.exit(1 if failures else 0)
