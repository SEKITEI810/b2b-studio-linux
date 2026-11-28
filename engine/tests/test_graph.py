#!/usr/bin/env python3
"""Graph/playback test for b2b-engine (milestones M5-M8) on the null
backend: alloc/patch a synthetic sine track, drive transport/param/mute
and assert on pos.decks and the real tap audio.
"""
import json
import math
import os
import select
import struct
import subprocess
import sys
import time

BIN = sys.argv[1] if len(sys.argv) > 1 else "./b2b-engine"
RATE = 48000


class Framer:
    def __init__(self, fd):
        self.fd = fd
        self.buf = b""
        self.pending = None

    def poll(self, timeout):
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return False
        chunk = self.fd.read1(65536)
        if not chunk:
            raise EOFError("engine stdout closed")
        self.buf += chunk
        return True

    def next_event(self, timeout=2.0):
        deadline = time.monotonic() + timeout
        while True:
            if self.pending is not None:
                obj, need = self.pending
                if len(self.buf) >= need:
                    payload = self.buf[:need]
                    self.buf = self.buf[need:]
                    self.pending = None
                    return obj, payload
            else:
                nl = self.buf.find(b"\n")
                if nl >= 0:
                    line = self.buf[:nl]
                    self.buf = self.buf[nl + 1:]
                    obj = json.loads(line.decode("utf-8"))
                    if obj.get("t") == "tap":
                        self.pending = (obj, obj["frames"] * 16)
                    elif obj.get("t") == "mic":
                        self.pending = (obj, obj["frames"] * 4)
                    else:
                        return obj, None
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            if not self.poll(left):
                return None


