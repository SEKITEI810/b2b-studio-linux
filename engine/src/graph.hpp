// Mixer graph for b2b-engine: decks, AudioParam automation, routing,
// limiter, meters — the DSP core described by spec sections 4.3/4.4/7/8.
//
// Topology (simplified from the page graph, which the site JS builds as
// deck -> deckGain -> chanGain -> strip worklet -> masterBus -> masterDry
// -> iso -> ... -> mainOut -> mainMonGain -> dacLimiter -> destination):
//
//   deck d -> [deck cmd gain] -> deckGain{d} -> chanGain{d} -> strip sum
//          -> masterDry -> [limiter] -> mainOut -> device mains pair
//   cue tap: post-chanGain signal x cue{d} -> cue bus -> cueMonLevel
//          -> device phones pair
//   voicein is mixed into the strip sum (pre-limiter) at unity.
//
// Nodes whose params are worklet-internal (fx, iso, linetime, skybig,
// strip{e}, limiter `law`, ...) are tracked (values stored) but pass
// audio through transparently: their coefficient semantics live in the
// page's AudioWorklet code, which is not part of the local assets
// (spec section 10, open issue 1/2).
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

  // Jog (spec 4.3 jog/jogfeel). Semantics established from the page
  // code (sitejs main bundle, jogTouch/jogMove/setJogFeel):
  //  - `hand` is a signed rate in track-seconds per second, sent on
  //    every move; jogTouch sends hand:0 — the record is grabbed and
  //    held still. Waveform scrub clamps to +/-20, the wheel to +/-64.
  //  - scratch=true (vinyl top surface, waveform touch): the deck's
  //    audible rate IS the hand rate.
  //  - scratch=false (edge touch / CDJ mode): pitch bend — the rate
  //    is the transport rate scaled by (1 + hand); nudge sends
  //    hand ~ +/-0.15..0.4.
  //  - jogfeel maps the 0..1 knobs: mass = .4+1.8k (platter inertia),
  //    touch = .5+1.5k, brake = .02+4k^3.5 SECONDS (the page stores
  //    it as jogBrakeSec; default .02). mass/touch are consumed here
  //    as the smoothing time-constant scale (their exact worklet
  //    physics are 推定 until the deck worklet is analysed).
  // While jogging, renderBlock integrates jogRateSm into the anchor
  // one frame at a time, so posAt() stays exact for the reporter.
  bool jogActive = false;
  bool jogScratch = false;
  double jogHand = 0.0;
  double jogRateSm = 0.0;   // mass-smoothed audible rate while jogging
  double jogMass = 1.3;     // setJogFeel at knob 0.5
  double jogTouchP = 1.25;  // setJogFeel at knob 0.5
  double jogBrakeSec = 0.02;
  // Release wind-up: after a non-deadStop release while playing, the
  // rate ramps linearly from rampFromRate to effRate() over
  // jogBrakeSec, starting at anchorFrame (posAt integrates it).
  bool jogRamp = false;
  double rampFromRate = 0.0;

  const DeckBuffer* buf() const {
    auto it = buffers.find(activeId);
    return it == buffers.end() ? nullptr : &it->second;
  }
  double durationSec() const {
    const DeckBuffer* b = buf();
    return (b && b->rate > 0) ? double(b->frames) / b->rate : 0.0;
  }
  double effRate() const { return rateMul * trim; }

  // Deck position [s] at engine frame f (device rate devRate).
  double posAt(int64_t f, double devRate) const {
    if (f <= anchorFrame || !playing) return anchorPosSec;
    double elapsed = double(f - anchorFrame) / devRate;
    double rNow = jogActive ? jogRateSm : effRate();
    double adv;
    if (!jogActive && jogRamp && jogBrakeSec > 0) {
      // Integral of the linear release ramp, then plain sailing.
      double r1 = effRate(), T = jogBrakeSec;
      if (elapsed >= T)
        adv = (rampFromRate + r1) * 0.5 * T + r1 * (elapsed - T);
      else
        adv = rampFromRate * elapsed +
              (r1 - rampFromRate) * elapsed * elapsed / (2 * T);
    } else {
      adv = elapsed * rNow;
    }
    double p = anchorPosSec + adv;
    double dur = durationSec();
    if (loopActive && loopEndSec > loopStartSec) {
      double len = loopEndSec - loopStartSec;
      if (rNow > 0 && p >= loopEndSec)
        p = loopStartSec + std::fmod(p - loopStartSec, len);
      else if (rNow < 0 && p <= loopStartSec)
        p = loopEndSec - std::fmod(loopStartSec - p, len);
    }
    if (p < 0) p = 0;
    if (dur > 0 && p > dur) p = dur;
    return p;
  }
};

