// Mixer graph for b2b-engine: decks, AudioParam automation, routing,
// worklet DSP (strips / iso / limiter / send FX / beat FX), meters —
// the DSP core described by spec sections 4.3/4.4/7/8.
//
// Topology (following the page graph in the site JS):
//   deck d -> [deck cmd gain] -> deckGain{d} -> chanGain{d}
//          -> strip{deckChannel[d]} (worklet DSP, dsp.hpp)
//          -> master bus -> masterDry -> MasterIso -> MasterLimiter
//          -> mainOut -> dacLimiter -> device mains pair
//   strip cue tap (pre-fader) x cue{e} -> cue bus -> phonesLimiter
//          -> cueMonLevel -> device phones pair
//   sends: strip post-fader x fxSend{e} (+ master x masterFxSend)
//          -> BeatFx -> master bus; strip pre/post x sendPre/sendPost
//          -> SendFx -> x sendReturn -> master bus; same taps
//          x send2Gain -> SendFx2 -> x sendReturn2 -> master bus
//          (send-bus topology is 推定 — see README).
//   voicein -> mains and/or phones per route voicesMain/voicesBoth.
//
// Worklet param semantics come from the page's own worklet code
// (worklets/dj-engine.js, analysed locally): see dsp.hpp for the ports
// and README.md for the deviation list.
//
// All state is frame-indexed: transport anchors and automation events
// are stamped with engine frames, so the producer thread can render
// blocks ahead of the playhead deterministically. Every public method
// takes the graph mutex except renderBlock(), which the caller must
// hold the mutex for (single producer thread).
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "dsp.hpp"

// ------------------------------------------------------------------ util
inline std::string fmtNum(double v) {
  if (!std::isfinite(v)) v = 0;
  char buf[40];
  std::snprintf(buf, sizeof(buf), "%.10g", v);
  return buf;
}

// ------------------------------------------------------------- automation
// WebAudio AudioParam automation, reduced to what the wire protocol can
// express (spec 4.3 `param`): set = setValueAtTime, ramp = *RampToValueAt
// Time (linear assumed; the protocol does not distinguish), target =
// setTargetAtTime (exponential approach, tau in seconds), cancel =
// cancelScheduledValues, value = direct .value assignment.
struct Automation {
  struct Ev {
    int kind;  // 0 set, 1 ramp, 2 target, 3 cancel(hold)
    double value;
    int64_t at;  // engine frame
    double tau;  // seconds (target only)
  };
  double base = 1.0;
  std::vector<Ev> evs;  // kept sorted by (at, insertion order)

  void insert(Ev e) {
    size_t i = 0;
    while (i < evs.size() && evs[i].at <= e.at) ++i;
    evs.insert(evs.begin() + long(i), e);
  }
  void addSet(double v, int64_t at) { insert({0, v, at, 0}); }
  void addRamp(double v, int64_t at) { insert({1, v, at, 0}); }
  void addTarget(double v, int64_t at, double tau) {
    insert({2, v, at, tau > 0 ? tau : 0.001});
  }
  void addCancel(int64_t at, double rate) {
    double hold = valueAt(at, rate);
    evs.erase(std::remove_if(evs.begin(), evs.end(),
                             [&](const Ev& e) { return e.at >= at; }),
              evs.end());
    insert({0, hold, at, 0});
  }
  void setValueNow(double v, int64_t now) {
    // .value assignment: takes effect now; scheduled future is dropped
    // (close enough to WebAudio for a level control).
    evs.erase(std::remove_if(evs.begin(), evs.end(),
                             [&](const Ev& e) { return e.at >= now; }),
              evs.end());
    insert({0, v, now, 0});
    base = v;
  }

  // Value of the curve at `frame`. Single forward pass: while walking
  // the events in time order we maintain the curve's value at the
  // previous event's time (vPrev at fPrev), which is exactly the anchor
  // a ramp interpolates from and a target starts from. (An earlier
  // recursive formulation recomputed prefix values per event and blew
  // up combinatorially on target-heavy curves — the page's fader
  // smoothing wedged the producer inside renderBlock with it.)
  double valueAt(int64_t frame, double rate) const {
    double v = base;       // curve value at `frame` so far
    double vPrev = base;   // curve value at the previous event's time
    int64_t fPrev = 0;     // previous event's frame
    for (size_t i = 0; i < evs.size(); ++i) {
      const Ev& e = evs[i];
      if (frame < e.at) {
        if (e.kind == 1 && i > 0) {
          // Ramp in progress: interpolate from the previous anchor.
          if (e.at == fPrev) return e.value;
          double k = double(frame - fPrev) / double(e.at - fPrev);
          return vPrev + (e.value - vPrev) * k;
        }
        return v;  // set/target in the future: current value holds
      }
      // frame >= e.at: the event takes effect.
      if (e.kind == 0 || e.kind == 1) {
        v = e.value;
        vPrev = e.value;
      } else {  // target: exponential approach from the current value
        double start = (i == 0) ? base : vPrev;
        double k = std::exp(-double(frame - e.at) / (e.tau * rate));
        v = e.value + (start - e.value) * k;
        vPrev = start;  // curve value exactly at e.at (continuity)
      }
      fPrev = e.at;
    }
    return v;
  }
  // Drop events that can no longer influence frames >= `before`, keeping
  // one anchor event so ramps/targets still evaluate correctly.
  void prune(int64_t before, double rate) {
    if (evs.size() < 64) return;
    size_t keep = 0;
    for (size_t i = 0; i < evs.size(); ++i)
      if (evs[i].at < before) keep = i + 1;
    if (keep <= 1) return;
    Ev anchor{0, valueAt(before, rate), before, 0};
    evs.erase(evs.begin(), evs.begin() + long(keep));
    evs.insert(evs.begin(), anchor);
  }
};

