#!/usr/bin/env python3
"""CPU integration of a clip's audio map: plays a 4-channel clip (a tone at 0.5 on channel 1, at 0.1 on
channel 3, the others silent) and a mono clip on an output of 4 channels, and reads where the sound is
from the output's meters: as it is, swapped, one channel on both sides at -6 dB, channel 3 taken as
channel 1, and back. A mono clip plays on channels 1 and 2. A change of the map is heard while the
clip plays, without a conversion. PLAYOUT_CONVERT=1 and PLAYOUT_STREAM=1 as in playout.py."""

import os
import subprocess
import sys
import time
from pathlib import Path

os.environ.setdefault("PLAYER_BASE", "http://127.0.0.1:18170")
sys.path.insert(0, str(Path(__file__).resolve().parent))
import playout as p  # noqa: E402  (http, upload, wait_state, the binary and the mode)


def tone_clip(path, channels):
    """A 2 s clip, black, with `channels` (list of amplitudes, 0 for silence) of a 1 kHz tone, PCM."""
    expr = "|".join(f"{a}*sin(2*PI*1000*t)" for a in channels)
    subprocess.check_call(
        ["ffmpeg", "-hide_banner", "-y", "-f", "lavfi", "-i", f"color=c=black:s=320x180:r={p.FPS}:d=2",
         "-f", "lavfi", "-i", f"aevalsrc={expr}:s=48000:d=2", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-g", "1",
         "-c:a", "pcm_s16le", str(path)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def peaks(settle=0.4, reads=12):
    """The highest peak of each output channel over `reads` grains, after `settle` s."""
    time.sleep(settle)
    best = None
    for _ in range(reads):
        got = p.http("GET", "/api/v1/outputs/0/meters")["peaks"]
        best = got if best is None else [max(a, b) for a, b in zip(best, got)]
        time.sleep(0.04)
    return [round(x, 3) for x in best]


def expect(name, got, want, tol=0.03):
    ok = all(abs(g - w) <= tol for g, w in zip(got, want))
    print(f"{'ok ' if ok else 'BAD'} {name}: {got} (want {want})")
    if not ok:
        raise SystemExit(f"{name}: {got}, want {want}")


def set_map(item, m):
    p.http("PATCH", f"/api/v1/library/{item['id']}", {"audio_map": m})


def main():
    work = Path("/tmp/lm-playout-audiomap" + ("-stream" if p.STREAM else "-convert" if p.CONVERT else ""))
    subprocess.call(["rm", "-rf", str(work)])
    work.mkdir(parents=True)
    quad, mono = work / "quad.mkv", work / "mono.mkv"
    tone_clip(quad, [0.5, 0, 0.1, 0])
    tone_clip(mono, [0.5])

    env = os.environ.copy()
    env.update({
        "PLAYER_FORMAT": "720p25",
        "PLAYER_OUTPUTS": "1",
        "PLAYER_AUDIO_CHANNELS": "4",
        "PLAYER_LIBRARY_DIR": str(work / "lib"),
        "PLAYER_STATE": str(work / "state.json"),
        "PLAYER_FONT_DIR": str(p.ROOT / "assets" / "fonts"),
        "PLAYER_WEB_ROOT": str(p.ROOT / "web" / "dist"),
        "PLAYER_RAM_CLIP_MAX_S": "0" if p.STREAM else "20",
        "MXL_OUTPUT_DOMAIN_DIR": str(work / "domain"),
        "NMOS_SEED": "int-audiomap",
        "WEB_PORT": str(p.PORT),
        "NMOS_PORT": str(p.PORT + 1),
    })
    log = open(work / "player.log", "w")
    proc = subprocess.Popen([str(p.BIN), "--config", str(work / "missing.json")], env=env, stdout=log, stderr=subprocess.STDOUT)
    try:
        deadline = time.time() + 10
        while True:
            try:
                if p.http("GET", "/livez") == b"ok\n":
                    break
            except Exception:
                pass
            if time.time() > deadline:
                raise SystemExit("player did not start")
            time.sleep(0.1)

        q = p.upload(quad)
        m = p.upload(mono)
        p.playout({"action": "cue", "item_id": q["id"], "end": "loop", "take": True})
        p.wait_state("playing")
        expect("as it is", peaks(), [0.5, 0, 0.1, 0])
        set_map(q, [{"out": 1, "in": 2}, {"out": 2, "in": 1}])
        expect("swapped (R/L), 3 and 4 not mapped", peaks(), [0, 0.5, 0, 0])
        set_map(q, [{"out": 1, "in": 1, "gain_db": -6.0206}, {"out": 2, "in": 1, "gain_db": -6.0206}])
        expect("channel 1 on both at -6 dB (L/L)", peaks(), [0.25, 0.25, 0, 0])
        set_map(q, [{"out": 1, "in": 3}, {"out": 2, "in": 3}])
        expect("channel 3 taken as 1 and 2", peaks(), [0.1, 0.1, 0, 0])
        set_map(q, None)
        expect("back to as it is", peaks(), [0.5, 0, 0.1, 0])

        p.playout({"action": "cue", "item_id": m["id"], "end": "loop", "take": True})
        time.sleep(0.5)
        expect("a mono clip on 1 and 2", peaks(), [0.5, 0.5, 0, 0])
        set_map(m, [{"out": 1, "in": 1}])
        expect("a mono clip mapped to 1 only", peaks(), [0.5, 0, 0, 0])
        item = p.http("GET", f"/api/v1/library/{q['id']}")
        assert item["audio_map"] is None, item["audio_map"]
        print("audio map: all good")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    main()
