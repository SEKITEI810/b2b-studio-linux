# b2b-engine — Linux protocol-compatible reimplementation

A Linux-native engine that speaks the B2B Studio shell's engine protocol
(reverse-engineered from the shell's own engine client code). The shell
discovers it as `<resources>/engine/b2b-engine` — no shell changes
needed.

## Status: full playback implementation (M1–M8 + mic basics)

Everything the M1–M3 protocol core did is preserved (hello without
`bulk_port`, `time` clock mapping, 20 ms `pos`, tap framing, `quit` →
`bye` + exit 0, unknown commands ignored, `mic:`-prefixed errors when
capture is unavailable). On top of that:

### Backends (M4) — `src/backend.hpp` + three implementations

Selection order: PipeWire → ALSA → null, each gated by a frame-advance
probe (PipeWire gets a patient 2.5 s window; a stream that is linked
but has not flowed yet is kept rather than falling back to silence);
`B2B_ENGINE_BACKEND=pipewire|alsa|null` forces one. Every backend
failure logs its reason to stderr — including the not-compiled-in
case, which prints which dev package to install. (A field report of
"no sound until a device is picked in Audio settings" traced back to
a build with neither dev package installed: both factories were
stubs, every session silently ran on the null backend, and the only
sound came from the browser path after a device was chosen.)

- **PipeWire** (`backend_pw.cpp`, built when libpipewire-0.3 headers are
  present): registry sink enumeration, `--device` matched against sink
  descriptions (exact, then substring) and pinned via
  `PW_KEY_TARGET_OBJECT`; with no `--device`, the default sink is
  resolved from the `default` metadata (`default.audio.sink`) and
  pinned the same way, so routing is deterministic. F32_LE 48000
  stream; the RT process callback only reads the frame ring.
  `hello.device` reports the sink actually used. Verified standalone
  against a private pipewire + wireplumber daemon with two null sinks
  (default ≠ first-registered): the empty-device path opens the
  default sink, the named path opens the named sink, and a monitor
  capture of the sink measured the test tone at the expected level.
- **ALSA** (`backend_alsa.cpp`): opens the `default` PCM (which routes
  to PipeWire/PulseAudio on most desktops), FLOAT_LE, 48000 Hz, period
  480. ALSA PCM names don't correspond to `enumerateDevices()` labels,
  so `--device` cannot be matched; `hello.device` honestly reports
  `ALSA default` (spec 9.4). Verified standalone (PulseAudio dummy-sink
  monitor capture at the expected level) and in the real shell.
- **Null** (`backend_null.cpp`): timer clock, for tests/headless.

The writer thread never spins on a broken stream: every error path
backs off, and after ~2 s without progress the PCM is closed and
reopened (a suspended PulseAudio stream otherwise livelocks at 100%
CPU — found and fixed during shell testing).

### Decks (M7) — `src/graph.hpp`

- `alloc`/`patch` buffer management (planar float32, per-deck id space;
  patch without alloc creates the buffer on the fly), `unload`.
- `transport` with frame-accurate anchors (`at_ns` scheduling), rates
  including negative, `loop` wrap in both directions, `gain`, `slip`,
  `trim` (stored/applied as rate factor), `grid` accepted.
- `load` (shell-origin): RIFF/WAV decode (PCM16/float), replies
  `loaded` or an error line. Other formats are rejected — the page
  decodes those itself and uses alloc/patch.
- Deck `ended` events at track end (forward and reverse).
- Positions are computed from anchors at any frame, so `pos.decks`
  stays sample-consistent with what the renderer plays.

### Graph + tap (M5/M6) — `src/graph.hpp`

Topology: deck → deck cmd gain → `deckGain{d}` → `chanGain{d}` →
programme sum → `masterDry` → peak limiter → `mainOut` → device mains
pair. Cue path: post-chanGain signal × `cue{d}` → `cueMonLevel` →
phones pair (when the device has a second pair). `voicein` payloads
are ring-buffered and mixed pre-limiter at unity.

- `param` gain automation with WebAudio semantics (set / linear ramp /
  target with tau / cancel-and-hold / direct value), evaluated per
  block on the engine clock. Evaluation is a single forward pass —
  an earlier recursive form blew up combinatorially on the page's
  target-heavy fader smoothing and wedged the renderer in the shell;
  `tests/test_automation.py` is the regression test.
- `route` (deckChannel / outChannels / mainsPair / phonesPair),
  `mute`, master limiter (smoothed peak gain, 0.99 ceiling) with `lim`
  gain-reduction reports, `master` peak/RMS and per-strip `meter`
  events every 200 ms.
- `tap` carries the real post-mix programme + mains audio (no longer
  silence), from a dedicated tap ring fed by the renderer.

### Jog / scratch — `src/graph.hpp` + `src/main.cpp`

Implemented from the page code's semantics (sitejs bundle:
`jogTouch`/`jogMove`/`setJogFeel`): `hand` is a signed rate in
track-seconds per second (grab sends `hand:0`; waveform scrub clamps
to ±20, the wheel to ±64). With `scratch`, the audible rate is the
hand rate — position follows the hand and freezes when the hand is
still; without it, the rate bends to `rate × (1 + hand)` and `deck
{r:"bend", k}` is reported. On release the deck re-anchors (a `deck
{r:"anchored"}` event), resuming at the transport rate with a linear
wind-up over `jogBrakeSec` unless `deadStop` snaps it. `jogfeel`
consumes mass (.4+1.8·knob) as the rate-smoothing inertia, touch
(.5+1.5·knob, stored), and brake (.02+4·knob^3.5 s). Slip needs no
engine-side jog handling: the page itself emits the return transport
on release (evidence in `jogTouch`). Remaining 推定: the exact
mass/touch physics of the official worklet, and scrub audio while
paused (we render it when scratch is active).