// ------------------------------------------------------------------ deck
struct DeckBuffer {
  std::vector<float> ch[2];  // planar
  int channels = 2;
  int64_t frames = 0;
  double rate = 48000;
  int64_t patchedEnd = 0;  // highest frame index covered by patches
};

struct Deck {
  std::map<int, DeckBuffer> buffers;  // by alloc id / patch tid (same space)
  int activeId = -1;
  bool hasBuffer = false;

  bool playing = false;
  double rateMul = 1.0;   // transport rate (negative = reverse)
  double trim = 1.0;      // trim command (spec: ~1.0 multiplier, inferred)
  double gain = 1.0;      // gain command (linear)
  bool slip = false;
  bool mtOn = false;
  int keySemis = 0;
  int64_t anchorFrame = 0;    // engine frame at which anchorPosSec holds
  double anchorPosSec = 0.0;  // deck position [s] at anchorFrame

  bool loopActive = false;
  double loopStartSec = 0, loopEndSec = 0;

  bool endedSent = false;

  // Jog — the deck worklet's platter model (worklets/dj-engine.js,
  // DeckProcessor.stepJog), ported: jogOmega is the platter rate,
  // freePos the free playhead that always integrates jogOmega;
  // positionAt() in the worklet returns freePos while jogActive or
  // settling, the anchor line otherwise. `hand` is a signed rate in
  // track-seconds per second (page jogMove; waveform scrub clamps to
  // +/-20, wheel to +/-64, worklet clamps to +/-64).
  //  - scratch: omega chases hand with tau = 3.5 ms * mass; grabbing a
  //    spinning record with a still hand runs touchBrake: omega ->
  //    0 quadratically over max(.02, brake) seconds.
  //  - bend (scratch=false): jogBend chases clamp(hand*.08*touch,
  //    -.6, .6) with tau = 20 ms * mass; omega = rate*(1 +/- bend).
  //  - hand updates stopping for > 50 ms decay hand toward 0
  //    (tau 60 ms scratch / 100 ms bend) — a dead-man's switch.
  //  - release: settling; omega eases to the transport rate with
  //    tau = max(.07*mass, brake/3 if brake>.1) (jogReleaseTau=.07);
  //    deadStop snaps omega/hand/bend instantly.
  //  - transport `ramp` with brake > .1 s: quadratic wind-up/brake
  //    (rampLinear) over max(.05, brake) seconds.
  bool jogActive = false;
  bool jogScratch = false;
  double jogHand = 0.0;
  double jogHandAge = 1.0;  // seconds since the last hand update
  double jogOmega = 0.0;    // platter rate [track s / s]
  double jogBend = 0.0;     // smoothed bend coefficient
  double freePos = 0.0;     // free playhead [s]
  bool settling = false;
  bool rampLinear = false;
  double rampFrom = 0.0, rampT = 0.0;
  bool touchBrakeActive = false;
  double tbFrom = 0.0, tbT = 0.0, tbLen = 0.02;
  double jogMass = 1.3;     // setJogFeel at knob 0.5 (page-mapped)
  double jogTouchP = 1.25;  // setJogFeel at knob 0.5
  double jogBrakeSec = 0.02;
  static constexpr double kJogReleaseTau = 0.07;

  // Master tempo / key (worklet studio engine): engaged when
  // (mtOn || keyRatio != 1) && D = rate*trim > .5 && |D - G| > .005,
  // G = keyRatio * (mtOn ? 1 : D); disengages below .0025. Rendering
  // is WSOLA: 30 ms Hann grains every 15 ms (mtHop/mtLen), grains read
  // at pitch G while the playhead advances at D, each grain start
  // aligned by normalised cross-correlation against the previous
  // grain's overlap (the worklet's alignGrain, two-stage search
  // +/-12.5 ms with a distance penalty). Deviation: the worklet's
  // continuous splice/drift correction (spliceSearch on mtRead) is
  // not ported — alignment happens at grain launches only.
  bool mtEngaged = false;
  double mtPlayPos = 0.0;  // playhead [s] while engaged
  double mtPrevStart = -1;  // last grain's aligned start [s] (-1 none)
  struct Grain { double start = 0; int age = 0; bool active = false; };
  Grain mtG[2];
  int mtSinceLaunch = 0;
  bool studioSent = false;  // studio on/off event state

  int64_t lastStarvedFrame = -1;

  const DeckBuffer* buf() const {
    auto it = buffers.find(activeId);
    return it == buffers.end() ? nullptr : &it->second;
  }
  double durationSec() const {
    const DeckBuffer* b = buf();
    return (b && b->rate > 0) ? double(b->frames) / b->rate : 0.0;
  }
  double effRate() const { return rateMul * trim; }
  double keyRatio() const { return std::pow(2.0, keySemis / 12.0); }
  double wrapPos(double p) const {
    if (loopActive && loopEndSec > loopStartSec) {
      double len = loopEndSec - loopStartSec;
      if (p >= loopEndSec) return loopStartSec + std::fmod(p - loopStartSec, len);
      if (p < loopStartSec && effRate() < 0)
        return loopEndSec - std::fmod(loopStartSec - p, len);
    }
    return p;
  }

