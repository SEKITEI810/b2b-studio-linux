#!/usr/bin/env python3
"""Master tempo / key test (Phase 3): WSOLA time-stretch in the deck
renderer. Verifies:
  - rate 1.5 without MT: position advances 1.5x, pitch follows (660 Hz)
  - rate 1.5 with MT: position advances 1.5x, pitch stays (440 Hz),
    and a deck `studio` event reports the engagement
  - key +12 with MT at rate 1: pitch doubles (880 Hz), position 1x
Pitch is measured with a Goertzel filter over the tap programme.
"""
import json
import math
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_graph import Framer, drain, deck_pos, send, sine_track, \
    patch_track

BIN = sys.argv[1] if len(sys.argv) > 1 else "./b2b-engine"
RATE = 48000


class RawTap:
    """Collects programme-L samples from tap blocks."""

    def __init__(self):
        self.blocks = []  # (at_frame, [samples])

    def feed(self, obj, payload):
        if obj.get("t") != "tap" or payload is None:
            return
        vals = struct.unpack("<%df" % (len(payload) // 4), payload)
        prog = [vals[i * 4] for i in range(obj["frames"])]
        self.blocks.append((obj.get("at", 0), prog))

    def window(self, seconds):
        """Last `seconds` of programme samples (concatenated)."""
        need = int(seconds * RATE)
        out = []
        for _, prog in reversed(self.blocks):
            out = prog + out
            if len(out) >= need:
                break
        return out[-need:]


def goertzel(samples, freq):
    n = len(samples)
    if n == 0:
        return 0.0
    w = 2 * math.pi * freq / RATE
    cw = math.cos(w)
    coeff = 2 * cw
    s0 = s1 = s2 = 0.0
    for x in samples:
        s0 = x + coeff * s1 - s2
        s2 = s1
        s1 = s0
    return math.sqrt(max(0.0, s1 * s1 + s2 * s2 - coeff * s1 * s2)) / n


def last_pos(events, deck=0):
    ps = [p for p, _ in deck_pos(events, deck) if p is not None]
    return ps[-1] if ps else None


def main():
    env = dict(os.environ, B2B_ENGINE_BACKEND="null")
    proc = subprocess.Popen(
        [BIN, "--channels", "2"], stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
    f = Framer(proc.stdout)
    tap = RawTap()
    failures = []

    def check(name, cond, extra=""):
        print(("PASS" if cond else "FAIL"), name, extra)
        if not cond:
            failures.append(name)

    def drain2(seconds):
        events = []
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            ev = f.next_event(timeout=max(0.05, end - time.monotonic()))
            if ev is None:
                break
            obj, payload = ev
            tap.feed(obj, payload)
            events.append(obj)
        return events

    ev = f.next_event(3.0)
    check("hello", ev is not None and ev[0].get("t") == "hello")
    send(proc, {"t": "route", "deckChannel": [0, 1, 2, 3],
                "outChannels": 2, "phonesPair": 1, "mainsPair": 0})
    send(proc, {"t": "param", "node": "strip0", "name": "fader",
                "op": "value", "value": 1.0})
    left, right = sine_track(seconds=6.0, freq=440.0, amp=0.5)
    send(proc, {"t": "alloc", "deck": 0, "id": 7, "frames": len(left),
                "rate": RATE})
    patch_track(proc, 0, 7, left, right)

    # --- A: rate 1.5, no MT -> pitch 660
    send(proc, {"t": "transport", "deck": 0, "pos": 0.0, "rate": 1.5,
                "playing": True})
    drain2(0.7)
    t0 = time.monotonic()
    ev2 = drain2(0.6)
    wall = time.monotonic() - t0
    ps = [p for p, _ in deck_pos(ev2, 0) if p is not None]
    rate_meas = (ps[-1] - ps[0]) / wall if len(ps) > 1 else 0
    check("rate 1.5 position rate ~1.5", 1.2 < rate_meas < 1.8,
          f"rate={rate_meas:.2f}")
    w = tap.window(0.4)
    g440, g660 = goertzel(w, 440), goertzel(w, 660)
    check("no MT: pitch follows tempo (660 > 440)", g660 > g440 * 1.5,
          f"440={g440:.3f} 660={g660:.3f}")

    # --- B: MT on at rate 1.5 -> pitch stays 440, studio event fires
    send(proc, {"t": "mt", "deck": 0, "on": True})
    events = drain2(0.8)
    studio = [o for o in events
              if o.get("t") == "deck" and o.get("r") == "studio" and
              o.get("on")]
    check("studio event on MT engagement", len(studio) >= 1,
          f"{studio[:1]}")
    t0 = time.monotonic()
    ev2 = drain2(0.6)
    wall = time.monotonic() - t0
    ps = [p for p, _ in deck_pos(ev2, 0) if p is not None]
    rate_meas = (ps[-1] - ps[0]) / wall if len(ps) > 1 else 0
    check("MT: position rate still ~1.5", 1.2 < rate_meas < 1.8,
          f"rate={rate_meas:.2f}")
    w = tap.window(0.4)
    g440, g660 = goertzel(w, 440), goertzel(w, 660)
    check("MT: pitch preserved (440 > 660)", g440 > g660 * 1.5,
          f"440={g440:.3f} 660={g660:.3f}")

    # --- C: key +12 at rate 1 -> pitch 880, position 1x
    send(proc, {"t": "transport", "deck": 0, "pos": 0.5, "rate": 1.0,
                "playing": True})
    send(proc, {"t": "key", "deck": 0, "semis": 12})
    drain2(0.8)
    t0 = time.monotonic()
    ev2 = drain2(0.6)
    wall = time.monotonic() - t0
    ps = [p for p, _ in deck_pos(ev2, 0) if p is not None]
    rate_meas = (ps[-1] - ps[0]) / wall if len(ps) > 1 else 0
    check("key: position rate ~1.0", 0.75 < rate_meas < 1.25,
          f"rate={rate_meas:.2f}")
    w = tap.window(0.4)
    g440, g880 = goertzel(w, 440), goertzel(w, 880)
    check("key +12: pitch doubles (880 > 440)", g880 > g440 * 1.5,
          f"440={g440:.3f} 880={g880:.3f}")
    send(proc, {"t": "key", "deck": 0, "semis": 0})
    send(proc, {"t": "mt", "deck": 0, "on": False})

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
