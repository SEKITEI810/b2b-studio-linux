#!/usr/bin/env python3
"""AEC convergence test driver: builds tests/aec_test.cpp twice —
NLMS fallback always, WebRTC APM when pkg-config finds
webrtc-audio-processing — and runs both. See tests/aec_test.cpp.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "aec_test.cpp")
OUT = "/tmp/aec_test"


def build_and_run(name, extra):
    binp = OUT + "_" + name
    cmd = ["g++", "-std=c++17", "-O2", "-o", binp, SRC] + extra
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print("FAIL build", name)
        print(r.stderr[-2000:])
        return False
    r = subprocess.run([binp], capture_output=True, text=True)
    print(r.stdout.strip())
    return r.returncode == 0 and "PASS" in r.stdout


def main():
    ok = build_and_run("nlms", [])
    pc = subprocess.run(["pkg-config", "--cflags", "--libs",
                         "webrtc-audio-processing"],
                        capture_output=True, text=True)
    if pc.returncode == 0 and pc.stdout.strip():
        flags = pc.stdout.split()
        ok = build_and_run("apm", ["-DHAVE_WEBRTC_APM"] + flags) and ok
    else:
        print("webrtc-audio-processing not found; APM variant skipped")
    print("FAILURES" if not ok else "ALL PASS")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