  // Deck position [s] at engine frame f on the anchor line.
  double posAt(int64_t f, double devRate) const {
    if (f <= anchorFrame || !playing) return anchorPosSec;
    double p = anchorPosSec + double(f - anchorFrame) / devRate * effRate();
    p = wrapPos(p);
    double dur = durationSec();
    if (p < 0) p = 0;
    if (dur > 0 && p > dur) p = dur;
    return p;
  }
  // Position the page should be told about (worklet positionAt()).
  double reportPos(int64_t f, double devRate) const {
    if (jogActive || settling || rampLinear) return freePos;
    if (mtEngaged) return mtPlayPos;
    return posAt(f, devRate);
  }
  bool jogOwned() const { return jogActive || settling || rampLinear; }

  // One frame of the platter model (worklet stepJog). devRate = the
  // engine frame rate. Caller: renderBlock, per produced frame.
  void stepJog(double devRate) {
    double dt = 1.0 / devRate;
    double h = effRate();
    jogHandAge += dt;
    bool stale = jogHandAge > 0.05;
    if (jogActive && jogScratch) {
      if (touchBrakeActive && std::fabs(jogHand) < .02) {
        tbT += dt;
        double i = std::min(1.0, tbT / tbLen);
        jogOmega = tbFrom * (1 - i * i);
        if (i >= 1) { jogOmega = 0; touchBrakeActive = false; }
      } else {
        touchBrakeActive = false;
        double tau = .0035 * jogMass;
        jogOmega += (jogHand - jogOmega) * (1 - std::exp(-dt / tau));
      }
      if (stale) jogHand *= std::exp(-dt / .06);
    } else if (jogActive) {  // bend
      double bt = std::min(.6, std::max(-.6, jogHand * .08 * jogTouchP));
      jogBend += (bt - jogBend) * (1 - std::exp(-dt / (.02 * jogMass)));
      jogOmega = playing ? h * (1 + (h < 0 ? -jogBend : jogBend)) : 0;
      if (stale) jogHand *= std::exp(-dt / .1);
    } else if (rampLinear) {
      double T = std::max(.05, jogBrakeSec);
      rampT += dt;
      double i = std::min(1.0, rampT / T);
      jogOmega = playing ? h * (1 - (1 - i) * (1 - i)) : rampFrom * (1 - i * i);
      if (i >= 1) { jogOmega = playing ? h : 0; rampLinear = false; }
      jogBend = 0;
    } else {
      double target = playing ? h : 0;
      double bi = jogBrakeSec;
      double a = playing ? std::max(kJogReleaseTau * jogMass, bi > .1 ? bi / 3 : 0)
                         : bi / 3;
      if (a <= 0) jogOmega = target;
      else jogOmega += (target - jogOmega) * (1 - std::exp(-dt / a));
      jogBend *= std::exp(-dt / (.12 * jogMass));
    }
    freePos += jogOmega * dt;
    if (!std::isfinite(freePos)) { freePos = anchorPosSec; jogOmega = playing ? h : 0; jogBend = 0; jogHand = 0; }
    if (loopActive && loopEndSec > loopStartSec) {
      freePos = wrapPos(freePos);
    } else {
      double dur = durationSec();
      if (freePos < 0) { freePos = 0; if (jogOmega < 0) jogOmega = 0; }
      if (dur > 0 && freePos > dur) { freePos = dur; if (jogOmega > 0) jogOmega = 0; }
    }
  }
};

// ----------------------------------------------------------------- graph
struct DeckEvent {
  int deck;
  double posSec;
  int64_t atFrame;
  int kind = 0;   // 0 ended, 1 anchored, 2 bend, 3 starved, 4 studio,
                  // 5 studiostep, 6 lost
  double k = 0;   // bend coefficient (2), rate (4/5), ms (3/5/6)
  bool on = false;  // studio on/off (4)
};

struct Graph {
  explicit Graph(double devRate) : devRate_(devRate) {}

  std::mutex mtx;
  Deck decks[4];
  std::map<std::string, Automation> params;  // "node.name" -> curve
  std::map<std::string, double> miscParams;  // non-gain params (worklet)
  bool muted = false;

  // route (spec 4.3): defaults match the BSP fixed route.
  int deckChannel[4] = {0, 1, 2, 3};
  int outChannels = 2;
  int phonesPair = 1;
  int mainsPair = 0;
  bool pedals = false;
  bool voicesMain = false;   // route voicesMain: voice -> mains only
  bool voicesBoth = false;   // route voicesBoth: voice -> mains + phones

  // Worklet DSP units (dsp.hpp).
  dsp::ChannelStrip strips[6];
  dsp::MasterIso iso;
  dsp::MasterLimiter limMain, limDac, limPhones;
  dsp::SendFxUnit sendFx, sendFx2;
  dsp::BeatFxUnit beatFx;

  // Beat grid (spec 4.3 grid): phase [beats] at gridFrame, bps.
  double gridPhase = 0, gridBps = 0;
  int64_t gridFrame = -1;

  // voicein ring (stereo interleaved), fed by the reader thread.
  std::vector<float> voiceRing;
  size_t voiceCap = 48000 * 2;  // 1 s of stereo frames
  size_t voiceW = 0, voiceR = 0;  // frame indices (mod handled by counters)
  uint64_t voiceWritten = 0, voiceRead = 0;

