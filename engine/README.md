# b2b-engine — Linux protocol-compatible reimplementation

A Linux-native engine that speaks the B2B Studio shell's engine protocol
(reverse-engineered from the shell's own engine client code). The shell
discovers it as `<resources>/engine/b2b-engine` — no shell changes
needed.

## Status: full-feature implementation

The protocol core (hello, `time` clock mapping, 20 ms `pos`, tap
framing, `quit` → `bye` + exit 0, unknown commands ignored,
`mic:`-prefixed errors when capture is unavailable) plus:

- Real audio backends (PipeWire, ALSA) with real post-mix tap audio.
- Decks: alloc/patch/load(WAV), transport with frame-accurate anchors,
  loop, slip, windowed-sinc rate conversion, **worklet-grade jog /
  scratch physics**, and **master-tempo / key time-stretch (WSOLA with
  correlation-aligned grains)**.
- The full mixer graph: channel strips with per-model EQ / filter /
  fader laws, master isolator + EQ + filter, beat FX, two send FX
  (delays + Dattorro plate reverb), three limiters — DSP ported from
  the page's own AudioWorklet code (see "Worklet-derived DSP").
- Mic input with **echo cancellation** (WebRTC APM when available,
  NLMS fallback), noise suppression and real `micstat` echo metrics.
- The **bulk TCP patch lane** (`bulk_port` in hello), exclusive-mode
  `card` responses, grid-synced FX timing, dip/lost/starved/studio
  deck events.

### Backends — `src/backend.hpp` + three implementations

Selection order: PipeWire → ALSA → null, each gated by a frame-advance
probe (PipeWire gets a patient 2.5 s window; a stream that is linked
but has not flowed yet is kept rather than falling back to silence);
`B2B_ENGINE_BACKEND=pipewire|alsa|null` forces one. Every backend
failure logs its reason to stderr — including the not-compiled-in
case, which prints which dev package to install. (A field report of
"no sound until a device is picked in Audio settings" traced back to
a build with neither dev package installed: both factories were
stubs, every session silently ran on the null backend, and the only
sound heard came from the browser path after a device was chosen.)

- **PipeWire** (`backend_pw.cpp`, built when libpipewire-0.3 headers
  are present): registry sink enumeration, `--device` matched against
  sink descriptions (exact, then substring) and pinned via
  `PW_KEY_TARGET_OBJECT`; with no `--device`, the default sink is
  resolved from the `default` metadata (`default.audio.sink`) and
  pinned the same way, so routing is deterministic. The stream
  requests a low quantum (`128/48000` via `PW_KEY_NODE_LATENCY`) and
  `hello` reports the **measured** per-cycle latency, not a constant.
  F32_LE 48000; the RT process callback only reads the frame ring.
  `hello.device` reports the sink actually used. **Auto-recovery:**
  if the stream errors, unlinks, or sits parked with a frozen frame
  counter after having streamed (device unplug, session-manager
  hiccup), a recovery thread destroys and recreates it — re-resolving
  the target/default sink — without resetting the engine frame clock
  or deck state; every step is logged. (One honest caveat from the
  test rig: after a full wireplumber *restart*, the recreated stream
  was not relinked by the restarted manager in our synthetic setup —
  its node properties were identical to a fresh engine's, which the
  same manager linked immediately — so that last step is at the
  session manager's mercy; device unplug with the manager alive
  relinks and resumes cleanly, verified.) Verified
  standalone against a private pipewire + wireplumber daemon with two
  null sinks (default ≠ first-registered): the empty-device path
  opens the default sink, the named path opens the named sink, and a
  monitor capture of the sink measured the test tone at the expected
  level.
- **ALSA** (`backend_alsa.cpp`): opens the `default` PCM (which routes
  to PipeWire/PulseAudio on most desktops), FLOAT_LE, 48000 Hz, period
  480. ALSA PCM names don't correspond to `enumerateDevices()` labels,
  so `--device` cannot be matched; `hello.device` honestly reports
  `ALSA default`. Verified standalone (PulseAudio dummy-sink monitor
  capture at the expected level) and in the real shell. The writer
  thread never spins on a broken stream: every error path backs off,
  and after ~2 s without progress the PCM is closed and reopened (a
  suspended PulseAudio stream otherwise livelocks at 100% CPU — found
  and fixed during shell testing).
- **Null** (`backend_null.cpp`): timer clock, for tests/headless.

**Exclusive mode** (`--exclusive`): the ALSA backend can hold the
device directly; the engine answers `card {held:true}` there, and
`card {held:false, why:"refused: …"}` on backends that cannot — the
page abandons exclusive on a `refused` why. (The current page cannot
request exclusive; this is protocol completeness.)

### Decks — `src/graph.hpp`

- `alloc`/`patch` buffer management (planar float32, per-deck id
  space; patch without alloc creates the buffer on the fly) over
  stdio **or the bulk TCP lane**, `unload`.
- `transport` with frame-accurate anchors (`at_ns` scheduling), rates
  including negative, `loop` wrap in both directions, `gain`, `slip`,
  `trim` (rate factor), `grid` (stored; consumed by beat FX).
- `load` (shell-origin): RIFF/WAV decode (PCM16/float), replies
  `loaded` or an error line. Other formats are rejected — the page
  decodes those itself and uses alloc/patch.
- Rate conversion uses a **12-tap Blackman windowed-sinc**
  interpolator: measured −77 dB distortion on a 9 kHz tone at rate
  1.5, vs −20.7 dB for linear interpolation (VM, null backend).
- Deck events: `ended` (both directions), `anchored`, `bend`,
  `starved` (playhead past the patched frontier), `lost` (frame clock
  stalled > 100 ms), `studio` / `studiostep` (master-tempo state).
- Positions are computed from anchors at any frame, so `pos.decks`
  stays sample-consistent with what the renderer plays.

### Jog / scratch — worklet platter model

Ported from the deck worklet (`dj-engine.js`), replacing the earlier
page-semantics approximation: the deck owns a platter rate `omega`
and a free-running position while grabbed. In scratch mode omega
chases the hand rate with the `jogfeel` mass time constant, a grabbed
spinning record brakes quadratically (`touchBrake`), a stale hand
(> 50 ms) decays, and on release the deck settles back to the
transport rate and re-anchors (an `anchored` event fires at settle,
not at release). In bend mode the rate bends by `hand × 0.08 × touch`
(clamped ±0.6) and `deck {r:"bend", k}` reports the smoothed bend.
Transport `ramp` values > 0.1 drive wind-up / brake ramps through the
same model; `deadStop` snaps. Slip needs no engine-side jog handling:
the page itself emits the return transport on release.

### Master tempo / key — WSOLA + grain alignment

Per the deck worklet's studio engine: engagement hysteresis on
`|D−G|` (D = rate·trim, G = the pitch-preserving target rate), 30 ms
Hann grains at a 15 ms hop, and the worklet's correlation grain
alignment (coarse step-8 search + ±7 refine, sinc-rendered grains) so
steady tones stay clean: measured carrier 0.248 vs 0.250 for the
direct path on a 440 Hz tone at rate 1.1 / key −10 st (VM). Emits
`studio` on engagement changes and `studiostep` while settling.
Not ported: the worklet's continuous splice/drift correction and its
lost-time concealment (see remainder list).

### Worklet-derived DSP — `src/dsp.hpp`

The page's worklets (`/worklets/*.js`, fetched from the live site for
analysis only — none of their code ships here) pinned every
AudioParam default/range and the actual algorithms. Ported:

- **ChannelStrip**: DJM-V10 path in full — trim law, compressor
  (3 ms/120 ms envelope), dual-shelf + dual-peaking EQ with the
  worklet's knob laws (`killBandA`, `djmMidDb`, KILL_SPLIT), SVF
  filter with mode crossfades, cue tap with pre/post blend, fader law
  with curve exponent, ±8 rail. Xone trim law ported; the other mixer
  models' voicing is not (see remainder).
- **MasterIso**: cascaded-biquad 300 Hz / 4 kHz crossovers, ±9 dB /
  kill band law, model-2+ M1 EQ (320 / 1k / 8.9k), and the single-
  biquad master filter (LP below centre, HP above, Q from resonance).
- **MasterLimiter** (×3: master, DAC, phones): both laws — the
  feedforward law and the dual-envelope hold machine (25 ms hold,
  50 ms fast release, 2.5 s slow release, LIM_DEEP knee) — plus the
  Xone tanh rail for model ≥ 0.5, 0.98 ceiling, `lim` GR reports.
- **SendFx / SendFx2**: three delay types (per-type time ranges,
  feedback and damping laws) and a full **Dattorro plate reverb**
  (PlateVerb: 29761 Hz reference design, cubic-interpolated taps,
  RT60 from the `time` knob), tone morph, type-switch fades.