### Mic (M9, basics) — `src/mic.hpp`

`mic on` opens ALSA capture on the default source (non-blocking reads),
sends `micup` + `mic` frames + periodic `micstat`; `micin` payloads
(page-captured mic) are forwarded as `mic` blocks in fed mode. If no
capture device opens, the engine replies with the `mic:`-prefixed
error and the page falls back to browser capture. No AEC/NS/AGC.

### Diagnostics

A watchdog thread prints one stderr line every 5 s (frame, produced
frame, reporter heartbeat, output-queue depth, graph-mutex holder and
how long it has been held, xrun count), and every graph-mutex
acquisition is owner-tagged — this is how the two shell wedges above
were found. Stderr only; the protocol stream is unaffected.

## Stubbed / pass-through (honest list)

- **Worklet-internal params** (`law`, fx/iso/strip coefficients, …):
  tracked as state, audio passes through transparently. Their
  coefficient semantics live in the page's AudioWorklet code, which is
  not part of the local assets (spec open issues 1/2). The limiter uses
  a sane default law, not the page's `law` curve.
- **`mt` (master tempo) / `key`**: flags stored; no time-stretcher, so
  pitch stays coupled to the transport rate.
- **`jogmode`**: accepted only (the page sends it solely when hello
  advertises jog support; the vinyl/CDJ distinction already arrives
  per-touch as the `scratch` flag). Jog itself is implemented — see
  above; the mass/touch smoothing constants are 推定.
- **Exclusive mode**: unreachable from the current page (spec 3.2);
  the engine runs shared mode. Low-latency mode is Windows-gated in
  the page; the engine reports the mode it was asked for but renders
  the same shared path.
- **Bulk TCP lane**: not implemented; hello omits `bulk_port`, so all
  patch data arrives on stdin (spec-sanctioned).
- **Mic DSP**: no echo cancellation / noise suppression.

## Build

```sh
make            # C++17; -lasound; PipeWire backend if headers found
```

## Test

```sh
make test       # test_protocol.py (23) + test_graph.py (11)
                # + test_automation.py (4) + test_jog.py (11)
                # — all against the null backend with synthetic buffers
```

Standalone backend checks (not in `make test`): play a patched sine
through each backend and capture the device monitor — ALSA via the
PulseAudio dummy sink, PipeWire via a private daemon's null sink;
both measured the tone at the patched level (peak 0.500).

Verified against the real shell (2026-11-29, in a VM test copy of the
assembled package): the shell spawned the engine once on booth entry;
it ran
the ALSA backend for ~4 minutes of booth time with the frame clock at
exactly 48000/s, producer 60 ms ahead, zero xruns and no watchdog
restarts, and exited cleanly (`[b2b-engine] exit`) when the window
closed. One gap: loading a track *through the page UI* could not be
exercised in the VM — every page-side file-acquisition path (native
FS-Access picker, `<input>` fallback, drag-and-drop) fails to deliver
a file to the page in this sandbox, although the same build's file
loading works on a real desktop. The page→engine alloc/patch/transport
flow itself is covered end-to-end by the standalone driver and the
test suites against the same binary.

## Layout

- `src/main.cpp` — protocol core: stdio framing + payload capture,
  command dispatch, producer/reporter/watchdog threads, output queue
  (tap/mic blocks droppable under backpressure; control never is)
- `src/graph.hpp` — decks, automation, mixer graph, limiter, meters
- `src/backend.hpp` — `AudioBackend` interface + frame rings
- `src/backend_pw.cpp` / `backend_alsa.cpp` / `backend_null.cpp`
- `src/mic.hpp` — ALSA capture for the mic path
- `src/json.hpp` — minimal hand-rolled JSON parser/escaper
- `tests/` — protocol, graph and automation regression suites