  // Meter accumulators (reset by the reporter after each send).
  double stripPeak[6] = {0, 0, 0, 0, 0, 0};
  double masterPeakL = 0, masterPeakR = 0, masterSq = 0;
  int64_t masterCount = 0;
  double limMinGain = 1.0;  // smallest limiter gain since last report
  // dip diagnostics: fast (last block) vs slow (EMA) master RMS.
  double masterRmsFast = 0, masterRmsSlow = 0;

  std::vector<DeckEvent> pendingEvents;  // deck events for the reporter

  double devRate_;

  Automation& param(const std::string& node, const std::string& name) {
    std::string key = node + "." + name;
    auto it = params.find(key);
    if (it == params.end()) {
      Automation a;
      a.base = defaultBase(node, name);
      it = params.emplace(key, a).first;
    }
    return it->second;
  }
  static double defaultBase(const std::string& node, const std::string& name) {
    if (name != "gain") return 0.0;
    // Initial values observed in the page graph construction (site JS):
    // cue gains start at 0, masterSend at 0, sendReturn at 0.5, fx sends
    // at 0; plain gain nodes default to the WebAudio default of 1.
    if (node.rfind("cue", 0) == 0 && node.size() == 4) return 0.0;  // cue{e}
    if (node.rfind("fxSend", 0) == 0) return 0.0;
    if (node.rfind("sendPre", 0) == 0 || node.rfind("sendPost", 0) == 0)
      return 0.0;
    if (node == "masterSend") return 0.0;
    if (node == "masterFxSend") return 0.0;
    if (node == "sendReturn" || node == "sendReturn2") return 0.5;
    return 1.0;
  }
  // Wired gain value range over a block (caller holds mtx).
  void gainRange(const std::string& node, int64_t f0, int64_t f1,
                 double& v0, double& v1) {
    Automation& a = param(node, "gain");
    v0 = a.valueAt(f0, devRate_);
    v1 = a.valueAt(f1, devRate_);
  }
  double gainAt(const std::string& node, int64_t f) {
    return param(node, "gain").valueAt(f, devRate_);
  }
  // Worklet param (k-rate scalar) with the descriptor default.
  double wp(const std::string& node, const std::string& name, double def) {
    auto it = miscParams.find(node + "." + name);
    return it == miscParams.end() ? def : it->second;
  }

  void voicePush(const float* interleaved, int frames) {
    if (voiceRing.empty()) voiceRing.assign(voiceCap * 2, 0.0f);
    for (int i = 0; i < frames; ++i) {
      size_t slot = size_t(voiceWritten % voiceCap);
      voiceRing[slot * 2] = interleaved[i * 2];
      voiceRing[slot * 2 + 1] = interleaved[i * 2 + 1];
      ++voiceWritten;
    }
  }
  // Pull one stereo frame of voice; silence when the ring is empty.
  void voicePull(float& l, float& r) {
    if (voiceWritten == 0 || voiceRead >= voiceWritten) {
      l = r = 0;
      if (voiceRead < voiceWritten) voiceRead = voiceWritten;
      return;
    }
    // If the producer lapped us, skip to the newest data.
    if (voiceWritten - voiceRead > voiceCap) voiceRead = voiceWritten - voiceCap;
    size_t slot = size_t(voiceRead % voiceCap);
    l = voiceRing[slot * 2];
    r = voiceRing[slot * 2 + 1];
    ++voiceRead;
  }