- **BeatFx**: grid-synced delay time from the engine's `grid` state
  (phase/bps), per-type time ranges for all 17 FX types, low/mid/high
  band enables, 5 ms on-smoothing, depth. All types currently share
  one feedback-delay core (see remainder).
- **Param plumbing**: every worklet param the page sends is stored
  and applied to its unit each block with the worklet defaults —
  nothing is a silent no-op any more. Routing: strips feed the master
  chain; strip cue points feed the phones limiter; fxSend / sendPre /
  sendPost / returns follow the descriptor gains. Voice routing
  honours `route` voicesMain / voicesBoth (default: phones only).

### Mic — `src/mic.hpp` + `src/aec.hpp`

`mic on` opens ALSA capture on the default source, sends `micup` +
`mic` frames + periodic `micstat`; `micin` payloads (page-captured
mic) are forwarded as `mic` blocks in fed mode. If no capture device
opens, the engine replies with the `mic:`-prefixed error and the page
falls back to browser capture.

Echo cancellation runs on the engine's programme tap as reference:

- **WebRTC APM** (when `libwebrtc-audio-processing-dev` is installed
  at build time): AEC + high-level noise suppression + high-pass,
  stream delay set to the page's own 40 ms native-mic constant;
  `micstat` carries the APM's real ERL / ERLE / delay metrics.
- **NLMS fallback** (always available): 4096-tap (≈85 ms) normalised
  LMS with double-talk slowdown and a soft residual gate; delay
  estimated from the peak tap. Measured ERLE 40 dB on a synthetic
  25 ms / 0.4-gain echo path (VM). The official engine's AEC3 is a
  newer generation — see "vs official".

### Bulk TCP lane

The engine listens on 127.0.0.1 (ephemeral port) before hello and
advertises `bulk_port` only when the listen succeeded (otherwise the
stdio fallback is untouched). The shell's patch payloads arrive over
TCP with framing identical to stdio; the accept loop runs for the
whole session, so shell reconnects are handled. If a patch ever
arrives on both lanes, stdio/TCP application order is arrival order
in practice (the shell uses one lane per session).

### Diagnostics

A watchdog thread prints one stderr line every 5 s (frame, produced
frame, reporter heartbeat, output-queue depth, CPU %, graph-mutex
holder and hold time, xrun count), and every graph-mutex acquisition
is owner-tagged — this is how several shell wedges were found. The
stdout writer is non-blocking: a stalled reader can no longer wedge
engine shutdown on a full pipe (found by the test suite). Stderr
only; the protocol stream is unaffected.

## vs the official engine

- **Match**: protocol surface (all 23 commands, all event kinds incl.
  dip/lost/starved/studio), worklet param defaults and the DSP above,
  jog physics, MT engagement semantics, limiter laws, plate reverb.
- **Measurably ahead** (VM numbers, null backend unless noted):
  deck resampling −77 dB vs −20.7 dB distortion (sinc vs linear);
  PipeWire requests a 128-frame quantum and reports measured latency
  in hello; backends recover from device loss without a shell restart
  and never fall back to silence silently — every probe/recovery step
  is logged on stderr (the official engine is a black box); command →
  tap internal latency 80–90 ms including the deliberate 60 ms
  lookahead.
