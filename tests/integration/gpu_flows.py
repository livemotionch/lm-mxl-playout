#!/usr/bin/env python3
"""GPU copies of the playout's video flows (PLAYER_GPU_FLOWS) on a host with an NVIDIA GPU and
Docker (NVIDIA runtime). Plays H.264 and HEVC clips through NVDEC on one output and reads the
flow with mxl-gpu's readers (mxl-gpu-test from the mxl-gpu-agent image) and with
player_host_reader (a core MXL reader):

  copy       PLAYER_GPU_FLOWS_HOST=always: the GPU copy equals the host grains (gpu-reader
             --verify host: host_same > 0, host_diff 0), 15 slots asked for and granted
  convert    the GPU conversion against the NVDEC->CPU path's v210 (player_gpu_check), per clip
  ondemand   on-demand: host grains skipped without a core reader; a core reader that starts gets
             valid grains after at most one invalid; a reader of one grain in 10 too
  grow       a reader asking for 20 slots: the ring grows (a new generation), readers recover
  sequence   cuts between clips, a still, black, pause, loop, a mix and a burn-in: every grain
             has its slot and equals the host grain; a restart of the playout: readers recover
  load       CPU (docker stats) and PCIe (nvidia-smi dmon) with PLAYER_GPU_FLOWS=off vs auto

  tests/integration/gpu_flows.py [copy|convert|ondemand|grow|sequence|load|all] [--format 1080p50]

Environment: IMAGE (the playout image), BUILD_IMAGE (its build stage: player_gpu_check,
player_host_reader), AGENT_IMAGE (mxl-gpu-test), PREFIX (container names, gpl-), DOMAIN (the MXL
domain, /dev/shm/gpl), WORK (clips, library; ~/gpl-work), PORT (18171). Every container gets the
label gpl=1 and is removed at the end.
"""

import json
import os
import re
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

IMAGE = os.environ.get("IMAGE", "gpl-playout:dev")
BUILD_IMAGE = os.environ.get("BUILD_IMAGE", "gpl-playout-build:dev")
AGENT_IMAGE = os.environ.get("AGENT_IMAGE", "ghcr.io/livemotionch/mxl-gpu-agent:0.2.0")
PREFIX = os.environ.get("PREFIX", "gpl-")
DOMAIN = os.environ.get("DOMAIN", "/dev/shm/gpl")
WORK = Path(os.environ.get("WORK", str(Path.home() / "gpl-work")))
PORT = int(os.environ.get("PORT", "18171"))
BASE = f"http://127.0.0.1:{PORT}"
PLAYOUT = PREFIX + "playout"
FORMAT = "1080p50"
for i, a in enumerate(sys.argv):
    if a == "--format" and i + 1 < len(sys.argv):
        FORMAT = sys.argv[i + 1]
SIZE = {"1080p50": (1920, 1080), "2160p50": (3840, 2160), "720p50": (1280, 720)}[FORMAT]
RESULTS = {}


