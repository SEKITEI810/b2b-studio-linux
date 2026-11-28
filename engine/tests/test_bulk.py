#!/usr/bin/env python3
"""Bulk TCP lane test (spec section 5): hello advertises bulk_port,
patches sent over TCP land in the deck buffer and play; the listener
keeps accepting after a disconnect. Control stays on stdin.
"""
import json
import os
import socket
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_graph import Framer, Tap, drain, deck_pos, send, sine_track

BIN = sys.argv[1] if len(sys.argv) > 1 else "./b2b-engine"
RATE = 48000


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
    hello = ev[0] if ev else {}
    check("hello received", hello.get("t") == "hello")
    port = hello.get("bulk_port", 0)
    check("hello advertises bulk_port", isinstance(port, int) and port > 0,
          f"bulk_port={port}")
    if not port:
        print(len(failures), "failure(s)")
        return 1

    send(proc, {"t": "route", "deckChannel": [0, 1, 2, 3],
                "outChannels": 2, "phonesPair": 1, "mainsPair": 0})
    send(proc, {"t": "param", "node": "strip0", "name": "fader",
                "op": "value", "value": 1.0})
    left, right = sine_track(seconds=2.0, freq=440.0, amp=0.5)
    send(proc, {"t": "alloc", "deck": 0, "id": 7, "frames": len(left),
                "rate": RATE})

    # Patch the whole track over the bulk lane.
    sock = socket.create_connection(("127.0.0.1", port), timeout=5)
    n = len(left)
    chunk = 24000
    off = 0
    while off < n:
        part = min(chunk, n - off)
        hdr = json.dumps({"t": "patch", "deck": 0, "tid": 7, "off": off,
                          "frames": part, "channels": 2}).encode() + b"\n"
        payload = struct.pack("<%df" % part, *left[off:off + part])
        payload += struct.pack("<%df" % part, *right[off:off + part])
        sock.sendall(hdr + payload)
        off += part

    send(proc, {"t": "transport", "deck": 0, "pos": 0.0, "rate": 1.0,
                "playing": True})
    events = []
    drain(f, tap, 0.8, events)
    now = time.monotonic()
    pk = tap.peak_between(now - 0.5, now)
    check("bulk-patched track plays (tap non-silent)", pk > 0.2,
          f"peak={pk:.3f}")
    ps = [p for p, _ in deck_pos(events, 0) if p is not None]
    check("pos advances", bool(ps) and ps[-1] > 0.3,
          f"pos={ps[-1] if ps else None}")

    # The listener must accept a second connection after a disconnect.
    sock.close()
    time.sleep(0.2)
    try:
        sock2 = socket.create_connection(("127.0.0.1", port), timeout=5)
        hdr = json.dumps({"t": "patch", "deck": 0, "tid": 7, "off": 0,
                          "frames": 100, "channels": 2}).encode() + b"\n"
        sock2.sendall(hdr + struct.pack("<200f", *([0.0] * 200)))
        sock2.close()
        reconnected = True
    except OSError as e:
        reconnected = False
        print("reconnect error:", e)
    check("bulk listener accepts reconnect", reconnected)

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
