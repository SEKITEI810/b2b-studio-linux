#!/usr/bin/env python3
"""Worklet DSP test (Phase 3): channel strip (fader law, EQ kill),
master isolator, master limiter, send FX (plate tail), beat FX echo.

All DSP semantics come from the page's own worklets
(worklets/dj-engine.js); see src/dsp.hpp. Runs on the null backend.
"""
import json
import math
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_graph import Framer, Tap, drain, send, sine_track, patch_track

BIN = sys.argv[1] if len(sys.argv) > 1 else "./b2b-engine"
RATE = 48000


def param(proc, node, name, value):
    send(proc, {"t": "param", "node": node, "name": name, "op": "value",
                "value": value})


def gain(proc, node, value):
    send(proc, {"t": "param", "node": node, "name": "gain", "op": "value",
                "value": value})


def load_track(proc, freq, seconds=3.0, amp=0.5, tid=7):
    left, right = sine_track(seconds=seconds, freq=freq, amp=amp)
    send(proc, {"t": "alloc", "deck": 0, "id": tid, "frames": len(left),
                "rate": RATE})
    patch_track(proc, 0, tid, left, right)
    send(proc, {"t": "transport", "deck": 0, "pos": 0.0, "rate": 1.0,
                "playing": True})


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
    send(proc, {"t": "route", "deckChannel": [0, 1, 2, 3],
                "outChannels": 2, "phonesPair": 1, "mainsPair": 0})

    # --- strip fader law: fader 0 (the descriptor default) silences,
    # fader 1 passes the tone at ~unity (trim .5 -> 0 dB).
    load_track(proc, 1000.0)
    events = []
    drain(f, tap, 0.6, events)
    now = time.monotonic()
    check("strip fader default 0 -> silence",
          tap.peak_between(now - 0.4, now) < 0.02,
          f"peak={tap.peak_between(now - 0.4, now):.3f}")
    param(proc, "strip0", "fader", 1.0)
    events = []
    drain(f, tap, 0.6, events)
    now = time.monotonic()
    pk = tap.peak_between(now - 0.4, now)
    check("strip fader 1 -> tone passes ~0.5", 0.3 < pk < 0.75,
          f"peak={pk:.3f}")

    # --- strip EQ: kill the low band on a 100 Hz tone.
    load_track(proc, 100.0, tid=8)
    events = []
    drain(f, tap, 0.6, events)
    now = time.monotonic()
    base = tap.peak_between(now - 0.4, now)
    param(proc, "strip0", "eqLo", 0.0)
    events = []
    drain(f, tap, 0.6, events)
    now = time.monotonic()
    killed = tap.peak_between(now - 0.4, now)
    check("strip eqLo kill attenuates 100 Hz > 50%",
          base > 0.2 and killed < base * 0.5,
          f"{base:.3f} -> {killed:.3f}")
    param(proc, "strip0", "eqLo", 0.5)

    # --- master isolator: kill lo on the same 100 Hz tone.
    param(proc, "iso", "on", 1.0)
    param(proc, "iso", "lo", 0.0)
    events = []
    drain(f, tap, 0.6, events)
    now = time.monotonic()
    iso_killed = tap.peak_between(now - 0.4, now)
    check("iso lo kill attenuates 100 Hz > 50%",
          iso_killed < base * 0.5, f"{base:.3f} -> {iso_killed:.3f}")
    param(proc, "iso", "on", 0.0)
    param(proc, "iso", "lo", 0.5)

    # --- limiter: drive the programme past the 0.98 ceiling.
    load_track(proc, 1000.0, amp=0.9, tid=9)
    send(proc, {"t": "gain", "deck": 0, "value": 3.0})
    events = []
    drain(f, tap, 0.8, events)
    now = time.monotonic()
    pk = tap.peak_between(now - 0.5, now)
    lims = [o for o in events if o.get("t") == "lim"]
    gr_max = max((o.get("gr", 0) for o in lims), default=0)
    check("limiter caps programme <= ~1.02", pk <= 1.02, f"peak={pk:.3f}")
    check("limiter reports gain reduction", gr_max > 0.5,
          f"gr={gr_max:.2f} dB")
    send(proc, {"t": "gain", "deck": 0, "value": 1.0})

    # --- send FX plate: tail rings after the source stops.
    gain(proc, "sendPost0", 1.0)
    param(proc, "sendFx", "type", 3.0)   # plate
    param(proc, "sendFx", "time", 0.7)   # long RT60
    events = []
    drain(f, tap, 0.7, events)          # let the plate fill
    send(proc, {"t": "transport", "deck": 0, "playing": False})
    events = []
    drain(f, tap, 0.25, events)          # direct sound dies
    t0 = time.monotonic()
    events = []
    drain(f, tap, 0.45, events)
    tail = tap.peak_between(t0 + 0.05, t0 + 0.4)
    check("plate reverb tail after stop", tail > 0.01,
          f"tail peak={tail:.3f}")
    param(proc, "sendFx", "type", -1.0)
    gain(proc, "sendPost0", 0.0)

    # --- beat FX: grid-synced echo repeats a burst after it ends.
    send(proc, {"t": "grid", "phase": 0.0, "bps": 2.0})
    gain(proc, "fxSend0", 1.0)
    param(proc, "fx", "fx", 1.0)
    param(proc, "fx", "beats", 1.0)      # 1 beat @ 2 bps = 500 ms
    param(proc, "fx", "depth", 0.8)
    param(proc, "fx", "on", 1.0)
    load_track(proc, 1000.0, amp=0.5, tid=10)
    events = []
    drain(f, tap, 0.35, events)
    send(proc, {"t": "transport", "deck": 0, "playing": False})
    events = []
    drain(f, tap, 0.3, events)           # direct + first repeats decay
    t0 = time.monotonic()
    events = []
    drain(f, tap, 0.5, events)
    echo = tap.peak_between(t0, t0 + 0.45)
    check("beat FX echo audible after burst", echo > 0.015,
          f"echo peak={echo:.3f}")
    param(proc, "fx", "on", 0.0)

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