  // Refresh the DSP unit params from the wire state (caller holds mtx).
  void loadUnitParams() {
    for (int e = 0; e < 6; ++e) {
      char nb[32];
      std::snprintf(nb, sizeof(nb), "strip%d", e);
      dsp::ChannelStrip::Params& P = strips[e].p;
      P.trim = wp(nb, "trim", .5); P.eqHi = wp(nb, "eqHi", .5);
      P.eqMidHi = wp(nb, "eqMidHi", .5); P.eqMidLo = wp(nb, "eqMidLo", .5);
      P.eqLo = wp(nb, "eqLo", .5); P.filterFreq = wp(nb, "filterFreq", .5);
      P.filterRes = wp(nb, "filterRes", 0); P.filterMode = wp(nb, "filterMode", 0);
      P.pFreq = wp(nb, "pFreq", -1); P.crunch = wp(nb, "crunch", 0);
      P.comp = wp(nb, "comp", 0); P.fader = wp(nb, "fader", 0);
      P.model = wp(nb, "model", 0); P.eqIso = wp(nb, "eqIso", 0);
      P.color = wp(nb, "color", .5); P.colorType = wp(nb, "colorType", -1);
      P.colorParam = wp(nb, "colorParam", .5); P.colorOn = wp(nb, "colorOn", 1);
      P.beatMs = wp(nb, "beatMs", 500); P.fCurve = wp(nb, "fCurve", 0);
      P.cuePre = wp(nb, "cuePre", 0); P.drive = wp(nb, "drive", 0);
      P.lpf = wp(nb, "lpf", 1); P.hpf = wp(nb, "hpf", 0);
      P.sculptFreq = wp(nb, "sculptFreq", .5); P.sculptGain = wp(nb, "sculptGain", .5);
      P.ret = wp(nb, "ret", 0); P.lowCut = wp(nb, "lowCut", 0);
      P.mfLpf = wp(nb, "mfLpf", 1); P.mfHpf = wp(nb, "mfHpf", 0);
      P.mfRes = wp(nb, "mfRes", 0); P.mfOn = wp(nb, "mfOn", 0);
    }
    iso.p.on = wp("iso", "on", 0); iso.p.lo = wp("iso", "lo", .5);
    iso.p.mid = wp("iso", "mid", .5); iso.p.hi = wp("iso", "hi", .5);
    iso.p.filter = wp("iso", "filter", .5);
    iso.p.filterMode = wp("iso", "filterMode", 0);
    iso.p.filterRes = wp("iso", "filterRes", 0);
    iso.p.model = wp("iso", "model", 0);
    iso.p.eqLf = wp("iso", "eqLf", .5); iso.p.eqMf = wp("iso", "eqMf", .5);
    iso.p.eqHf = wp("iso", "eqHf", .5); iso.p.eqOn = wp("iso", "eqOn", 0);
    auto loadLim = [&](dsp::MasterLimiter& lm, const char* node) {
      lm.p.on = wp(node, "on", 1); lm.p.model = wp(node, "model", 0);
      lm.p.law = wp(node, "law", 0);
    };
    loadLim(limMain, "limiter"); loadLim(limDac, "dacLimiter");
    loadLim(limPhones, "phonesLimiter");
    auto loadSend = [&](dsp::SendFxUnit& fx, const char* node) {
      fx.p.type = wp(node, "type", -1); fx.p.size = wp(node, "size", .5);
      fx.p.time = wp(node, "time", .5); fx.p.tone = wp(node, "tone", .5);
    };
    loadSend(sendFx, "sendFx"); loadSend(sendFx2, "sendFx2");
    beatFx.p.fx = wp("fx", "fx", 1); beatFx.p.beats = wp("fx", "beats", 1);
    beatFx.p.depth = wp("fx", "depth", .5); beatFx.p.timeMul = wp("fx", "timeMul", .5);
    beatFx.p.on = wp("fx", "on", 0); beatFx.p.fLow = wp("fx", "fLow", 1);
    beatFx.p.fMid = wp("fx", "fMid", 1); beatFx.p.fHi = wp("fx", "fHi", 1);
    beatFx.p.desk = wp("fx", "desk", 0); beatFx.p.pad = wp("fx", "pad", .5);
    if (gridBps > 0) beatFx.gridBps = gridBps;
  }

