#!/usr/bin/env python3
"""Jog/scratch test for b2b-engine on the null backend.

Semantics under test (established from the page code):
  - jog {active, scratch, hand}: hand is a signed rate in
    track-seconds per second; jogTouch sends hand:0 (record held).
  - scratch: audible rate == hand. Position freezes when hand == 0,
    follows the hand otherwise, and resumes at the transport rate on
    release (anchored event emitted).
  - non-scratch (bend): rate == transport rate * (1 + hand); a bend
    event reports the coefficient.
"""
import json
import math
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_graph import Framer, Tap, drain, deck_pos, send, sine_track, \
    patch_track

BIN = sys.argv[1] if len(sys.argv) > 1 else "./b2b-engine"
RATE = 48000


def last_pos(events, deck=0):
    ps = [p for p, _ in deck_pos(events, deck) if p is not None]
    return ps[-1] if ps else None


def main():
    env = dict(os.environ, B2B_ENGINE_BACKEND="null")
    proc = subprocess.Popen(
        [BIN, "--channels", "2"], stdin=subprocess.PIPE,
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=env)
    f = Framer(proc.stdout)
    tap = Tap()
    failures = []

    def check(name, cond, extra=""):
        print(("PASS" if cond else "FAIL"), name, extra)
        if not cond:
            failures.append(name)

    ev = f.next_event(3.0)
    check("hello", ev is not None and ev[0].get("t") == "hello")

    left, right = sine_track(seconds=4.0)
    send(proc, {"t": "alloc", "deck": 0, "id": 7, "frames": len(left),
                "rate": RATE})
    patch_track(proc, 0, 7, left, right)
    send(proc, {"t": "route", "deckChannel": [0, 1, 2, 3],
                "outChannels": 2, "phonesPair": 1, "mainsPair": 0})
    send(proc, {"t": "transport", "deck": 0, "pos": 0.0, "rate": 1.0,
                "playing": True})
    events = []
    drain(f, tap, 0.8, events)
    p_play = last_pos(events)
    check("playing before grab", p_play is not None and p_play > 0.3,
          f"pos={p_play}")

    # --- grab and hold: position must freeze --------------------------
    send(proc, {"t": "jog", "deck": 0, "active": True, "scratch": True,
                "hand": 0.0})
    events = []
    drain(f, tap, 0.25, events)  # let the brake settle
    p_hold0 = last_pos(events)
    events = []
    drain(f, tap, 0.5, events)
    p_hold1 = last_pos(events)
    check("scratch hold freezes position",
          p_hold0 is not None and p_hold1 is not None and
          abs(p_hold1 - p_hold0) < 0.05,
          f"{p_hold0} -> {p_hold1}")

    # --- scratch forward at 2x ----------------------------------------
    send(proc, {"t": "jog", "deck": 0, "active": True, "hand": 2.0})
    events = []
    drain(f, tap, 0.3, events)
    p_s0 = last_pos(events)
    t0 = time.monotonic()
    events = []
    drain(f, tap, 0.5, events)
    p_s1 = last_pos(events)
    wall = time.monotonic() - t0
    rate_meas = (p_s1 - p_s0) / wall if p_s0 is not None else 0
    check("scratch hand=2 -> position rate ~2x",
          1.2 < rate_meas < 2.8, f"rate={rate_meas:.2f}")
    now = time.monotonic()
    check("tap non-silent while scratching",
          tap.peak_between(now - 0.4, now) > 0.1,
          f"peak={tap.peak_between(now - 0.4, now):.3f}")

    # --- scratch backwards ---------------------------------------------
    send(proc, {"t": "jog", "deck": 0, "active": True, "hand": -1.0})
    events = []
    drain(f, tap, 0.3, events)
    p_b0 = last_pos(events)
    events = []
    drain(f, tap, 0.4, events)
    p_b1 = last_pos(events)
    check("scratch hand=-1 -> position decreases",
          p_b0 is not None and p_b1 is not None and p_b1 < p_b0 - 0.15,
          f"{p_b0} -> {p_b1}")

    # --- release (deadStop): resume at transport rate, anchored event --
    send(proc, {"t": "jog", "deck": 0, "active": False, "scratch": True,
                "deadStop": True})
    events = []
    drain(f, tap, 0.3, events)
    anchored = [o for o in events
                if o.get("t") == "deck" and o.get("r") == "anchored"]
    check("release emits deck anchored event", len(anchored) >= 1,
          f"{anchored[:1]}")
    p_r0 = last_pos(events)
    t0 = time.monotonic()
    events = []
    drain(f, tap, 0.5, events)
    p_r1 = last_pos(events)
    wall = time.monotonic() - t0
    rate_meas = (p_r1 - p_r0) / wall if p_r0 is not None else 0
    check("after release position advances at ~1x",
          0.6 < rate_meas < 1.5, f"rate={rate_meas:.2f}")

    # --- bend: non-scratch jog scales the rate, emits bend event -------
    send(proc, {"t": "jog", "deck": 0, "active": True, "scratch": False,
                "hand": 0.0})
    events = []
    drain(f, tap, 0.25, events)
    send(proc, {"t": "jog", "deck": 0, "active": True, "hand": 0.5})
    events = []
    drain(f, tap, 0.25, events)
    bends = [o for o in events
             if o.get("t") == "deck" and o.get("r") == "bend"]
    check("bend event emitted with k=0.5",
          any(abs(o.get("k", 0) - 0.5) < 1e-9 for o in bends),
          f"{bends[:2]}")
    p_n0 = last_pos(events)
    t0 = time.monotonic()
    events = []
    drain(f, tap, 0.5, events)
    p_n1 = last_pos(events)
    wall = time.monotonic() - t0
    rate_meas = (p_n1 - p_n0) / wall if p_n0 is not None else 0
    check("bend hand=0.5 -> position rate ~1.5x",
          1.05 < rate_meas < 1.95, f"rate={rate_meas:.2f}")
    send(proc, {"t": "jog", "deck": 0, "active": False, "scratch": False})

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
