"""
PrepBud - try every Orpheus voice with the same quiz line, so you can pick one.

    $env:GROQ_API_KEY="gsk_..."
    python voices_test.py                 # all voices, plays each one (Windows)
    python voices_test.py --no-play       # just save the WAVs to out/
    python voices_test.py diana austin    # only these voices

Each voice is checked the same way the ESP32 will see it: HTTP status, sample rate,
bit depth, channels and where the PCM data starts. A voice is only usable on the device
if it gives 24000 Hz / 16-bit / mono like troy (otherwise the playback code needs changes).
"""

import argparse
import os
import sys
import time

import requests

import groq_test as g

VOICES = ["troy", "autumn", "diana", "hannah", "austin", "daniel"]
LINE = ("Right. Slow start doubles the window every round trip. "
        "Question 2: what happens when a packet is lost?")


def play(path):
    try:
        import winsound
        winsound.PlaySound(path, winsound.SND_FILENAME)
    except ImportError:
        print(f"       (open {path} to listen)")


def try_voice(voice):
    body = {"model": g.TTS_MODEL, "voice": voice, "input": LINE, "response_format": "wav"}
    t0 = time.time()
    try:
        r = requests.post(f"{g.API}/audio/speech", headers=g.AUTH, json=body, timeout=30)
    except requests.RequestException as e:
        return None, f"network error: {e}"
    dt = time.time() - t0
    if r.status_code != 200:
        return None, f"HTTP {r.status_code}: {r.text[:200]}"
    info = g.inspect_wav(r.content)
    path = os.path.join(g.OUT, f"voice_{voice}.wav")
    with open(path, "wb") as f:
        f.write(g.fix_wav_sizes(r.content, info))
    secs = info["data_bytes"] / (info["rate"] * info["channels"] * info["bits"] // 8)
    same = (info["rate"], info["bits"], info["channels"]) == (24000, 16, 1)
    msg = (f"{dt:4.2f}s  {info['rate']} Hz {info['bits']}-bit {info['channels']}ch  "
           f"data@{info['data_offset']}  {secs:4.1f}s audio  "
           + ("OK for device" if same else "DIFFERENT FORMAT"))
    return path, msg


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("voices", nargs="*", default=VOICES)
    ap.add_argument("--no-play", action="store_true")
    args = ap.parse_args()

    print(f"Model {g.TTS_MODEL}\nLine: {LINE}\n")
    results = {}
    for v in args.voices:
        path, msg = try_voice(v)
        results[v] = path is not None
        print(f"  {v:<7} {'PASS' if path else 'FAIL'}  {msg}")
        if path and not args.no_play:
            play(path)

    ok = [v for v, good in results.items() if good]
    print(f"\n{len(ok)}/{len(results)} voices work: {', '.join(ok) or 'none'}")
    print("To use one: set TTS_VOICE in groq_test.py, and TTS_VOICE in the firmware later.")
    sys.exit(0 if len(ok) == len(results) else 1)


if __name__ == "__main__":
    main()