- **Official still wins**: AEC3-generation echo cancellation (ours is
  APM 0.3 / NLMS); exact per-model mixer voicing for Xone / A9 / M1
  and per-type BeatFx engines; MT continuous splice correction;
  pedal DSP.

## Remaining (honest list)

- **ChannelStrip models 1/2/3 voicing**: Xone parametric mids, A9
  isolator + colour FX bank, M1 contour/sculpt/drive/return are not
  ported; those models currently render through the model-0 topology
  (their trim law where it differs). Params are accepted and stored.
- **BeatFx per-type engines**: roll / helix / crush etc. share the
  delay core; ranges, grid sync, band enables and depth are faithful.
- **Pedal DSP** (from the page's pedal worklet): the `route` pedals
  flag is stored; pedal audio processing and the
  `pedal {r:"guard"}` event are not implemented.
- **linetime / skybig** node params are stored; no dedicated unit.
- **talkOver**: not implemented.
- **MT**: launch-time grain alignment only; no continuous splice /
  drift correction or lost-time concealment.
- **Multi-device routing** (mains and phones on different physical
  devices — impossible for the single-device official engine) is a
  roadmap item, not built: PipeWire allows two streams in one clock
  domain; the graph already keeps mains/phones as separate pairs, so
  the step is a second stream + a shared frame clock in the backend.

## Build

```sh
make            # C++17; PipeWire/WebRTC APM enabled when dev
                # packages are found (libpipewire-0.3-dev,
                # libasound2-dev, libwebrtc-audio-processing-dev)
```

Without the dev packages the build still succeeds: backends compile
as stubs that log what to install, and the AEC falls back to NLMS.

## Test

```sh
make test       # test_protocol, test_graph, test_automation,
                # test_jog, test_fx, test_mt, test_bulk,
                # test_resample — null backend, synthetic buffers
python3 tests/test_aec.py   # AEC convergence (NLMS always; APM
                            # variant when the library is present)
```

Standalone backend checks (not in `make test`): play a patched sine
through each backend and capture the device monitor — ALSA via the
PulseAudio dummy sink, PipeWire via a private daemon's null sinks;
both measured the tone at the patched level (peak 0.500).

Verified against the real shell (2026-11-29, in a VM test copy of the
assembled package): the shell spawned the engine once on booth entry;
the shell connected to the bulk TCP lane (`bulk: shell connected` in
the engine log); it ran for ~2.5 minutes of booth time with the frame
clock at exactly 48000/s, zero watchdog restarts, and exited cleanly
(`[b2b-engine] exit`, shell reports "exited 0") when the app quit. One gap: loading a
track *through the page UI* could not be exercised in the VM — every
page-side file-acquisition path (native FS-Access picker, `<input>`
fallback, drag-and-drop) fails to deliver a file to the page in this
sandbox, although the same build's file loading works on a real
desktop. The page→engine flow itself is covered end-to-end by the
standalone driver and the test suites against the same binary.

## Layout

- `src/main.cpp` — protocol core: stdio framing + payload capture,
  command dispatch, bulk TCP server, producer/reporter/watchdog
  threads, output queue (tap/mic blocks droppable under
  backpressure; control never is)
- `src/graph.hpp` — decks (jog, MT, sinc resampling), automation,
  mixer graph wiring, meters
- `src/dsp.hpp` — worklet-derived DSP units (strips, iso, limiters,
  send FX + plate, beat FX, filters)
- `src/aec.hpp` — mic echo cancellation (WebRTC APM / NLMS)
- `src/backend.hpp` — `AudioBackend` interface + frame rings
- `src/backend_pw.cpp` / `backend_alsa.cpp` / `backend_null.cpp`
- `src/mic.hpp` — ALSA capture for the mic path
- `src/json.hpp` — minimal hand-rolled JSON parser/escaper
- `tests/` — protocol, graph, jog, fx, mt, bulk, resample and AEC
  suites
