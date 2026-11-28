#!/usr/bin/env python3
"""Resampling quality + internal latency test (Phase 3 superiority):
  - A 9 kHz sine played at rate 1.5 through the deck resampler (the
    fractional offset cycles, so interpolation error shows up as
    distortion): measure distortion (total RMS vs fundamental) of
    the engine's windowed-sinc interpolation and compare against a
    Python linear-interpolation baseline rendered from the same
    source — the sinc path must be dramatically cleaner. (At a
    constant offset both are LTI and distortion-free, which is why
    the rate must differ from 1.)
  - Internal render latency: frames between the last pos report
    before a transport start and the first non-silent tap sample —
    the engine's command->tap pipeline depth (bounded, printed).
"""
import json
import math
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_graph import Framer, send, patch_track

BIN = sys.argv[1] if len(sys.argv) > 1 else "./b2b-engine"
RATE = 48000
FREQ = 9000.0


def goertzel(samples, freq):
    n = len(samples)
    if n == 0:
        return 0.0
    w = 2 * math.pi * freq / RATE
    coeff = 2 * math.cos(w)
    s1 = s2 = 0.0
    for x in samples:
        s0 = x + coeff * s1 - s2
        s2 = s1
        s1 = s0
    return math.sqrt(max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / n


def main():
    env = dict(os.environ, B2B_ENGINE_BACKEND="null")
    proc = subprocess.Popen(
        [BIN, "--channels", "2"], stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
    f = Framer(proc.stdout)
    failures = []

    def check(name, cond, extra=""):
        print(("PASS" if cond else "FAIL"), name, extra)
        if not cond:
            failures.append(name)

    ev = f.next_event(3.0)
    check("hello", ev is not None and ev[0].get("t") == "hello")
    send(proc, {"t": "route", "deckChannel": [0, 1, 2, 3],
                "outChannels": 2, "phonesPair": 1, "mainsPair": 0})
    send(proc, {"t": "param", "node": "strip0", "name": "fader",
                "op": "value", "value": 1.0})

    n = RATE * 2
    src = [0.8 * math.sin(2 * math.pi * FREQ * i / RATE) for i in range(n)]
    send(proc, {"t": "alloc", "deck": 0, "id": 7, "frames": n,
                "rate": RATE})
    patch_track(proc, 0, 7, src, src)

    # Collect tap blocks, tracking the frame at the transport send.
    blocks = []       # (at_frame, [programme L samples])
    last_pos_frame = [0]

    def collect(seconds):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            ev = f.next_event(timeout=max(0.05, end - time.monotonic()))
            if ev is None:
                break
            obj, payload = ev
            if obj.get("t") == "pos":
                last_pos_frame[0] = obj.get("frame", 0)
            elif obj.get("t") == "tap" and payload is not None:
                vals = struct.unpack("<%df" % (len(payload) // 4), payload)
                blocks.append((obj.get("at", 0),
                                 [vals[i * 4] for i in range(obj["frames"])]))

    collect(0.4)
    frame_at_send = last_pos_frame[0]
    # Half-sample offset start: every output sample is interpolated.
    send(proc, {"t": "transport", "deck": 0, "pos": 0.5 / RATE,
                "rate": 1.0, "playing": True})
    blocks.clear()
    collect(1.2)

    # Internal latency: first non-silent tap sample after the send.
    latency = None
    for at, prog in blocks:
        for j, v in enumerate(prog):
            if abs(v) > 0.05:
                latency = (at + j) - frame_at_send
                break
        if latency is not None:
            break
    check("command->tap latency bounded (< 200 ms)",
          latency is not None and 0 <= latency < RATE // 5,
          f"latency={latency} frames "
          f"({(latency or 0) * 1000 // RATE} ms)")

    # Distortion at rate 1.5 (fractional offsets cycle): fundamental
    # moves to FREQ*1.5; interpolation images land elsewhere.
    send(proc, {"t": "transport", "deck": 0, "pos": 0.0,
                "rate": 1.5, "playing": True})
    blocks.clear()
    collect(1.2)
    steady = []
    for _, prog in blocks[len(blocks) // 2:]:
        steady += prog
    steady = steady[:RATE // 2]
    fund = goertzel(steady, FREQ * 1.5)  # = A/2 for a sine of amplitude A
    total = math.sqrt(sum(x * x for x in steady) / max(1, len(steady)))
    fund_rms = fund * 2 / math.sqrt(2)  # A/sqrt(2)
    resid = math.sqrt(max(0.0, total * total - fund_rms * fund_rms))
    eng_db = 20 * math.log10(max(resid, 1e-9) / max(fund_rms, 1e-9))

    # Python linear-interpolation baseline at the same rate.
    base = []
    for i in range(len(steady)):
        pos = i * 1.5
        i0 = int(pos)
        frac = pos - i0
        a = src[i0] if i0 < len(src) else 0.0
        b = src[i0 + 1] if i0 + 1 < len(src) else 0.0
        base.append(a + (b - a) * frac)
    fund_b = goertzel(base, FREQ * 1.5) * 2 / math.sqrt(2)
    total_b = math.sqrt(sum(x * x for x in base) / len(base))
    resid_b = math.sqrt(max(0.0, total_b * total_b - fund_b * fund_b))
    base_db = 20 * math.log10(max(resid_b, 1e-9) / max(fund_b, 1e-9))

    check("sinc resampler distortion < -45 dB", eng_db < -45,
          f"engine={eng_db:.1f} dB")
    check("sinc beats linear baseline by > 15 dB", eng_db < base_db - 15,
          f"engine={eng_db:.1f} dB linear={base_db:.1f} dB")

    send(proc, {"t": "quit"})
    try:
        rc = proc.wait(timeout=3)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = -99
    check("exit code 0 on quit", rc == 0, f"rc={rc}")

    print()
    print(len(failures), "failure(s)")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
