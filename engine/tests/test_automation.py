#!/usr/bin/env python3
"""Regression test: automation-heavy param traffic must not wedge the
graph. The page smooths faders with setTargetAtTime-style events; a
few hundred `target` events on the wired gain nodes used to make
Automation evaluation blow up combinatorially and freeze the producer
inside renderBlock (found in the real shell, 2026-11-29).

Sends 300 target events on chanGain0/masterDry, then plays a sine and
asserts deck position advances and tap level tracks the final gain.
"""
import json
import math
import os
import struct
import subprocess
import sys
import time

ENGINE = os.path.join(os.path.dirname(__file__), "..", "b2b-engine")
FAILURES = []


def check(name, ok, detail=""):
    print(("PASS " if ok else "FAIL ") + name + (" " + str(detail) if detail else ""))
    if not ok:
        FAILURES.append(name)


class Engine:
    def __init__(self):
        env = dict(os.environ, B2B_ENGINE_BACKEND="null")
        self.p = subprocess.Popen([os.path.abspath(ENGINE)], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, env=env)
        self.buf = b""
        self.events = []

    def send(self, obj, payload=b""):
        self.p.stdin.write((json.dumps(obj) + "\n").encode() + payload)
        self.p.stdin.flush()

    def pump(self, seconds):
        import select
        end = time.time() + seconds
        while time.time() < end:
            r, _, _ = select.select([self.p.stdout], [], [], 0.1)
            if not r:
                continue
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                break
            self.buf += chunk
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                if not line:
                    continue
                try:
                    ev = json.loads(line)
                except ValueError:
                    continue
                self.events.append(ev)
                if ev.get("t") in ("tap", "mic") and ev.get("frames"):
                    need = ev["frames"] * (16 if ev["t"] == "tap" else 4)
                    while len(self.buf) < need:
                        more = os.read(self.p.stdout.fileno(), 65536)
                        if not more:
                            break
                        self.buf += more
                    payload, self.buf = self.buf[:need], self.buf[need:]
                    if ev["t"] == "tap":
                        vals = struct.unpack("<%df" % (len(payload) // 4), payload)
                        ev["_peak"] = max((abs(v) for v in vals), default=0)


def main():
    e = Engine()
    e.pump(0.5)
    hello = next((x for x in e.events if x.get("t") == "hello"), None)
    check("hello received", hello is not None)

    # 300 target events (page-style fader smoothing) on wired nodes.
    for i in range(300):
        node = "chanGain0" if i % 2 == 0 else "masterDry"
        e.send({"t": "param", "node": node, "name": "gain", "op": "target",
                "value": 0.25 + 0.005 * (i % 100), "tau": 0.03})
    e.pump(0.3)

    # 2 s 440 Hz sine at 0.5 amplitude on deck 0.
    frames = 96000
    e.send({"t": "alloc", "deck": 0, "id": 1, "frames": frames, "rate": 48000})
    payload = b""
    for c in range(2):
        payload += struct.pack("<%df" % frames,
                               *[0.5 * math.sin(2 * math.pi * 440 * i / 48000)
                                 for i in range(frames)])
    e.send({"t": "patch", "deck": 0, "tid": 1, "off": 0, "frames": frames,
            "channels": 2}, payload)
    e.send({"t": "param", "node": "strip0", "name": "fader",
            "op": "value", "value": 1.0})
    e.send({"t": "transport", "deck": 0, "pos": 0, "rate": 1, "playing": True})
    t0 = time.time()
    e.pump(2.5)
    wall = time.time() - t0

    poss = [x for x in e.events if x.get("t") == "pos"]
    decks = []
    for x in poss:
        for d in x.get("decks", []):
            if d.get("deck") == 0:
                decks.append(d.get("pos", 0))
    check("pos advances under automation load",
          len(decks) >= 3 and decks[-1] > decks[0] + 0.5,
          f"first={decks[0] if decks else None} last={decks[-1] if decks else None} wall={wall:.1f}s")
    taps = [x["_peak"] for x in e.events if x.get("t") == "tap" and "_peak" in x]
    # Final target values: chanGain0 ~0.745 (i=298 even -> 0.25+0.005*98),
    # masterDry ~0.745 (i=299 -> 0.25+0.005*99); tap ~ 0.5*0.745*0.745.
    check("tap non-silent and gain-shaped",
          bool(taps) and 0.1 < max(taps) < 0.45,
          f"tap peak max={max(taps) if taps else None}")

    e.send({"t": "quit", "reason": "test"})
    rc = e.p.wait(timeout=5)
    check("exit code 0 on quit", rc == 0, f"rc={rc}")
    print(f"\n{len(FAILURES)} failure(s)")
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