class Tap:
    """Collects tap peaks over wall-clock windows."""

    def __init__(self):
        self.samples = []  # (t, peak)

    def feed(self, obj, payload):
        if obj.get("t") != "tap" or payload is None:
            return
        vals = struct.unpack("<%df" % (len(payload) // 4), payload)
        peak = max((abs(v) for v in vals), default=0.0)
        self.samples.append((time.monotonic(), peak))

    def peak_between(self, t0, t1):
        return max((p for t, p in self.samples if t0 <= t <= t1),
                   default=0.0)


def drain(f, tap, seconds, store):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        ev = f.next_event(timeout=max(0.05, end - time.monotonic()))
        if ev is None:
            break
        obj, payload = ev
        tap.feed(obj, payload)
        store.append(obj)


def deck_pos(events, deck):
    out = []
    for o in events:
        if o.get("t") == "pos":
            for d in o.get("decks", []):
                if d.get("deck") == deck:
                    out.append((d.get("pos"), d.get("playing")))
    return out


def send(proc, obj, payload=b""):
    proc.stdin.write(json.dumps(obj).encode() + b"\n" + payload)
    proc.stdin.flush()


def sine_track(seconds=2.0, freq=440.0, amp=0.5):
    n = int(seconds * RATE)
    mono = [amp * math.sin(2 * math.pi * freq * i / RATE) for i in range(n)]
    return mono, mono


def patch_track(proc, deck, tid, left, right):
    n = len(left)
    chunk = 24000
    off = 0
    while off < n:
        part = min(chunk, n - off)
        payload = struct.pack("<%df" % part, *left[off:off + part])
        payload += struct.pack("<%df" % part, *right[off:off + part])
        send(proc, {"t": "patch", "deck": deck, "tid": tid, "off": off,
                    "frames": part, "channels": 2}, payload)
        off += part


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

    # --- load a 2 s sine into deck 0 and play it -------------------------
    left, right = sine_track()
    send(proc, {"t": "alloc", "deck": 0, "id": 7, "frames": len(left),
                "rate": RATE})
    patch_track(proc, 0, 7, left, right)
    send(proc, {"t": "route", "deckChannel": [0, 1, 2, 3],
                "outChannels": 2, "phonesPair": 1, "mainsPair": 0})
    # The audio path runs through the channel strips; their fader
    # params default to 0 (worklet descriptor), so open them like the
    # page does when it syncs its mixer state.
    for e in (0, 1):
        send(proc, {"t": "param", "node": f"strip{e}", "name": "fader",
                    "op": "value", "value": 1.0})
    send(proc, {"t": "transport", "deck": 0, "pos": 0.0, "rate": 1.0,
                "playing": True})

    events = []
    drain(f, tap, 1.0, events)
    positions = deck_pos(events, 0)
    check("pos.decks reports deck 0 playing",
          any(p for _, p in positions), str(positions[:2]))
    ps = [p for p, _ in positions if p is not None]
    check("deck position advances",
          len(ps) >= 5 and ps[-1] > ps[0] + 0.3,
          f"{ps[:2]}...{ps[-2:]}" if ps else "none")
    now = time.monotonic()
    peak = tap.peak_between(now - 0.5, now)
    check("tap carries the sine (peak ~0.5)", 0.35 < peak < 0.65,
          f"peak={peak:.3f}")

    # --- chanGain param halves the level ---------------------------------
    send(proc, {"t": "param", "node": "chanGain0", "name": "gain",
                "op": "value", "value": 0.5})
    events = []
    drain(f, tap, 0.35, events)
    t0 = time.monotonic()
    drain(f, tap, 0.45, events)
    peak = tap.peak_between(t0, time.monotonic())
    check("chanGain0=0.5 -> tap peak ~0.25", 0.15 < peak < 0.38,
          f"peak={peak:.3f}")
    send(proc, {"t": "param", "node": "chanGain0", "name": "gain",
                "op": "value", "value": 1.0})

    # --- mute silences the tap --------------------------------------------
    send(proc, {"t": "mute", "on": True})
    events = []
    drain(f, tap, 0.35, events)
    t0 = time.monotonic()
    drain(f, tap, 0.45, events)
    peak = tap.peak_between(t0, time.monotonic())
    check("mute -> tap silent", peak < 0.01, f"peak={peak:.4f}")
    send(proc, {"t": "mute", "on": False})

    # --- reverse transport --------------------------------------------------
    send(proc, {"t": "transport", "deck": 0, "pos": 1.6, "rate": -1.0,
                "playing": True})
    events = []
    drain(f, tap, 0.7, events)
    ps = [p for p, _ in deck_pos(events, 0) if p is not None]
    check("reverse rate -> position decreases",
          len(ps) >= 3 and ps[-1] < ps[0] - 0.2,
          f"{ps[:2]}...{ps[-2:]}" if ps else "none")

    # --- loop wraps ----------------------------------------------------------
    send(proc, {"t": "loop", "deck": 0, "active": True,
                "startSec": 0.2, "endSec": 0.4})
    send(proc, {"t": "transport", "deck": 0, "pos": 0.38, "rate": 1.0,
                "playing": True})
    events = []
    drain(f, tap, 0.9, events)
    ps = [p for p, _ in deck_pos(events, 0) if p is not None]
    check("loop keeps position inside [0.15, 0.45]",
          len(ps) >= 5 and all(0.15 <= p <= 0.45 for p in ps[3:]),
          f"{ps[:6]}" if ps else "none")
    send(proc, {"t": "loop", "deck": 0, "active": False})

    # --- short deck ends -> deck ended event --------------------------------
    s_left, s_right = sine_track(seconds=0.3)
    send(proc, {"t": "alloc", "deck": 1, "id": 3, "frames": len(s_left),
                "rate": RATE})
    patch_track(proc, 1, 3, s_left, s_right)
    send(proc, {"t": "transport", "deck": 1, "pos": 0.0, "rate": 1.0,
                "playing": True})
    events = []
    drain(f, tap, 1.2, events)
    ended = [o for o in events
             if o.get("t") == "deck" and o.get("r") == "ended"
             and o.get("deck") == 1]
    check("deck 1 emits 'ended' at track end", len(ended) >= 1,
          str(ended[:1]))

    # --- meters flow ---------------------------------------------------------
    meters = [o for o in events if o.get("t") in ("master", "meter", "lim")]
    check("master/meter/lim events flow", len(meters) >= 3,
          f"got {len(meters)}")

    # --- quit ------------------------------------------------------------------
    send(proc, {"t": "quit"})
    rc = proc.wait(timeout=2.0)
    check("exit code 0 on quit", rc == 0, f"rc={rc}")

    print("\n%d failure(s)" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