def sh(cmd, check=True, capture=True, timeout=None):
    r = subprocess.run(cmd, shell=isinstance(cmd, str), capture_output=capture, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise SystemExit(f"failed ({r.returncode}): {cmd}\n{r.stdout}\n{r.stderr}")
    return r.stdout if capture else ""


def docker(*args, **kw):
    return sh(["sudo", "docker", *args], **kw)


def http(method, path, body=None, raw=None, timeout=60):
    data = raw if raw is not None else (json.dumps(body).encode() if body is not None else None)
    req = urllib.request.Request(BASE + path, data=data, method=method)
    if body is not None:
        req.add_header("content-type", "application/json")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        text = r.read().decode()
        return json.loads(text) if text and text[0] in "{[" else text


# ---- media ---------------------------------------------------------------------------------

def ffmpeg(args):
    docker("run", "--rm", "--label", "gpl=1", "--user", "1000:1000", "-v", f"{WORK}:/work", "--entrypoint", "ffmpeg", IMAGE,
           "-hide_banner", "-loglevel", "error", "-y", *args, timeout=1800)


def clips():
    """H.264 and HEVC (8 and 10-bit) clips with moving detail, at the format's size and a smaller one."""
    w, h = SIZE
    d = WORK / "clips"
    d.mkdir(parents=True, exist_ok=True)
    src = f"testsrc2=s={w}x{h}:r=50:d=12,noise=alls=12:allf=t"
    x264 = ["-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p", "-g", "50", "-bf", "2"]
    x265 = ["-c:v", "libx265", "-preset", "ultrafast", "-x265-params", "log-level=error"]
    want = {  # name: (video input, video encoding)
        f"h264-{h}p.mp4": (src, x264),
        f"hevc-{h}p.mp4": (src, [*x265, "-pix_fmt", "yuv420p"]),
        f"hevc10-{h}p.mp4": (src, [*x265, "-pix_fmt", "yuv420p10le"]),
        "h264-720p.mp4": ("testsrc2=s=1280x720:r=50:d=12,noise=alls=12:allf=t", x264),
        "still.png": ("smptehdbars=s=1920x1080", ["-frames:v", "1"]),
    }
    for name, (video, enc) in want.items():
        if not (d / name).exists():
            sound = ["-f", "lavfi", "-i", "sine=f=1000:d=12:r=48000"] if name.endswith(".mp4") else []
            audio = ["-c:a", "aac", "-shortest"] if sound else []
            print(f"making {name}", flush=True)
            ffmpeg(["-f", "lavfi", "-i", video, *sound, *enc, *audio, f"/work/clips/{name}"])
    return d


# ---- the playout ---------------------------------------------------------------------------

def stop(name):
    docker("rm", "-f", name, check=False)


def start_playout(gpu_flows="auto", host="on-demand", extra=None):
    stop(PLAYOUT)
    for sub in ("library", "config"):
        (WORK / sub).mkdir(parents=True, exist_ok=True)
    env = {"MXL_OUTPUT_DOMAIN_DIR": DOMAIN, "MXL_DOMAIN_SCAN_PATH": os.path.dirname(DOMAIN), "PLAYER_OUTPUTS": "1", "PLAYER_FORMAT": FORMAT,
           "PLAYER_GPU_FLOWS": gpu_flows, "PLAYER_GPU_FLOWS_HOST": host, "PLAYER_HW_DECODE": "auto", "PLAYER_AUDIO_CHANNELS": "2",
           "PLAYER_CUE_MODE": "park", **(extra or {})}
    args = ["run", "-d", "--name", PLAYOUT, "--label", "gpl=1", "--runtime", "nvidia", "--gpus", "all", "--user", "1000:1000",
            "-v", f"{DOMAIN}:{DOMAIN}", "-v", f"{WORK}/library:/data/library", "-v", f"{WORK}/config:/config", "-p", f"127.0.0.1:{PORT}:8130"]
    for k, v in env.items():
        args += ["-e", f"{k}={v}"]
    docker(*args, IMAGE)
    for _ in range(100):
        try:
            info = http("GET", "/api/v1/info")
            return info
        except Exception:
            time.sleep(0.2)
    raise SystemExit("the playout did not start:\n" + docker("logs", PLAYOUT, check=False))


def output():
    return http("GET", "/api/v1/outputs/0")


def library():
    """The library's items by file name, uploading the clips that are not there."""
    have = {i["name"]: i for i in http("GET", "/api/v1/library")}
    for path in sorted(clips().iterdir()):
        name = path.stem
        if name in have or path.name in have:
            continue
        meta = http("POST", "/api/v1/uploads", {"name": path.name, "size": path.stat().st_size, "options": {"fit": "fit", "convert": False}})
        data = path.read_bytes()
        step = meta.get("chunk_size", 8 << 20)
        for n, at in enumerate(range(0, len(data), step)):
            http("PUT", f"/api/v1/uploads/{meta['id']}/chunks/{n}", raw=data[at:at + step], timeout=300)
        item = http("POST", f"/api/v1/uploads/{meta['id']}/complete", {})
        have[item["name"]] = item
    for _ in range(300):
        items = {i["name"]: i for i in http("GET", "/api/v1/library")}
        if all(i["conversions"].get(FORMAT, {}).get("status") == "ready" for i in items.values()):
            return items
        time.sleep(0.2)
    raise SystemExit("library not ready: " + json.dumps({k: v["conversions"] for k, v in items.items()}))


def item(name):
    items = library()
    for k, v in items.items():
        if k.startswith(name):
            return v
    raise SystemExit(f"no item {name}: {list(items)}")


def playout(body):
    return http("POST", "/api/v1/outputs/0/playout", body)


def play(name, end="loop", transition=None, frames=0):
    body = {"action": "cue", "item_id": item(name)["id"], "end": end, "take": True}
    if transition:
        body.update({"transition": transition, "transition_frames": frames})
    playout(body)


def gpu_status():
    return output().get("gpu_flow", {})


def wait_gpu(state="active", timeout=20):
    for _ in range(timeout * 10):
        st = gpu_status()
        if st.get("state") == state:
            return st
        time.sleep(0.1)
    raise SystemExit(f"GPU copy not {state}: {gpu_status()}\n" + docker("logs", "--tail", "40", PLAYOUT, check=False))


def flow_id():
    return output()["video_flow_id"]


# ---- readers -------------------------------------------------------------------------------

def gpu_reader(seconds, *args, name="gpu-reader"):
    """mxl-gpu-test gpu-reader for `seconds`: its per-second JSON lines and events."""
    out = docker("run", "--rm", "--name", PREFIX + name, "--label", "gpl=1", "--runtime", "nvidia", "--gpus", "all", "--user", "1000:1000",
                 "-v", f"{DOMAIN}:/mxg", "--entrypoint", "timeout", AGENT_IMAGE, "-s", "INT", str(seconds), "/opt/mxl-gpu/bin/mxl-gpu-test",
                 "gpu-reader", "--domain", "/mxg", "--flow", flow_id(), *args, check=False, timeout=seconds + 60)
    return [json.loads(line) for line in out.splitlines() if line.startswith("{")]


def gpu_reader_bg(seconds, *args, name="gpu-reader"):
    box = {}
    t = threading.Thread(target=lambda: box.setdefault("lines", gpu_reader(seconds, *args, name=name)))
    t.start()
    return t, box


def totals(lines, skip=2):
    """Sums of the per-second counters, the first `skip` seconds left out (the reader connects)."""
    keys = ["dev_ok", "fb_ok", "host_invalid", "overrun", "too_late", "missed", "corrupt", "host_same", "host_diff", "host_none"]
    per = [l for l in lines if "dev_ok" in l][skip:]
    t = {k: sum(l.get(k, 0) for l in per) for k in keys}
    t["seconds"] = len(per)
    t["imports"] = max([l.get("imports", 0) for l in lines if "imports" in l] or [0])
    t["generations"] = sorted({l["generation"] for l in lines if "generation" in l and l.get("ev") == "import"})
    t["events"] = [l for l in lines if l.get("ev") in ("import", "DIFFERS", "CORRUPT")][:12]
    p50 = [l["end_p50_ms"] for l in per if l.get("end_p50_ms", -1) >= 0]
    t["end_p50_ms"] = round(sorted(p50)[len(p50) // 2], 3) if p50 else None
    return t


def host_reader(seconds, every=1):
    out = docker("run", "--rm", "--name", PREFIX + "host-reader", "--label", "gpl=1", "--user", "1000:1000", "-v", f"{DOMAIN}:{DOMAIN}",
                 "--entrypoint", "/tmp/build/player_host_reader", BUILD_IMAGE, DOMAIN, flow_id(), str(seconds), "--every", str(every),
                 timeout=seconds + 60)
    return json.loads(out.strip().splitlines()[-1])


def record(name, value, ok):
    RESULTS[name] = {"ok": ok, **value} if isinstance(value, dict) else {"ok": ok, "value": value}
    print(("ok  " if ok else "BAD ") + name + ": " + json.dumps(value), flush=True)


# ---- the tests -----------------------------------------------------------------------------

def test_copy():
    start_playout(host="always")
    play("h264-" + str(SIZE[1]))
    wait_gpu()
    t = totals(gpu_reader(20, "--slots", "15", "--fallback", "off", "--verify", "host"))
    st = gpu_status()
    record("copy.h264.verify_host", t, t["host_same"] > 0 and t["host_diff"] == 0 and t["corrupt"] == 0)
    record("copy.slots", {"asked": 15, "ring": st.get("slots"), "grows": st.get("grows")}, st.get("slots", 0) >= 15 and st.get("grows") == 0)
    play("hevc10-" + str(SIZE[1]))
    time.sleep(1)
    t = totals(gpu_reader(15, "--slots", "15", "--fallback", "off", "--verify", "host"))
    record("copy.hevc10.verify_host", t, t["host_same"] > 0 and t["host_diff"] == 0 and t["corrupt"] == 0)
    st = gpu_status()
    record("copy.counters", st, st.get("grains_converted", 0) > 0)


def test_convert():
    clips()
    for name in (f"h264-{SIZE[1]}p.mp4", f"hevc-{SIZE[1]}p.mp4", f"hevc10-{SIZE[1]}p.mp4", "h264-720p.mp4"):
        out = docker("run", "--rm", "--label", "gpl=1", "--runtime", "nvidia", "--gpus", "all", "--user", "1000:1000", "-v", f"{WORK}:/work",
                     "--entrypoint", "/tmp/build/player_gpu_check", BUILD_IMAGE, f"/work/clips/{name}", "--format", FORMAT, "--frames", "300",
                     check=False, timeout=900)
        line = [l for l in out.splitlines() if l.startswith("{")]
        r = json.loads(line[-1]) if line else {"error": "no result (see the tool's stderr)"}
        record(f"convert.{name}", r, r.get("kept_on_gpu", 0) > 0 and r.get("identical") == r.get("compared") and r.get("compared", 0) > 0)


def test_ondemand():
    start_playout(host="on-demand")
    play("h264-" + str(SIZE[1]))
    wait_gpu()
    time.sleep(3)
    a = gpu_status()
    time.sleep(5)
    b = gpu_status()
    skipped = b["host_skipped"] - a["host_skipped"]
    written = b["host_written"] - a["host_written"]
    record("ondemand.no_reader", {"skipped_5s": skipped, "written_5s": written}, skipped > 200 and written == 0)
    # The UI's thumbnail of a picture that is only on the GPU (downloaded from the slot when asked).
    with urllib.request.urlopen(BASE + "/api/v1/outputs/0/thumbnail", timeout=10) as resp:
        jpeg = resp.read()
    info = http("GET", "/api/v1/info")
    record("ondemand.thumbnail", {"jpeg_bytes": len(jpeg), "gpu_device_bytes": info.get("gpu_device_bytes")}, len(jpeg) > 4000)
    r = host_reader(10)
    record("ondemand.core_reader", r, r["invalid_before_first_valid"] <= 1 and r["invalid_after_first_valid"] == 0 and r["valid"] > 400)
    time.sleep(2)
    c = gpu_status()
    time.sleep(3)
    d = gpu_status()
    record("ondemand.after_reader", {"skipped_3s": d["host_skipped"] - c["host_skipped"]}, d["host_skipped"] - c["host_skipped"] > 100)
    r = host_reader(10, every=10)
    record("ondemand.reader_1_in_10", r, r["invalid_before_first_valid"] <= 1 and r["invalid_after_first_valid"] == 0)
    # A GPU reader without fallback needs no host grains. mxl-gpu-test checks its own tag pattern
    # without --verify host (which reads the host grains): a grain it read from the slot and that
    # held to CheckGrain counts as "corrupt" (not the pattern), so received = corrupt and the
    # grains it did not get = missed - corrupt.
    time.sleep(1.5)  # the last core reader's demand window (1 s)
    a = gpu_status()
    t = totals(gpu_reader(10, "--slots", "15", "--fallback", "off"), skip=2)
    b = gpu_status()
    got = {"received": t["corrupt"], "not_received": t["missed"] - t["corrupt"], "too_late": t["too_late"], "overrun": t["overrun"],
           "host_skipped_meanwhile": b["host_skipped"] - a["host_skipped"], "host_written_meanwhile": b["host_written"] - a["host_written"]}
    record("ondemand.gpu_only_reader", got, got["received"] > 300 and got["not_received"] == 0 and got["host_written_meanwhile"] == 0)


def test_grow():
    start_playout(host="always")
    play("h264-" + str(SIZE[1]))
    wait_gpu()
    t1, box1 = gpu_reader_bg(20, "--slots", "15", "--fallback", "on", "--verify", "host", name="gpu-reader-15")
    time.sleep(6)
    t2 = totals(gpu_reader(12, "--slots", "20", "--fallback", "on", "--verify", "host", name="gpu-reader-20"))
    t1.join()
    t1 = totals(box1["lines"], skip=1)
    st = gpu_status()
    record("grow.ring", {"slots": st.get("slots"), "grows": st.get("grows"), "generation": st.get("generation")}, st.get("slots") == 20)
    # While the ring is re-made the reader falls back to host grains (mxl-gpu: about 4 grains);
    # mxl-gpu-test checks its own tag pattern on them, so they count as missed and "corrupt".
    record("grow.reader15", t1, len(t1["generations"]) >= 2 and t1["host_diff"] == 0 and t1["missed"] == t1["corrupt"] <= 6)
    record("grow.reader20", t2, t2["host_diff"] == 0 and t2["corrupt"] == 0 and t2["dev_ok"] > 300)


def test_sequence():
    start_playout(host="always")
    play("h264-" + str(SIZE[1]))
    wait_gpu()
    t, box = gpu_reader_bg(48, "--slots", "15", "--fallback", "off", "--verify", "host", name="gpu-reader-seq")
    time.sleep(4)
    steps = []

    def step(what, fn, wait=3.0):
        fn()
        steps.append(what)
        time.sleep(wait)

    step("cut to hevc", lambda: play("hevc-" + str(SIZE[1])))
    step("still", lambda: play("still"))
    step("black", lambda: playout({"action": "stop"}))
    step("h264 720p (scaled)", lambda: play("h264-720p"))
    step("pause", lambda: playout({"action": "pause"}))
    step("resume", lambda: playout({"action": "resume"}))
    step("mix to hevc10", lambda: play("hevc10-" + str(SIZE[1]), transition="mix", frames=25))
    step("loop off", lambda: playout({"action": "loop", "on": False}))
    step("burn-in on", lambda: http("PUT", "/api/v1/outputs/0/burnin", {"timecode": True, "label": True}))
    step("burn-in off", lambda: http("PUT", "/api/v1/outputs/0/burnin", {}))
    step("h264 again", lambda: play("h264-" + str(SIZE[1])))
    t.join()
    r = totals(box["lines"])
    st = gpu_status()
    record("sequence.every_grain", {**r, "steps": steps, "converted": st.get("grains_converted"), "uploaded": st.get("grains_uploaded"),
                                    "downloaded": st.get("frames_downloaded")},
           r["host_diff"] == 0 and r["corrupt"] == 0 and r["missed"] <= 2 and r["host_same"] > 1500)
    # A restart: the copy goes away and comes back (a new filler, a new generation).
    t, box = gpu_reader_bg(30, "--slots", "15", "--fallback", "on", "--verify", "host", name="gpu-reader-restart")
    time.sleep(5)
    docker("restart", "-t", "5", PLAYOUT)
    for _ in range(100):
        try:
            http("GET", "/api/v1/info")
            break
        except Exception:
            time.sleep(0.2)
    play("h264-" + str(SIZE[1]))
    t.join()
    lines = box["lines"]
    per = [l for l in lines if "dev_ok" in l]
    tail = per[-5:]
    r = totals(lines, skip=0)
    # The reader imports the new copy and gets every grain it asks for from it. Its own core reader
    # (--verify host) still maps the flow from before the restart (the playout re-creates its flows
    # at start), so each host read waits 2 periods and it asks for ~24 grains a second.
    record("restart.reader_recovers", {"imports": r["imports"], "generations": r["generations"], "host_diff": r["host_diff"],
                                       "per_second_dev_fb_missed": [(l["dev_ok"], l["fb_ok"], l["missed"]) for l in per]},
           r["imports"] >= 2 and len(r["generations"]) >= 2 and all(l["dev_ok"] > 0 and l["missed"] == 0 for l in tail) and r["host_diff"] == 0)
    t = totals(gpu_reader(10, "--slots", "15", "--fallback", "off", "--verify", "host", name="gpu-reader-after"))
    record("restart.new_reader", t, t["dev_ok"] >= 45 * t["seconds"] and t["host_diff"] == 0 and t["missed"] == 0)


def stats(seconds=20):
    """The playout's CPU (docker stats, %) and the GPU's PCIe traffic (nvidia-smi dmon, MB/s), averaged."""
    cpu = []
    dmon = subprocess.Popen(["nvidia-smi", "dmon", "-s", "t", "-c", str(seconds)], stdout=subprocess.PIPE, text=True)
    end = time.time() + seconds
    while time.time() < end:
        out = docker("stats", "--no-stream", "--format", "{{.CPUPerc}}", PLAYOUT)
        cpu.append(float(out.strip().rstrip("%")))
    rows = [l.split() for l in dmon.communicate()[0].splitlines() if l.strip() and not l.startswith("#")]
    rx = [float(r[1]) for r in rows if len(r) >= 3]
    tx = [float(r[2]) for r in rows if len(r) >= 3]
    avg = lambda v: round(sum(v) / len(v), 1) if v else None  # noqa: E731
    return {"cpu_pct": avg(cpu), "pcie_rx_MBps": avg(rx), "pcie_tx_MBps": avg(tx)}


def stats_baseline(seconds):
    """The GPU's PCIe traffic without the playout (other functions on the host)."""
    rows = [l.split() for l in sh(["nvidia-smi", "dmon", "-s", "t", "-c", str(seconds)]).splitlines() if l.strip() and not l.startswith("#")]
    rx = [float(r[1]) for r in rows if len(r) >= 3]
    tx = [float(r[2]) for r in rows if len(r) >= 3]
    return {"pcie_rx_MBps": round(sum(rx) / len(rx), 1), "pcie_tx_MBps": round(sum(tx) / len(tx), 1)}


def test_load():
    out = {}
    stop(PLAYOUT)
    time.sleep(2)
    b = stats_baseline(15)
    out["baseline (no playout)"] = b
    print("baseline", b, flush=True)
    for mode, host in (("off", "on-demand"), ("auto", "on-demand"), ("auto", "always")):
        start_playout(gpu_flows=mode, host=host)
        play("h264-" + str(SIZE[1]))
        if mode == "auto":
            wait_gpu()
        time.sleep(5)
        m0 = output()
        st = stats(20)
        m1 = output()
        out[f"{mode}/{host}"] = {**st, "decoder": m1.get("decoder"), "stream_missed": m1["stream_missed"] - m0["stream_missed"],
                                 "underruns": m1["underruns"] - m0["underruns"], "gpu_flow": m1.get("gpu_flow", {}).get("state")}
        print(mode, host, out[f"{mode}/{host}"], flush=True)
    record(f"load.{FORMAT}", out, True)


def main():
    what = [a for a in sys.argv[1:] if not a.startswith("--") and a not in (FORMAT,)] or ["all"]
    sh(f"sudo install -d -o 1000 -g 1000 -m 2775 {DOMAIN}")
    WORK.mkdir(parents=True, exist_ok=True)
    tests = {"copy": test_copy, "convert": test_convert, "ondemand": test_ondemand, "grow": test_grow, "sequence": test_sequence, "load": test_load}
    try:
        for name in (list(tests) if "all" in what else what):
            tests[name]()
    finally:
        stop(PLAYOUT)
        for c in docker("ps", "-aq", "--filter", "label=gpl=1", check=False).split():
            docker("rm", "-f", c, check=False)
    print(json.dumps(RESULTS, indent=1))
    bad = [k for k, v in RESULTS.items() if not v["ok"]]
    if bad:
        raise SystemExit("failed: " + ", ".join(bad))


if __name__ == "__main__":
    main()