// ----------------------------------------------------------------- graph
struct DeckEvent {
  int deck;
  double posSec;
  int64_t atFrame;
  int kind = 0;   // 0 = ended, 1 = anchored (jog release), 2 = bend
  double k = 0;   // bend coefficient (kind 2)
};

struct Graph {
  explicit Graph(double devRate) : devRate_(devRate) {}

  std::mutex mtx;
  Deck decks[4];
  std::map<std::string, Automation> params;  // "node.name" -> curve
  std::map<std::string, double> miscParams;  // non-gain params (law, ...)
  bool muted = false;

  // route (spec 4.3): defaults match the BSP fixed route.
  int deckChannel[4] = {0, 1, 2, 3};
  int outChannels = 2;
  int phonesPair = 1;
  int mainsPair = 0;
  bool pedals = false;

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
  double limGainState = 1.0;

  std::vector<DeckEvent> pendingEvents;  // 'ended' events for the reporter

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
    if (node == "masterSend") return 0.0;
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

  // Render one block. Caller holds mtx. Writes `devCh` interleaved
  // channels to deviceOut and the 4ch tap (programme L/R + mains L/R)
  // to tapOut. startFrame is the engine frame of the first sample.
  void renderBlock(int64_t startFrame, int n, int devCh, float* deviceOut,
                   float* tapOut) {
    const int64_t f0 = startFrame, f1 = startFrame + n - 1;
    // Per-block gain ranges for the wired nodes.
    double deckG0[4], deckG1[4], chanG0[4], chanG1[4], cueG0[4], cueG1[4];
    for (int d = 0; d < 4; ++d) {
      char nb[32];
      std::snprintf(nb, sizeof(nb), "deckGain%d", d);
      gainRange(nb, f0, f1, deckG0[d], deckG1[d]);
      std::snprintf(nb, sizeof(nb), "chanGain%d", d);
      gainRange(nb, f0, f1, chanG0[d], chanG1[d]);
      std::snprintf(nb, sizeof(nb), "cue%d", d);
      gainRange(nb, f0, f1, cueG0[d], cueG1[d]);
    }
    double md0, md1, mo0, mo1, cml0, cml1;
    gainRange("masterDry", f0, f1, md0, md1);
    gainRange("mainOut", f0, f1, mo0, mo1);
    gainRange("cueMonLevel", f0, f1, cml0, cml1);

    const int mainsOff = 2 * mainsPair;
    const int phonesOff = 2 * phonesPair;
    const bool havePhones = phonesOff + 1 < devCh && phonesOff != mainsOff;

    for (int i = 0; i < n; ++i) {
      const int64_t f = startFrame + i;
      const double k = n > 1 ? double(i) / double(n - 1) : 0.0;
      double progL = 0, progR = 0, cueL = 0, cueR = 0;
      for (int d = 0; d < 4; ++d) {
        Deck& dk = decks[d];
        const DeckBuffer* b = dk.buf();
        if (!b || b->frames == 0) continue;
        double posSec;
        if (dk.jogActive) {
          // Jog integration: ease the audible rate toward the hand
          // (scratch) or the bent transport rate (edge/CDJ), with the
          // mass as the inertia time constant, and step the anchor
          // one frame. Position follows the hand; a still hand
          // (hand == 0) freezes the record.
          double target = dk.jogScratch
                              ? dk.jogHand
                              : dk.effRate() * (1.0 + dk.jogHand);
          double tau = 0.02 * dk.jogMass;  // seconds (推定 scale)
          double a = 1.0 - std::exp(-1.0 / (tau * devRate_));
          dk.jogRateSm += (target - dk.jogRateSm) * a;
          if (dk.playing) {
            double np = dk.anchorPosSec + dk.jogRateSm / devRate_;
            double dur = dk.durationSec();
            if (dk.loopActive && dk.loopEndSec > dk.loopStartSec) {
              double len = dk.loopEndSec - dk.loopStartSec;
              if (dk.jogRateSm > 0 && np >= dk.loopEndSec)
                np = dk.loopStartSec + std::fmod(np - dk.loopStartSec, len);
              else if (dk.jogRateSm < 0 && np <= dk.loopStartSec)
                np = dk.loopEndSec - std::fmod(dk.loopStartSec - np, len);
            }
            if (np < 0) np = 0;
            if (dur > 0 && np > dur) np = dur;
            dk.anchorPosSec = np;
          }
          dk.anchorFrame = f;
          posSec = dk.anchorPosSec;
        } else {
          posSec = dk.posAt(f, devRate_);
        }
        double sl = 0, sr = 0;
        // Audible while playing, or while scratching a paused deck
        // (cue scrub; 推定 — the worklet defines the official gate).
        bool audible = dk.playing || (dk.jogActive && dk.jogScratch);
        if (audible && posSec >= 0 && posSec < dk.durationSec()) {
          double sp = posSec * b->rate;  // source frame position
          int64_t i0 = int64_t(sp);
          double frac = sp - double(i0);
          if (i0 < 0) { i0 = 0; frac = 0; }
          if (i0 >= b->frames) i0 = b->frames - 1;
          int64_t i1 = std::min(i0 + 1, b->frames - 1);
          sl = b->ch[0][size_t(i0)] * (1 - frac) + b->ch[0][size_t(i1)] * frac;
          if (b->channels > 1)
            sr = b->ch[1][size_t(i0)] * (1 - frac) +
                 b->ch[1][size_t(i1)] * frac;
          else
            sr = sl;
        }
        // End-of-track: stop the deck and report once (spec 4.2.1
        // ended). Suppressed while jogging: the hand owns the
        // playhead and may hold the deck at the boundary.
        if (dk.playing && !dk.jogActive && !dk.loopActive &&
            dk.effRate() > 0 && posSec >= dk.durationSec() &&
            !dk.endedSent) {
          dk.endedSent = true;
          dk.playing = false;
          dk.anchorFrame = f;
          dk.anchorPosSec = dk.durationSec();
          pendingEvents.push_back({d, dk.anchorPosSec, f});
        } else if (dk.playing && !dk.jogActive && !dk.loopActive &&
                   dk.effRate() < 0 && posSec <= 0 && dk.anchorPosSec > 0 &&
                   !dk.endedSent) {
          dk.endedSent = true;
          dk.playing = false;
          dk.anchorFrame = f;
          dk.anchorPosSec = 0;
          pendingEvents.push_back({d, 0, f});
        }
        double g = dk.gain * (deckG0[d] + (deckG1[d] - deckG0[d]) * k) *
                   (chanG0[d] + (chanG1[d] - chanG0[d]) * k);
        double cl = sl * g, cr = sr * g;
        progL += cl;
        progR += cr;
        double cg = cueG0[d] + (cueG1[d] - cueG0[d]) * k;
        cueL += cl * cg;
        cueR += cr * cg;
        double pk = std::max(std::fabs(cl), std::fabs(cr));
        if (pk > stripPeak[d]) stripPeak[d] = pk;
      }
      // Voice (remote partner) into the programme bus, pre-limiter.
      float vl, vr;
      voicePull(vl, vr);
      progL += vl;
      progR += vr;

      progL *= md0 + (md1 - md0) * k;
      progR *= md0 + (md1 - md0) * k;

      // Master limiter: smoothed peak gain, ceiling 0.99. (The page's
      // `law` worklet param is tracked but its curve is worklet-internal;
      // this is a sane default law, not the page's.)
      double peak = std::max(std::fabs(progL), std::fabs(progR));
      double target = peak > 0.99 ? 0.99 / peak : 1.0;
      double coef = target < limGainState ? 0.35 : 0.002;  // fast attack
      limGainState += (target - limGainState) * coef;
      if (limGainState < limMinGain) limMinGain = limGainState;
      progL *= limGainState;
      progR *= limGainState;

      double og = mo0 + (mo1 - mo0) * k;
      progL *= og;
      progR *= og;

      if (std::fabs(progL) > masterPeakL) masterPeakL = std::fabs(progL);
      if (std::fabs(progR) > masterPeakR) masterPeakR = std::fabs(progR);
      masterSq += progL * progL + progR * progR;
      masterCount += 2;

      double mL = muted ? 0 : progL, mR = muted ? 0 : progR;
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
        double pg = cml0 + (cml1 - cml0) * k;
        out[phonesOff] = float(muted ? 0 : cueL * pg);
        out[phonesOff + 1] = float(muted ? 0 : cueR * pg);
      }
      // Tap: programme = post-limiter/master programme bus (pre-mute,
      // so recordings keep flowing when the page mutes the monitors is
      // NOT assumed — mute gates it too, matching "engine output mute");
      // mains = what actually went to the mains pair.
      float* tap = tapOut + size_t(i) * 4;
      tap[0] = float(muted ? 0 : progL);
      tap[1] = float(muted ? 0 : progR);
      tap[2] = float(mL);
      tap[3] = float(mR);
    }
    // Periodic automation pruning for the wired nodes.
    for (auto& kv : params) kv.second.prune(f0, devRate_);
  }
};