  // Render one block. Caller holds mtx. Writes `devCh` interleaved
  // channels to deviceOut and the 4ch tap (programme L/R + mains L/R)
  // to tapOut. startFrame is the engine frame of the first sample.
  void renderBlock(int64_t startFrame, int n, int devCh, float* deviceOut,
                   float* tapOut) {
    const int64_t f0 = startFrame, f1 = startFrame + n - 1;
    loadUnitParams();
    // Per-block gain ranges for the wired nodes.
    double deckG0[4], deckG1[4], chanG0[4], chanG1[4];
    double fxS0[6], fxS1[6], sPre0[6], sPre1[6], sPost0[6], sPost1[6];
    for (int d = 0; d < 4; ++d) {
      char nb[32];
      std::snprintf(nb, sizeof(nb), "deckGain%d", d);
      gainRange(nb, f0, f1, deckG0[d], deckG1[d]);
      std::snprintf(nb, sizeof(nb), "chanGain%d", d);
      gainRange(nb, f0, f1, chanG0[d], chanG1[d]);
    }
    for (int e = 0; e < 6; ++e) {
      char nb[32];
      std::snprintf(nb, sizeof(nb), "fxSend%d", e);
      gainRange(nb, f0, f1, fxS0[e], fxS1[e]);
      std::snprintf(nb, sizeof(nb), "sendPre%d", e);
      gainRange(nb, f0, f1, sPre0[e], sPre1[e]);
      std::snprintf(nb, sizeof(nb), "sendPost%d", e);
      gainRange(nb, f0, f1, sPost0[e], sPost1[e]);
    }
    double md0, md1, mo0, mo1, cml0, cml1, mfx0, mfx1, sr0, sr1, sr20, sr21,
        sg20, sg21;
    gainRange("masterDry", f0, f1, md0, md1);
    gainRange("mainOut", f0, f1, mo0, mo1);
    gainRange("cueMonLevel", f0, f1, cml0, cml1);
    gainRange("masterFxSend", f0, f1, mfx0, mfx1);
    gainRange("sendReturn", f0, f1, sr0, sr1);
    gainRange("sendReturn2", f0, f1, sr20, sr21);
    gainRange("send2Gain", f0, f1, sg20, sg21);

    const int mainsOff = 2 * mainsPair;
    const int phonesOff = 2 * phonesPair;
    const bool havePhones = phonesOff + 1 < devCh && phonesOff != mainsOff;

    // Block buffers: strip inputs/outputs (planar; the strip unit
    // processes its input planes in place into the main output), buses.
    std::vector<double> stripL[6], stripR[6], stripCueL[6], stripCueR[6];
    for (int e = 0; e < 6; ++e) {
      stripL[e].assign(n, 0.0); stripR[e].assign(n, 0.0);
      stripCueL[e].assign(n, 0.0); stripCueR[e].assign(n, 0.0);
    }
    std::vector<double> fxBus(size_t(n) * 2, 0.0), sendBus(size_t(n) * 2, 0.0),
        send2Bus(size_t(n) * 2, 0.0), voiceBus(size_t(n) * 2, 0.0);
    for (int i = 0; i < n; ++i) {
      float vl, vr;
      voicePull(vl, vr);
      voiceBus[size_t(i) * 2] = vl;
      voiceBus[size_t(i) * 2 + 1] = vr;
    }

    const int hopOut = std::max(1, (int)std::lround(.015 * devRate_));
    const int lenOut = 2 * hopOut;

    for (int i = 0; i < n; ++i) {
      const int64_t f = startFrame + i;
      const double k = n > 1 ? double(i) / double(n - 1) : 0.0;
      for (int d = 0; d < 4; ++d) {
        Deck& dk = decks[d];
        const DeckBuffer* b = dk.buf();
        if (!b || b->frames == 0) continue;
        // Platter model: step every produced frame; freePos tracks
        // the anchor line while locked.
        if (dk.jogOwned()) dk.stepJog(devRate_);
        else if (dk.mtEngaged) { /* playhead advanced in the MT path */ }
        else dk.freePos = dk.posAt(f, devRate_);
        // Settle-out: re-anchor and report (worklet anchored event).
        if (dk.settling && !dk.jogActive && !dk.rampLinear) {
          double target = dk.playing ? dk.effRate() : 0;
          bool pastEnd = dk.playing && !dk.loopActive &&
                         ((dk.effRate() > 0 && dk.freePos >= dk.durationSec()) ||
                          (dk.effRate() < 0 && dk.freePos <= 0));
          if (std::fabs(dk.jogOmega - target) < .001 || pastEnd) {
            dk.anchorPosSec = dk.freePos;
            dk.anchorFrame = f;
            dk.jogOmega = target;
            dk.settling = false;
            pendingEvents.push_back({d, dk.freePos, f, 1, 0, false});
          }
        }
        // Master-tempo engagement (worklet hysteresis).
        double D = dk.effRate();
        double G = dk.keyRatio() * (dk.mtOn ? 1 : D);
        double z = std::fabs(D - G);
        bool wantMt = !dk.jogOwned() && (dk.mtOn || dk.keySemis != 0) && D > .5;
        if (wantMt) {
          if (!dk.mtEngaged && z > .005) {
            dk.mtEngaged = true;
            dk.mtPrevStart = -1;
            dk.mtPlayPos = dk.posAt(f, devRate_);
            dk.mtG[0] = {dk.mtPlayPos - G * hopOut / devRate_, hopOut,
                         true};
            dk.mtG[1] = {dk.mtPlayPos, 0, true};
            dk.mtSinceLaunch = 0;
            if (!dk.studioSent) {
              dk.studioSent = true;
              pendingEvents.push_back({d, 0, f, 4, D, true});
            }
          } else if (dk.mtEngaged && z < .0025) {
            dk.mtEngaged = false;
          }
        } else if (dk.mtEngaged) {
          dk.mtEngaged = false;
        }
        if (!dk.mtEngaged && dk.studioSent) {
          dk.studioSent = false;
          dk.anchorPosSec = dk.mtPlayPos;
          dk.anchorFrame = f;
          pendingEvents.push_back({d, 0, f, 4, D, false});
        }

        double posSec = dk.reportPos(f, devRate_);
        double sl = 0, sr = 0;
        bool audible = dk.playing || (dk.jogActive && dk.jogScratch);
        if (audible && dk.mtEngaged && dk.playing) {
          // WSOLA path: advance the playhead, launch grains, sum.
          dk.mtPlayPos = dk.wrapPos(dk.mtPlayPos + D / devRate_);
          if (++dk.mtSinceLaunch >= hopOut) {
            dk.mtSinceLaunch = 0;
            Deck::Grain& gr =
                dk.mtG[0].age > dk.mtG[1].age ? dk.mtG[0] : dk.mtG[1];
            double nominal = dk.mtPlayPos;
            if (dk.mtPrevStart >= 0) {
              // alignGrain: choose the start near nominal whose
              // content best correlates with the previous grain's
              // overlap region (its second half, read at pitch G).
              const float* cd = b->ch[0].data();
              int clen = (int)b->frames;
              double brate = b->rate;
              int nRad = (int)std::lround(.0125 * brate);  // search radius [src frames]
              double refStart = dk.mtPrevStart + (hopOut / devRate_) * G;
              auto segAt = [&](double posSec, int tau) {
                double p = (posSec + (tau / devRate_) * G) * brate;
                return dsp::sampleLinear(cd, clen, p);
              };
              double refE = 1e-9;
              for (int tau = 0; tau < hopOut; tau += 2) {
                double v = segAt(refStart, tau);
                refE += v * v;
              }
              double refNorm = std::sqrt(refE);
              auto score = [&](double deltaFr) {
                double start = nominal + deltaFr / brate;
                double num = 0, den = 1e-9;
                for (int tau = 0; tau < hopOut; tau += 2) {
                  double a = segAt(refStart, tau);
                  double c = segAt(start, tau);
                  num += a * c;
                  den += c * c;
                }
                return num / (std::sqrt(den) * refNorm) -
                       .02 * (std::fabs(deltaFr) / std::max(1, nRad));
              };
              double best = nominal, bestScore = -1e30;
              int bestD = 0;
              bool inRange =
                  (nominal - .02) * brate > 0 &&
                  (nominal + (lenOut / devRate_) * G + .02) * brate < clen;
              if (inRange) {
                for (int dd = -nRad; dd <= nRad; dd += 8) {
                  double sc = score(dd);
                  if (sc > bestScore) { bestScore = sc; bestD = dd; }
                }
                for (int dd = std::max(-nRad, bestD - 7);
                     dd <= std::min(nRad, bestD + 7); ++dd) {
                  double sc = score(dd);
                  if (sc > bestScore) { bestScore = sc; bestD = dd; }
                }
                best = nominal + bestD / brate;
              }
              nominal = best;
            }
            gr.start = nominal;
            dk.mtPrevStart = nominal;
            gr.age = 0;
            gr.active = true;
          }
          for (auto& gr : dk.mtG) {
            if (!gr.active) continue;
            if (gr.age >= lenOut) { gr.active = false; continue; }
            double wgt = .5 - .5 * std::cos(2 * dsp::kPi * gr.age / lenOut);
            double srcPos = (gr.start + (gr.age / devRate_) * G) * b->rate;
            sl += wgt * dsp::sampleSinc(b->ch[0].data(), (int)b->frames, srcPos);
            sr += wgt * dsp::sampleSinc(
                b->channels > 1 ? b->ch[1].data() : b->ch[0].data(),
                (int)b->frames, srcPos);
            ++gr.age;
          }
          posSec = dk.mtPlayPos;
        } else if (audible && posSec >= 0 && posSec < dk.durationSec()) {
          double sp = posSec * b->rate;  // source frame position
          sl = dsp::sampleSinc(b->ch[0].data(), (int)b->frames, sp);
          sr = dsp::sampleSinc(b->channels > 1 ? b->ch[1].data() : b->ch[0].data(),
                               (int)b->frames, sp);
        }
        // Patch starvation: the playhead ran past the patched
        // frontier (samples there are silence by construction).
        if (dk.playing && !dk.jogOwned() && b->patchedEnd < b->frames &&
            posSec * b->rate > double(b->patchedEnd) + 2 &&
            posSec < dk.durationSec() &&
            (dk.lastStarvedFrame < 0 || f - dk.lastStarvedFrame > int64_t(devRate_))) {
          dk.lastStarvedFrame = f;
          pendingEvents.push_back({d, posSec, f, 3, 0, false});
        }
        // End-of-track: stop the deck and report once (spec 4.2.1
        // ended). Suppressed while the jog owns the playhead.
        if (dk.playing && !dk.jogOwned() && !dk.mtEngaged && !dk.loopActive &&
            dk.effRate() > 0 && posSec >= dk.durationSec() && !dk.endedSent) {
          dk.endedSent = true;
          dk.playing = false;
          dk.anchorFrame = f;
          dk.anchorPosSec = dk.durationSec();
          pendingEvents.push_back({d, dk.anchorPosSec, f, 0, 0, false});
        } else if (dk.playing && !dk.jogOwned() && !dk.mtEngaged &&
                   !dk.loopActive && dk.effRate() < 0 && posSec <= 0 &&
                   dk.anchorPosSec > 0 && !dk.endedSent) {
          dk.endedSent = true;
          dk.playing = false;
          dk.anchorFrame = f;
          dk.anchorPosSec = 0;
          pendingEvents.push_back({d, 0, f, 0, 0, false});
        }
        double g = dk.gain * (deckG0[d] + (deckG1[d] - deckG0[d]) * k) *
                   (chanG0[d] + (chanG1[d] - chanG0[d]) * k);
        int e = deckChannel[d];
        if (e < 0) e = 0;
        if (e > 5) e = 5;
        stripL[e][i] += sl * g;
        stripR[e][i] += sr * g;
        double pk = std::max(std::fabs(sl * g), std::fabs(sr * g));
        if (pk > stripPeak[d]) stripPeak[d] = pk;
      }
    }

    // Strips (worklet DSP): input planes processed in place into the
    // main output; cue tap written to the cue planes.
    for (int e = 0; e < 6; ++e) {
      strips[e].processBlock(stripL[e].data(), stripR[e].data(),
                             stripCueL[e].data(), stripCueR[e].data(), n,
                             devRate_);
    }

    // Send buses (per frame, using the strip main/cue planes).
    for (int i = 0; i < n; ++i) {
      const double k = n > 1 ? double(i) / double(n - 1) : 0.0;
      double progL = 0, progR = 0;
      for (int e = 0; e < 6; ++e) {
        double ml = stripL[e][i], mr = stripR[e][i];
        progL += ml; progR += mr;
        double fxg = fxS0[e] + (fxS1[e] - fxS0[e]) * k;
        fxBus[size_t(i) * 2] += ml * fxg;
        fxBus[size_t(i) * 2 + 1] += mr * fxg;
        double pre = stripCueL[e][i], preR = stripCueR[e][i];
        double pg = sPre0[e] + (sPre1[e] - sPre0[e]) * k;
        double qg = sPost0[e] + (sPost1[e] - sPost0[e]) * k;
        sendBus[size_t(i) * 2] += pre * pg + ml * qg;
        sendBus[size_t(i) * 2 + 1] += preR * pg + mr * qg;
        double s2 = sg20 + (sg21 - sg20) * k;
        send2Bus[size_t(i) * 2] += (pre * pg + ml * qg) * s2;
        send2Bus[size_t(i) * 2 + 1] += (preR * pg + mr * qg) * s2;
      }
      double mfx = mfx0 + (mfx1 - mfx0) * k;
      fxBus[size_t(i) * 2] += progL * mfx;
      fxBus[size_t(i) * 2 + 1] += progR * mfx;
    }
    // BeatFx on its bus, returns to the master bus below (per frame).
    {
      std::vector<double> fxL(n), fxR(n);
      for (int i = 0; i < n; ++i) { fxL[i] = fxBus[size_t(i) * 2]; fxR[i] = fxBus[size_t(i) * 2 + 1]; }
      beatFx.processBlock(fxL.data(), fxR.data(), n, devRate_);
      for (int i = 0; i < n; ++i) { fxBus[size_t(i) * 2] = fxL[i]; fxBus[size_t(i) * 2 + 1] = fxR[i]; }
    }
    {
      std::vector<double> oL(n), oR(n), iL(n), iR(n);
      for (int i = 0; i < n; ++i) { iL[i] = sendBus[size_t(i) * 2]; iR[i] = sendBus[size_t(i) * 2 + 1]; }
      sendFx.processBlock(iL.data(), iR.data(), oL.data(), oR.data(), n, devRate_);
      for (int i = 0; i < n; ++i) { sendBus[size_t(i) * 2] = oL[i]; sendBus[size_t(i) * 2 + 1] = oR[i]; }
      for (int i = 0; i < n; ++i) { iL[i] = send2Bus[size_t(i) * 2]; iR[i] = send2Bus[size_t(i) * 2 + 1]; }
      sendFx2.processBlock(iL.data(), iR.data(), oL.data(), oR.data(), n, devRate_);
      for (int i = 0; i < n; ++i) { send2Bus[size_t(i) * 2] = oL[i]; send2Bus[size_t(i) * 2 + 1] = oR[i]; }
    }

    double blockSq = 0;
    for (int i = 0; i < n; ++i) {
      const int64_t f = startFrame + i;
      const double k = n > 1 ? double(i) / double(n - 1) : 0.0;
      double progL = 0, progR = 0, cueL = 0, cueR = 0;
      for (int e = 0; e < 6; ++e) {
        progL += stripL[e][i];
        progR += stripR[e][i];
        double cg = gainAt("cue" + std::to_string(e), f);
        cueL += stripCueL[e][i] * cg;
        cueR += stripCueR[e][i] * cg;
      }
      progL += fxBus[size_t(i) * 2] + sendBus[size_t(i) * 2] * (sr0 + (sr1 - sr0) * k) +
               send2Bus[size_t(i) * 2] * (sr20 + (sr21 - sr20) * k);
      progR += fxBus[size_t(i) * 2 + 1] + sendBus[size_t(i) * 2 + 1] * (sr0 + (sr1 - sr0) * k) +
               send2Bus[size_t(i) * 2 + 1] * (sr20 + (sr21 - sr20) * k);
      double vl = voiceBus[size_t(i) * 2], vr = voiceBus[size_t(i) * 2 + 1];
      if (voicesMain || voicesBoth) { progL += vl; progR += vr; }
      if (!voicesMain || voicesBoth) { cueL += vl; cueR += vr; }

      progL *= md0 + (md1 - md0) * k;
      progR *= md0 + (md1 - md0) * k;
      iso.process(progL, progR, devRate_);
      limMain.process(progL, progR, devRate_);
      if (limMain.minGr < limMinGain) limMinGain = limMain.minGr;
      double og = mo0 + (mo1 - mo0) * k;
      progL *= og;
      progR *= og;

      if (std::fabs(progL) > masterPeakL) masterPeakL = std::fabs(progL);
      if (std::fabs(progR) > masterPeakR) masterPeakR = std::fabs(progR);
      masterSq += progL * progL + progR * progR;
      masterCount += 2;
      blockSq += progL * progL + progR * progR;

      double dacL = progL, dacR = progR;
      limDac.process(dacL, dacR, devRate_);
      double mL = muted ? 0 : dacL, mR = muted ? 0 : dacR;
      float* out = deviceOut + size_t(i) * size_t(devCh);
      for (int c = 0; c < devCh; ++c) out[c] = 0;
      if (mainsOff + 1 < devCh) {
        out[mainsOff] = float(mL);
        out[mainsOff + 1] = float(mR);
      } else if (devCh >= 2) {
        out[0] = float(mL);
        out[1] = float(mR);
      }
      if (havePhones) {
        double phL = cueL, phR = cueR;
        limPhones.process(phL, phR, devRate_);
        double pg = cml0 + (cml1 - cml0) * k;
        out[phonesOff] = float(muted ? 0 : phL * pg);
        out[phonesOff + 1] = float(muted ? 0 : phR * pg);
      }
      // Tap: programme = post-limiter programme bus (pre-mute);
      // mains = what actually went to the mains pair.
      float* tap = tapOut + size_t(i) * 4;
      tap[0] = float(muted ? 0 : progL);
      tap[1] = float(muted ? 0 : progR);
      tap[2] = float(mL);
      tap[3] = float(mR);
    }
    if (n > 0) {
      masterRmsFast = std::sqrt(blockSq / (2.0 * n));
      double aSlow = 1 - std::exp(-double(n) / (2.0 * devRate_));
      masterRmsSlow += (masterRmsFast - masterRmsSlow) * aSlow;
    }
    // Strip meter peaks from the strip units (post-filter pre-fader).
    for (int e = 0; e < 6; ++e)
      if (strips[e].peak > stripPeak[e]) stripPeak[e] = strips[e].peak;
    // Periodic automation pruning for the wired nodes.
    for (auto& kv : params) kv.second.prune(f0, devRate_);
  }
};
