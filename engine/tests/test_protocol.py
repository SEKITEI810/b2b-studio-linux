#!/usr/bin/env python3
"""Standalone protocol test for b2b-engine (milestones M1-M3 + tap framing).

Replicates the shell's stdout parser (engine.js): accumulate bytes; a JSON
line is one message; `tap` is followed by frames*16 raw bytes, `mic` by
frames*4. Asserts the framing byte-for-byte, the time/patch/quit behaviour,
and that patch/voicein payload consumption keeps stdin framing in sync.
"""
import json
import os
import select
import subprocess
import sys
import time

BIN = sys.argv[1] if len(sys.argv) > 1 else "./b2b-engine"


class Framer:
    def __init__(self, fd):
        self.fd = fd
        self.buf = b""
        self.pending = None  # (obj, bytes_needed)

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
        """Return (obj, payload_bytes_or_None) or None on timeout."""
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


def wait_for(framer, pred, timeout=3.0, collect=None):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        ev = framer.next_event(timeout=max(0.05, deadline - time.monotonic()))
        if ev is None:
            return None
        obj, payload = ev
        if collect is not None:
            collect.append(ev)
        if pred(obj, payload):
            return ev
    return None


def main():
    env = dict(os.environ, B2B_ENGINE_BACKEND="null")
    proc = subprocess.Popen(
        [BIN, "--device", "Test Device", "--channels", "2"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL, env=env)
    f = Framer(proc.stdout)
    failures = []

    def check(name, cond, extra=""):
        print(("PASS" if cond else "FAIL"), name, extra)
        if not cond:
            failures.append(name)

    # --- hello -------------------------------------------------------------
    ev = f.next_event(3.0)
    check("first message is hello", ev is not None and ev[0].get("t") == "hello",
          str(ev[0]) if ev else "none")
    hello = ev[0]
    check("hello.device echoes request", hello.get("device") == "Test Device")
    check("hello.rate == 48000", hello.get("rate") == 48000)
    check("hello.channels == 2", hello.get("channels") == 2)
    check("hello.mode == shared", hello.get("mode") == "shared")
    check("hello advertises bulk_port",
          isinstance(hello.get("bulk_port"), int) and hello["bulk_port"] > 0)
    check("hello.voice is false", hello.get("voice") is False)

    # --- pos cadence + tap framing over ~0.6 s ------------------------------
    events = []
    t0 = time.monotonic()
    while time.monotonic() - t0 < 0.6:
        ev = f.next_event(timeout=0.7)
        if ev is None:
            break
        events.append(ev)
    pos = [o for o, _ in events if o.get("t") == "pos"]
    taps = [(o, p) for o, p in events if o.get("t") == "tap"]
    check("pos messages flowing", len(pos) >= 20, f"got {len(pos)} in 0.6s")
    frames = [o["frame"] for o in pos]
    check("pos frame strictly advancing",
          all(b > a for a, b in zip(frames, frames[1:])),
          f"{frames[:3]}...{frames[-1:]}")
    check("pos host_ns consistent with frame",
          all(abs(o["host_ns"] - (pos[0]['host_ns'] +
              (o['frame'] - pos[0]['frame']) * 1e9 / 48000)) < 2e6 for o in pos))
    check("tap blocks flowing", len(taps) >= 40, f"got {len(taps)}")
    ok_len = all(len(p) == o["frames"] * 16 for o, p in taps)
    ok_zero = all(p.count(0) == len(p) for _, p in taps)
    ok_at = all(taps[i + 1][0]["at"] == taps[i][0]["at"] + taps[i][0]["frames"]
                for i in range(len(taps) - 1))
    check("tap payload size == frames*16", ok_len)
    check("tap payload is silence (all zero)", ok_zero)
    check("tap at is continuous (at += frames)", ok_at)

    # --- time replies --------------------------------------------------------
    proc.stdin.write(b'{"t":"time","id":42}\n')
    proc.stdin.flush()
    ev = wait_for(f, lambda o, p: o.get("t") == "time" and o.get("id") == 42)
    check("time reply for id 42", ev is not None, str(ev[0]) if ev else "")
    if ev:
        check("time host_ns > 0", ev[0].get("host_ns", 0) > 0)
        check("time frame >= 0", ev[0].get("frame", -1) >= 0)

    # --- stdin payload framing: patch + voicein must not desync --------------
    proc.stdin.write(b'{"t":"patch","deck":0,"tid":1,"off":0,"frames":100,'
                     b'"channels":2}\n' + b"\x01" * (100 * 4 * 2))
    proc.stdin.write(b'{"t":"voicein","frames":50}\n' + b"\x02" * (50 * 8))
    proc.stdin.write(b'{"t":"micin","frames":25}\n' + b"\x03" * (25 * 8))
    proc.stdin.write(b'{"t":"time","id":43}\n')
    proc.stdin.flush()
    ev = wait_for(f, lambda o, p: o.get("t") == "time" and o.get("id") == 43)
    check("time reply after patch/voicein/micin (framing in sync)",
          ev is not None)

    # --- unknown command ignored ----------------------------------------------
    proc.stdin.write(b'{"t":"nonsense","x":1}\n{"t":"time","id":44}\n')
    proc.stdin.flush()
    ev = wait_for(f, lambda o, p: o.get("t") == "time" and o.get("id") == 44)
    check("unknown command ignored, time still answered", ev is not None)

    # --- mic request is answered (micup when a capture device exists,
    #         otherwise an error with the mic: prefix so the page falls
    #         back to browser capture) -------------------------------------
    proc.stdin.write(b'{"t":"mic","on":true,"rate":48000,"device":""}\n')
    proc.stdin.flush()
    ev = wait_for(f, lambda o, p: o.get("t") == "micup" or
                  (o.get("t") == "error" and
                   str(o.get("what", "")).startswith("mic:")))
    check("mic on -> micup or mic: error", ev is not None,
          str(ev[0]) if ev else "")
    proc.stdin.write(b'{"t":"mic","on":false}\n')
    proc.stdin.flush()

    # --- quit -> bye + fast exit ------------------------------------------------
    t0 = time.monotonic()
    proc.stdin.write(b'{"t":"quit"}\n')
    proc.stdin.flush()
    ev = wait_for(f, lambda o, p: o.get("t") == "bye", timeout=1.0)
    check("bye received on quit", ev is not None,
          str(ev[0]) if ev else "")
    rc = proc.wait(timeout=2.0)
    dt = time.monotonic() - t0
    check("exit code 0", rc == 0, f"rc={rc}")
    check("exit within 500 ms of quit", dt < 0.5, f"{dt*1000:.0f} ms")

    print("\n%d failure(s)" % len(failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
