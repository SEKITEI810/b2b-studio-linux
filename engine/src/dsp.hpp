// dsp.hpp — DSP units ported from the page's own AudioWorklet code
// (worklets/dj-engine.js, fetched from b2bstudio.live for analysis).
// Coefficients, laws and state machines follow the worklet sources as
// closely as the code allows; deviations are documented in README.md.
// State is kept in double precision (the worklets use JS doubles too).
#pragma once
#include <cmath>
#include <algorithm>
#include <cstring>
#include <vector>

namespace dsp {

constexpr double kPi = 3.14159265358979323846;

struct Biquad {
  double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
  double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
  void reset() { x1 = x2 = y1 = y2 = 0; }
  void identity() { b0 = 1; b1 = b2 = a1 = a2 = 0; }
  void lowpass(double fc, double q, double sr) {
    double w = 2 * kPi * std::min(fc, sr * .49) / sr, c = std::cos(w),
           n = std::sin(w) / (2 * q), r = 1 + n;
    b0 = (1 - c) / 2 / r; b1 = (1 - c) / r; b2 = (1 - c) / 2 / r;
    a1 = -2 * c / r; a2 = (1 - n) / r;
  }
  void highpass(double fc, double q, double sr) {
    double w = 2 * kPi * std::min(fc, sr * .49) / sr, c = std::cos(w),
           n = std::sin(w) / (2 * q), r = 1 + n;
    b0 = (1 + c) / 2 / r; b1 = -(1 + c) / r; b2 = (1 + c) / 2 / r;
    a1 = -2 * c / r; a2 = (1 - n) / r;
  }
  void peaking(double fc, double q, double gainDb, double sr) {
    double i = std::pow(10.0, gainDb / 40), w = 2 * kPi * std::min(fc, sr * .49) / sr,
           n = std::cos(w), f = std::sin(w) / (2 * q), l = 1 + f / i;
    b0 = (1 + f * i) / l; b1 = -2 * n / l; b2 = (1 - f * i) / l;
    a1 = -2 * n / l; a2 = (1 - f / i) / l;
  }
  void lowShelf(double fc, double gainDb, double sr, double slope = 1) {
    double i = std::pow(10.0, gainDb / 40), w = 2 * kPi * std::min(fc, sr * .49) / sr,
           n = std::cos(w),
           f = std::sin(w) / 2 * std::sqrt((i + 1 / i) * (1 / slope - 1) + 2),
           l = 2 * std::sqrt(i) * f, o = i + 1 + (i - 1) * n + l;
    b0 = i * (i + 1 - (i - 1) * n + l) / o; b1 = 2 * i * (i - 1 - (i + 1) * n) / o;
    b2 = i * (i + 1 - (i - 1) * n - l) / o; a1 = -2 * (i - 1 + (i + 1) * n) / o;
    a2 = (i + 1 + (i - 1) * n - l) / o;
  }
  void highShelf(double fc, double gainDb, double sr, double slope = 1) {
    double i = std::pow(10.0, gainDb / 40), w = 2 * kPi * std::min(fc, sr * .49) / sr,
           n = std::cos(w),
           f = std::sin(w) / 2 * std::sqrt((i + 1 / i) * (1 / slope - 1) + 2),
           l = 2 * std::sqrt(i) * f, o = i + 1 - (i - 1) * n + l;
    b0 = i * (i + 1 + (i - 1) * n + l) / o; b1 = -2 * i * (i - 1 + (i + 1) * n) / o;
    b2 = i * (i + 1 + (i - 1) * n - l) / o; a1 = 2 * (i - 1 - (i + 1) * n) / o;
    a2 = (i + 1 - (i - 1) * n - l) / o;
  }
  // First-order "analog" shelves used by the V10 EQ (gain is LINEAR).
  void lowShelf1(double fc, double linGain, double sr) {
    double e = std::tan(kPi * std::min(fc, sr * .49) / sr), i = 1 + e;
    b0 = (1 + linGain * e) / i; b1 = (linGain * e - 1) / i; b2 = 0;
    a1 = (e - 1) / i; a2 = 0;
  }
  void highShelf1(double fc, double linGain, double sr) {
    double e = std::tan(kPi * std::min(fc, sr * .49) / sr), i = 1 + e;
    b0 = (linGain + e) / i; b1 = (e - linGain) / i; b2 = 0;
    a1 = (e - 1) / i; a2 = 0;
  }
  double process(double t) {
    double h = b0 * t + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
    x2 = x1; x1 = t; y2 = y1; y1 = h;
    return h;
  }
};

// Zavalishin SVF with lo/bp/hi taps (worklet SVF class).
struct SVF {
  double ic1 = 0, ic2 = 0, g = 0, k = 0, a1 = 0, a2 = 0, a3 = 0;
  double lo = 0, bp = 0, hi = 0;
  double _fc = -1, _q = -1, _sr = 0;
  void reset() { ic1 = ic2 = 0; }
  void set(double fc, double q, double sr) {
    if (fc == _fc && q == _q && sr == _sr) return;
    _fc = fc; _q = q; _sr = sr;
    double e = std::min(std::max(fc, 5.0), sr * .49);
    g = std::tan(kPi * e / sr);
    k = 1 / std::max(q, .025);
    a1 = 1 / (1 + g * (g + k)); a2 = g * a1; a3 = g * a2;
    lo = bp = hi = 0;
  }
  void process(double t) {
    double h = t - ic2, s = a1 * ic1 + a2 * h, e = ic2 + a2 * ic1 + a3 * h;
    ic1 = 2 * s - ic1; ic2 = 2 * e - ic2;
    lo = e; bp = s; hi = t - k * s - e;
  }
};

// ---- shared knob laws (worklet header functions) ----
inline double killBandA(double p) { return p <= 0 ? 0 : p >= 1 ? 2 : p * 2; }
inline double djmMidDb(double p) { return p >= .5 ? (p - .5) / .5 * 6 : (1 - p / .5) * -26; }
inline double v10TrimGain(double p) {
  if (p <= .001) return 0;
  if (p >= .5) return std::pow(10.0, (p - .5) * 18 / 20);
  double t = 1 - p / .5;
  return std::pow(10.0, -70 * t * t / 20);
}
inline double xoneTrimGain(double p) {
  if (p <= .001) return 0;
  if (p >= .5) return std::pow(10.0, (p - .5) * 20 / 20);
  double t = 1 - p / .5;
  return std::pow(10.0, -70 * t * t / 20);
}
constexpr double kKillSplit = 0.6435942529055827;  // sqrt(sqrt(2)-1)
constexpr double kDjmRail = 8.0;
inline double railTanh(double u) {  // Xone/M1 rail: knee 2.4, span 1.6
  double a = std::fabs(u);
  if (a > 2.4) { double w = 2.4 + 1.6 * std::tanh((a - 2.4) / 1.6); return u < 0 ? -w : w; }
  return u;
}

// ---- MasterIso (worklet master-iso) ----
// 3-band isolator (300 Hz / 4 kHz cascaded-biquad crossovers, band law
// kill..+9 dB, gains + wet mix smoothed), master filter (single biquad,
// LP below centre / HP above centre, 20 Hz..20 kHz exponential), and for
// model >= 2.5 the "M1" 3-band EQ (320 shelf / 1 kHz peak / 8900 shelf)
// gated by eqOn. Follows the worklet process() structure.
struct MasterIso {
  struct Params {
    double on = 0, lo = .5, mid = .5, hi = .5;
    double filter = .5, filterMode = 0, filterRes = 0;
    double model = 0, eqLf = .5, eqMf = .5, eqHf = .5, eqOn = 0;
  };
  Params p;
  Biquad lpLo[2][2], hpLo[2][2], lpMid[2][2], hpMid[2][2];
  Biquad mf[2];
  Biquad eq[2][3];
  double gLo = 1, gMid = 1, gHi = 1;  // smoothed band gains (isoG)
  double isoWet = 0;                  // wet crossfade 0..1
  double mfNorm = .5;                 // smoothed filter knob
  double mfMix = 0;                   // filter wet ramp 0..1
  bool mfRunning = false;
  double smLf = .5, smMf = .5, smHf = .5;  // smoothed M1 knobs
  static double bandGain(double y) {
    return y >= .5 ? 1 + (y - .5) / .5 * (std::pow(10.0, 9.0 / 20) - 1) : y / .5;
  }
  static double m1EqDb(double k) { return k >= .5 ? (k - .5) / .5 * 6 : -(1 - k / .5) * 20; }
  void resetFilters() {
    for (int c = 0; c < 2; c++) {
      for (int i = 0; i < 2; i++) { lpLo[c][i].reset(); hpLo[c][i].reset(); lpMid[c][i].reset(); hpMid[c][i].reset(); }
      mf[c].reset();
      for (int i = 0; i < 3; i++) eq[c][i].reset();
    }
  }
  // Process one stereo frame in place.
  void process(double& L, double& R, double sr) {
    double in[2] = {L, R};
    double out[2] = {L, R};
    bool on = p.on >= .5;
    double tLo = on ? bandGain(p.lo) : 1, tMid = on ? bandGain(p.mid) : 1,
           tHi = on ? bandGain(p.hi) : 1;
    bool flat = !on || (tLo == 1 && tMid == 1 && tHi == 1);
    double wetT = flat ? 0 : 1;
    bool skip = flat && isoWet == 0;
    double aG = 1 - std::exp(-1 / (.005 * sr));   // isoAg ~5 ms
    double aW = 1 - std::exp(-1 / (.010 * sr));   // isoAw ~10 ms
    // master filter setup
    double aN = 1 - std::exp(-1 / (.0107 * sr));  // mfNorm .25/quantum equivalent
    mfNorm += (p.filter - mfNorm) * aN;
    if (std::fabs(p.filter - mfNorm) < 1e-4) mfNorm = p.filter;
    int fm = (int)p.filterMode;
    bool q = (fm == 1 && mfNorm < .4995) || (fm == 2 && mfNorm > .5005);
    bool j = (fm == 1 || fm == 2);
    double fq = .7 + p.filterRes * 7;
    if (q) {
      double y = fm == 1 ? mfNorm / .5 : (mfNorm - .5) / .5;
      double fc = 20 * std::pow(1000.0, y);
      for (int c = 0; c < 2; c++) { if (fm == 1) mf[c].lowpass(fc, fq, sr); else mf[c].highpass(fc, fq, sr); }
    } else if (j && mfMix == 0) {
      for (int c = 0; c < 2; c++) { if (fm == 1) mf[c].lowpass(20000, fq, sr); else mf[c].highpass(20, fq, sr); }
    }
    bool pt = q || j || mfMix > 0;
    if (!pt && mfRunning) { mf[0].reset(); mf[1].reset(); }
    mfRunning = pt;
    double mfStep = 1 / (.008 * sr);
    // M1 EQ setup
    bool m1 = p.model >= 2.5;
    bool eqActive = false;
    double dbs[3] = {0, 0, 0};
    if (m1) {
      double aS = 1 - std::exp(-1 / (.0107 * sr));
      smLf += (p.eqLf - smLf) * aS; smMf += (p.eqMf - smMf) * aS; smHf += (p.eqHf - smHf) * aS;
      dbs[0] = m1EqDb(smLf); dbs[1] = m1EqDb(smMf); dbs[2] = m1EqDb(smHf);
      eqActive = p.eqOn >= .5 && (std::fabs(dbs[0]) > .01 || std::fabs(dbs[1]) > .01 || std::fabs(dbs[2]) > .01);
      for (int c = 0; c < 2; c++) {
        eq[c][0].lowShelf(320, p.eqOn >= .5 ? dbs[0] : 0, sr);
        eq[c][1].peaking(1000, .4, p.eqOn >= .5 ? dbs[1] : 0, sr);
        eq[c][2].highShelf(8900, p.eqOn >= .5 ? dbs[2] : 0, sr);
      }
    }
    for (int c = 0; c < 2; c++) {
      lpLo[c][0].lowpass(300, .7071, sr); lpLo[c][1].lowpass(300, .7071, sr);
      hpLo[c][0].highpass(300, .7071, sr); hpLo[c][1].highpass(300, .7071, sr);
      lpMid[c][0].lowpass(4000, .7071, sr); lpMid[c][1].lowpass(4000, .7071, sr);
      hpMid[c][0].highpass(4000, .7071, sr); hpMid[c][1].highpass(4000, .7071, sr);
      double Y = in[c];
      double b = lpLo[c][1].process(lpLo[c][0].process(Y));
      double k = hpLo[c][1].process(hpLo[c][0].process(Y));
      double d = lpMid[c][1].process(lpMid[c][0].process(k));
      double M = hpMid[c][1].process(hpMid[c][0].process(k));
      double N = Y;
      if (!skip) {
        gLo += (tLo - gLo) * aG; gMid += (tMid - gMid) * aG; gHi += (tHi - gHi) * aG;
        isoWet += (wetT - isoWet) * aW;
        double A = b * gLo + d * gMid + M * gHi;
        N = isoWet == 1 ? A : Y + (A - Y) * isoWet;
      }
      if (m1) {
        double qq = eq[c][2].process(eq[c][1].process(eq[c][0].process(N)));
        if (eqActive) N = qq;
      }
      if (pt) {
        double A = mf[c].process(N);
        double target = q ? 1 : 0;
        if (mfMix != target) mfMix = target == 1 ? std::min(1.0, mfMix + mfStep) : std::max(0.0, mfMix - mfStep);
        N = mfMix == 1 ? A : (mfMix > 0 ? N + (A - N) * mfMix : N);
      }
      out[c] = N;
    }
    L = out[0]; R = out[1];
    if (!(L == L) || !(R == R)) {  // NaN guard (worklet behaviour)
      L = R = 0;
      resetFilters();
    }
  }
};

// ---- MasterLimiter (worklet master-limiter) ----
// Ceiling 0.98. law>=.5: single feedforward envelope (0.8 ms attack /
// 120 ms release). law<.5: dual fast/slow envelope machine with hold
// (constants below, verbatim). model>=.5: Xone rail soft-clip before the
// limiter + -3 dB output pad. Final tanh saturation above the ceiling.
struct MasterLimiter {
  struct Params { double on = 1, model = 0, law = 0; };
  Params p;
  double gr = 1, minGr = 1, holdG = 1, fast = 1, slow = 1;
  double sinceOver = 0, sinceNeed = 1e9, sinceEvent = 1e9;
  bool repeat = false;
  static constexpr double kCeil = .98;
  static constexpr double LIM_HOLD_S = .025, LIM_REL_FAST_S = .05,
                          LIM_SLOW_ATK_S = .1, LIM_REL_SLOW_S = 2.5,
                          LIM_OVER_S = .6, LIM_REL_BACK_S = .25,
                          LIM_DEEP = 1.1885022274370185;
  static constexpr double XONE_RAIL_KNEE = 2.4, XONE_RAIL_SPAN = 1.6,
                          XONE_OUT_PAD = .7079457843841379;
  double takeMinGr() { double g = minGr; minGr = 1; return g; }
  void process(double& L, double& R, double sr) {
    bool on = p.on >= .5, law = p.law >= .5, xone = p.model >= .5;
    double l = 1 - std::exp(-1 / (8e-4 * sr));
    double o = 1 - std::exp(-1 / (.12 * sr));
    double RF = 1 - std::exp(-1 / (LIM_REL_FAST_S * sr));
    double LA = 1 - std::exp(-1 / (LIM_SLOW_ATK_S * sr));
    double FS = 1 - std::exp(-1 / (LIM_REL_SLOW_S * sr));
    double DB = 1 - std::exp(-1 / (LIM_REL_BACK_S * sr));
    double holdN = std::round(LIM_HOLD_S * sr), overN = std::round(LIM_OVER_S * sr);
    if (!(gr > 0 && gr <= 1)) gr = 1;
    if (!(holdG > 0 && holdG <= 1)) holdG = 1;
    if (!(fast > 0 && fast <= 1)) fast = 1;
    if (!(slow > 0 && slow <= 1)) slow = 1;
    if (!(sinceOver >= 0)) sinceOver = 0;
    if (!(sinceNeed >= 0)) sinceNeed = 1e9;
    if (!(sinceEvent >= 0)) sinceEvent = 1e9;
    double m = L, q = R;
    if (xone) {
      double S = std::fabs(m), T = std::fabs(q);
      if (S > XONE_RAIL_KNEE || T > XONE_RAIL_KNEE) {
        if (S > XONE_RAIL_KNEE) { double nt = XONE_RAIL_KNEE + XONE_RAIL_SPAN * std::tanh((S - XONE_RAIL_KNEE) / XONE_RAIL_SPAN); m = m < 0 ? -nt : nt; }
        if (T > XONE_RAIL_KNEE) { double nt = XONE_RAIL_KNEE + XONE_RAIL_SPAN * std::tanh((T - XONE_RAIL_KNEE) / XONE_RAIL_SPAN); q = q < 0 ? -nt : nt; }
        double U = std::max(std::fabs(m), std::fabs(q)) / std::max(S, T);
        if (U < minGr) minGr = U;
      }
      m *= XONE_OUT_PAD; q *= XONE_OUT_PAD;
    }
    double Q = std::max(std::fabs(m), std::fabs(q));
    if (law) {
      double S = (on && Q * gr > kCeil) ? kCeil / std::max(1e-6, Q) : 1;
      gr += (std::min(S, 1.0) - gr) * (S < gr ? l : o);
    } else {
      double S = (on && Q > kCeil) ? kCeil / std::max(1e-6, Q) : 1;
      if (S < 1 && S < slow * LIM_DEEP) sinceOver = 0; else if (sinceOver < overN) sinceOver++;
      if (S < 1) { if (sinceNeed >= holdN) { repeat = sinceEvent < overN; sinceEvent = 0; } sinceNeed = 0; }
      else if (sinceNeed < holdN) sinceNeed++;
      if (sinceEvent < overN) sinceEvent++;
      if (S <= holdG) { holdG = S; holdN_ = holdN; }
      else if (holdN_ > 0) holdN_--;
      else holdG = S;
      double hg = holdG;
      if (hg < fast) fast = hg; else fast += (hg - fast) * RF;
      if (hg < slow) { if (repeat) slow += (hg - slow) * LA; }
      else slow += (hg - slow) * (sinceOver >= overN ? DB : FS);
      gr = fast < slow ? fast : slow;
    }
    if (gr < minGr) minGr = gr;
    double j = m * gr, I = q * gr;
    double pt = std::fabs(j);
    if (pt > kCeil) { double S = kCeil + (1 - kCeil) * std::tanh((pt - kCeil) / (1 - kCeil)); j = j < 0 ? -S : S; }
    double J = std::fabs(I);
    if (J > kCeil) { double S = kCeil + (1 - kCeil) * std::tanh((J - kCeil) / (1 - kCeil)); I = I < 0 ? -S : S; }
    if (!(j == j)) j = 0;
    if (!(I == I)) I = 0;
    L = j; R = I;
  }
  double holdN_ = 0;
};

// ---- PlateVerb (worklet PlateVerb, Dattorro plate, ref rate 29761) ----
struct PlateVerb {
  struct Line { std::vector<float> buf; double len = 0; int w = 0; };
  static constexpr double REF = 29761.0;
  Line inAp[4], modAp[2], del1[2], apT[2], del2[2];
  double inApG[4] = {.75, .75, .625, .625};
  struct Tap { const Line* line; double pos; double g; };
  Tap tapsL[7], tapsR[7];
  double dampSt[2] = {0, 0}, bwSt = 0, fb[2] = {0, 0}, ph = 0;
  double decay = .7, dampC = .4, bwC = .7;
  double modDepth = 0, modRate = 0, sz = 1, szT = 1, szL = 1;
  bool szFresh = true;
  double szStep = 0, szK = 0, sr_ = 48000;
  double yL = 0, yR = 0;
  PlateVerb() { init(48000); }
  void init(double sr) {
    sr_ = sr;
    double h = sr / REF;
    auto mk = [&](double samples, int extra = 0) {
      Line L; L.len = std::round(samples * h);
      L.buf.assign((size_t)std::max(4.0, std::ceil(samples * h) + extra), 0.f);
      return L;
    };
    const double ia[4] = {142, 107, 379, 277};
    for (int i = 0; i < 4; i++) inAp[i] = mk(ia[i]);
    modAp[0] = mk(672, 64); modAp[1] = mk(908, 64);
    del1[0] = mk(4453); del1[1] = mk(4217);
    apT[0] = mk(1800); apT[1] = mk(2656);
    del2[0] = mk(3720); del2[1] = mk(3163);
    auto T = [&](const Line* l, double pos, double g) { return Tap{l, std::round(pos * h), g}; };
    tapsL[0] = T(&del1[1], 266, .6);  tapsL[1] = T(&del1[1], 2974, .6);
    tapsL[2] = T(&apT[1], 1913, -.6); tapsL[3] = T(&del2[1], 1996, .6);
    tapsL[4] = T(&del1[0], 1990, -.6); tapsL[5] = T(&apT[0], 187, -.6);
    tapsL[6] = T(&del2[0], 1066, -.6);
    tapsR[0] = T(&del1[0], 353, .6);  tapsR[1] = T(&del1[0], 3627, .6);
    tapsR[2] = T(&apT[0], 1228, -.6); tapsR[3] = T(&del2[0], 2673, .6);
    tapsR[4] = T(&del1[1], 2111, -.6); tapsR[5] = T(&apT[1], 335, -.6);
    tapsR[6] = T(&del2[1], 121, -.6);
    modDepth = std::min(60.0, 6 * h);
    modRate = 2 * kPi * .9 / sr;
    szStep = 1 / (.35 * sr);
    szK = 1 - std::exp(-1 / (.02 * sr));
  }
  void set(double decay_, double damp, double bw, double size = 1) {
    decay = decay_; dampC = damp; bwC = bw; szT = size;
    if (szFresh) { sz = size; szL = size; szFresh = false; }
  }
  void reset() {
    for (auto& l : inAp) std::fill(l.buf.begin(), l.buf.end(), 0.f);
    for (auto* set : {modAp, del1, apT, del2}) for (int i = 0; i < 2; i++) std::fill(set[i].buf.begin(), set[i].buf.end(), 0.f);
    dampSt[0] = dampSt[1] = bwSt = fb[0] = fb[1] = ph = 0;
    szFresh = true; yL = yR = 0;
  }
  static double rd(const Line& t, double h) {
    int s = (int)t.buf.size();
    double e = std::fmod(std::fmod(t.w - h, (double)s) + s, (double)s);
    int i = (int)e; double a = e - i; int n = i + 1 >= s ? 0 : i + 1;
    return t.buf[i] * (1 - a) + t.buf[n] * a;
  }
  static double rd3(const Line& t, double h) {
    int s = (int)t.buf.size();
    double e = std::fmod(std::fmod(t.w - h, (double)s) + s, (double)s);
    int i = (int)e; double a = e - i;
    int n = i == 0 ? s - 1 : i - 1, r = i + 1 >= s ? i + 1 - s : i + 1, f = i + 2 >= s ? i + 2 - s : i + 2;
    double l = t.buf[n], o = t.buf[i], R = t.buf[r], Lf = t.buf[f];
    double F = .5 * (R - l), D = l - 2.5 * o + 2 * R - .5 * Lf;
    return (((.5 * (Lf - l) + 1.5 * (o - R)) * a + D) * a + F) * a + o;
  }
  static void wr(Line& t, double v) {
    t.buf[t.w] = (float)v;
    t.w = t.w + 1 >= (int)t.buf.size() ? 0 : t.w + 1;
  }
  void tick(double in) {
    bwSt += (in - bwSt) * bwC;
    double h = bwSt;
    for (int i = 0; i < 4; i++) {
      double R = rd(inAp[i], inAp[i].len), L = h + R * inApG[i];
      wr(inAp[i], L); h = R - inApG[i] * L;
    }
    double sd = szT - szL;
    szL += sd > szStep ? szStep : sd < -szStep ? -szStep : sd;
    sz += (szL - sz) * szK;
    double a = std::sin(ph) * modDepth, n = std::cos(ph) * modDepth;
    ph += modRate; if (ph > 2 * kPi) ph -= 2 * kPi;
    for (int l = 0; l < 2; l++) {
      double o = h + fb[1 - l] * decay;
      double Ld = modAp[l].len * sz + (l == 0 ? a : n);
      double F = rd3(modAp[l], Ld);
      double D = o + F * .7;
      wr(modAp[l], D); o = F - .7 * D;
      wr(del1[l], o);
      o = rd(del1[l], del1[l].len * sz);
      dampSt[l] += (o - dampSt[l]) * dampC;
      o = dampSt[l] * decay;
      double z = rd(apT[l], apT[l].len * sz);
      double O = o + z * .5;
      wr(apT[l], O); o = z - .5 * O;
      wr(del2[l], o);
      fb[l] = rd(del2[l], del2[l].len * sz);
    }
    double r = 0, f = 0;
    for (auto& t : tapsL) r += t.g * rd(*t.line, t.pos * sz);
    for (auto& t : tapsR) f += t.g * rd(*t.line, t.pos * sz);
    yL = r; yR = f;
  }
};

// ---- SendFx (worklet send-fx) ----
// type -1 off; 0/1/2 feedback delays (time ranges [.05,.18]/[.25,.8]/
// [.08,.5] s by `time`, feedback by `size`, type 2 = smoothed-chase tap);
// 3 = plate reverb (RT60 2.5..21 s by `time`). Tone morph + type-switch
// fades follow the worklet.
struct SendFxUnit {
  struct Params { double type = -1, size = .5, time = .5, tone = .5; };
  Params p;
  std::vector<float> bufL, bufR;
  int bufN = 0, w = 0;
  double lpL = 0, lpR = 0, tnLpL = 0, tnLpR = 0, tnHpL = 0, tnHpR = 0;
  int lastType = -2;
  PlateVerb plate;
  double dS = -1, dS1 = -1, fbS = -1, toneS = .5, fade = 1, inG = 1;
  double tapA = -1, tapB = 0, xf = 1, jL = 0, jR = 0;
  bool plateInit = false;
  void ensure(double sr) {
    int n = (int)std::ceil(2 * sr);
    if (bufN != n) { bufL.assign(n, 0.f); bufR.assign(n, 0.f); bufN = n; w = 0; }
    if (!plateInit) { plate.init(sr); plateInit = true; }
  }
  double rd(const std::vector<float>& t, double h) const {
    double e = std::fmod(std::fmod(w - h, (double)bufN) + bufN, (double)bufN);
    int i = (int)e; double a = e - i; int n = i + 1 >= bufN ? 0 : i + 1;
    return t[i] * (1 - a) + t[n] * a;
  }
  void jumpRead(double t) {
    if (tapA < 0) tapA = t;
    if (xf >= 1) {
      if (std::fabs(t - tapA) > .5) { tapB = t; xf = 0; } else tapA = t;
    }
    if (xf >= 1) { jL = rd(bufL, tapA); jR = rd(bufR, tapA); return; }
    xf = std::min(1.0, xf + xfStep_);
    double hh = std::cos(xf * kPi * .5), ss = std::sin(xf * kPi * .5);
    jL = rd(bufL, tapA) * hh + rd(bufL, tapB) * ss;
    jR = rd(bufR, tapA) * hh + rd(bufR, tapB) * ss;
    if (xf >= 1) tapA = tapB;
  }
  double xfStep_ = 0, fadeStep_ = 0;
  void toneFilter(double* L, double* R, int n, double tone, double sr) {
    double i = toneS + (tone - toneS) * .25;
    if (std::fabs(i - tone) < 1e-4) i = tone;
    toneS = i;
    double a = 1 - std::exp(-2 * kPi * (320 * std::pow(50.0, std::min(i, .5) * 2)) / sr);
    double nn = 1 - std::exp(-2 * kPi * (18 * std::pow(160.0, std::max(i - .5, 0.0) * 2)) / sr);
    bool lp = i < .5, hp = i > .5;
    for (int s = 0; s < n; s++) {
      double o = L[s];
      tnLpL += (o - tnLpL) * a; tnHpL += (o - tnHpL) * nn;
      if (lp) L[s] = tnLpL; else if (hp) L[s] = o - tnHpL;
      double r2 = R[s];
      tnLpR += (r2 - tnLpR) * a; tnHpR += (r2 - tnHpR) * nn;
      if (lp) R[s] = tnLpR; else if (hp) R[s] = r2 - tnHpR;
    }
  }
  void fadeOut(double* L, double* R, int n, bool switching) {
    double target = switching ? 0 : 1;
    if (fade == target) return;
    double a = fade;
    for (int s = 0; s < n; s++) {
      a = switching ? std::max(0.0, a - fadeStep_) : std::min(1.0, a + fadeStep_);
      L[s] *= a; R[s] *= a;
    }
    fade = a;
  }
  void processBlock(const double* inL, const double* inR, double* outL, double* outR, int n, double sr) {
    ensure(sr);
    xfStep_ = 1 / (.04 * sr); fadeStep_ = 1 / (.008 * sr);
    int R = (int)std::lround(p.type);
    if (R != lastType && (lastType < 0 || fade == 0)) {
      lastType = R;
      std::fill(bufL.begin(), bufL.end(), 0.f); std::fill(bufR.begin(), bufR.end(), 0.f);
      lpL = lpR = tnLpL = tnLpR = tnHpL = tnHpR = 0;
      plate.reset(); fade = 1; inG = 0; dS = dS1 = fbS = -1; tapA = -1; xf = 1;
    }
    int g = lastType;
    bool switching = R != g;
    if (g < 0) { std::fill(outL, outL + n, 0.0); std::fill(outR, outR + n, 0.0); return; }
    double F = p.time, Sz = p.size, D = p.tone;
    if (g <= 2) {
      double x = 1 - std::exp(-2 * kPi * (g == 2 ? 2200 : 6500) / sr);
      const double V[3][2] = {{.05, .18}, {.25, .8}, {.08, .5}};
      double m = (V[g][0] + (V[g][1] - V[g][0]) * F) * sr;
      double P = g == 2 ? .5 + Sz * .45 : .1 + Sz * .5;
      if (dS < 0) dS = dS1 = m;
      if (fbS < 0) fbS = P;
      double Q = dS, jj = dS1, I = fbS;
      double aD = 1 - std::exp(-1 / (.04 * sr)), aF = 1 - std::exp(-1 / (.01 * sr));
      bool pt = g == 2;
      for (int s = 0; s < n; s++) {
        double rdL, rdR;
        if (pt) {
          jj += (m - jj) * aD;
          Q += .5 * std::tanh((jj - Q) * aD / .5);
          rdL = rd(bufL, Q); rdR = rd(bufR, Q);
        } else {
          jumpRead(m); rdL = jL; rdR = jR;
        }
        I += (P - I) * aF;
        if (inG < 1) inG = std::min(1.0, inG + fadeStep_);
        lpL += (rdL - lpL) * x; lpR += (rdR - lpR) * x;
        bufL[w] = (float)(inL[s] * inG + lpL * I);
        bufR[w] = (float)(inR[s] * inG + lpR * I);
        w = w + 1 >= bufN ? 0 : w + 1;
        outL[s] = rdL; outR[s] = rdR;
      }
      bool J = std::fabs(m - jj) < 1e-6 && std::fabs(m - Q) < 1e-6;
      dS = J ? m : Q; dS1 = J ? m : jj;
      fbS = std::fabs(P - I) < 1e-6 ? P : I;
      toneFilter(outL, outR, n, D, sr);
      fadeOut(outL, outR, n, switching);
      return;
    }
    // plate
    double rt60 = 2.5 * std::pow(21 / 2.5, F);
    double G = std::pow(10.0, -1.5 * (10794.5 / 29761.0) / rt60);
    plate.set(G, 1, .7);
    double it = std::max(1.0, Sz * .09 * sr);
    double at = .7455 * .9 * (1.35 - (.6 + F * .39) * .6);  // sendTrim(F)
    for (int s = 0; s < n; s++) {
      if (inG < 1) inG = std::min(1.0, inG + fadeStep_);
      bufL[w] = (float)(inL[s] * inG); bufR[w] = (float)(inR[s] * inG);
      w = w + 1 >= bufN ? 0 : w + 1;
      jumpRead(it);
      plate.tick((jL + jR) * .5);
      outL[s] = plate.yL * at; outR[s] = plate.yR * at;
    }
    toneFilter(outL, outR, n, D, sr);
    fadeOut(outL, outR, n, switching);
  }
};

// ---- ChannelStrip (worklet channel-strip) ----
// Model 0 (DJM-V10 style) is ported in full: trim law, kill-band EQ
// (dual first-order shelves + DJM mids), SVF filter shapes 0..3 with
// crossfade, feedforward comp, fader law, ±8 rail, pre/post-EQ cue tap.
// Models 1 (Xone) / 2 (A9) / 3 (M1): trim & fader laws ported where they
// are simple closed forms (Xone trim); the EQ/filter voicing falls back
// to the model-0 topology and the model-specific extras (Xone mids,
// A9 isolator + colour FX, M1 contour/sculpt/drive) are NOT ported —
// see README. Params follow the worklet descriptor defaults.
struct ChannelStrip {
  struct Params {
    double trim = .5, eqHi = .5, eqMidHi = .5, eqMidLo = .5, eqLo = .5;
    double filterFreq = .5, filterRes = 0, filterMode = 0, pFreq = -1;
    double crunch = 0, comp = 0, fader = 0, model = 0, eqIso = 0;
    double color = .5, colorType = -1, colorParam = .5, colorOn = 1;
    double beatMs = 500, fCurve = 0, cuePre = 0, drive = 0, lpf = 1, hpf = 0;
    double sculptFreq = .5, sculptGain = .5, ret = 0, lowCut = 0;
    double mfLpf = 1, mfHpf = 0, mfRes = 0, mfOn = 0;
  };
  Params p;
  Biquad eq[2][6];
  SVF svf[2];
  // smoothed (12 ms) values
  double sEqHi = .5, sEqMidHi = .5, sEqMidLo = .5, sEqLo = .5, sFF = .5, sFRes = 0;
  bool smInit = false;
  double pTrim = -1, pFade = 0;
  double compEnv[2] = {0, 0};
  int v10Shape = 0, v10From = 0;
  double v10X = 1;
  double cueX = 0;
  double peak = 0;  // post-filter pre-fader peak of the last block
  void reset() {
    for (int c = 0; c < 2; c++) { for (auto& b : eq[c]) b.reset(); svf[c].reset(); }
    compEnv[0] = compEnv[1] = 0; peak = 0;
  }
  // in/out: stereo double blocks (modified in place); cue: pre-fader tap.
  void processBlock(double* L, double* R, double* cueL, double* cueR, int n, double sr) {
    if (!smInit) {
      sEqHi = p.eqHi; sEqMidHi = p.eqMidHi; sEqMidLo = p.eqMidLo; sEqLo = p.eqLo;
      sFF = p.filterFreq; sFRes = p.filterRes; smInit = true;
    }
    double smA = 1 - std::exp(-n / (.012 * sr));
    auto sm = [&](double cur, double tgt) { double v = cur + (tgt - cur) * smA; return std::fabs(v - tgt) < 1e-4 ? tgt : v; };
    sEqHi = sm(sEqHi, p.eqHi); sEqMidHi = sm(sEqMidHi, p.eqMidHi);
    sEqMidLo = sm(sEqMidLo, p.eqMidLo); sEqLo = sm(sEqLo, p.eqLo);
    sFF = sm(sFF, p.filterFreq); sFRes = sm(sFRes, p.filterRes);
    int model = (int)std::lround(p.model);
    double g = model == 1 ? xoneTrimGain(p.trim) : v10TrimGain(p.trim);
    double mLo = killBandA(sEqLo), mHi = killBandA(sEqHi);
    double midLoDb = djmMidDb(sEqMidLo), midHiDb = djmMidDb(sEqMidHi);
    int M = (int)std::lround(p.filterMode);
    double A = 20 * std::pow(1000.0, sFF);
    double q = .7 + sFRes * 7;
    for (int c = 0; c < 2; c++) {
      eq[c][0].lowShelf1(175 * kKillSplit, std::sqrt(mLo), sr);
      eq[c][1].lowShelf1(175 * kKillSplit, std::sqrt(mLo), sr);
      eq[c][2].peaking(300, .7, midLoDb, sr);
      eq[c][3].peaking(2000, .7, midHiDb, sr);
      eq[c][4].highShelf1(4000 / kKillSplit, std::sqrt(mHi), sr);
      eq[c][5].highShelf1(4000 / kKillSplit, std::sqrt(mHi), sr);
      svf[c].set(A, q, sr);
    }
    if (M != v10Shape) { v10From = v10X >= .5 ? v10Shape : v10From; v10Shape = M; v10X = 0; }
    double Ft = std::min(1.0, std::max(0.0, p.fader));
    double Vt = p.fader <= 0 ? 0 : std::pow(Ft, 1.9 - p.fCurve * 1.45);
    // (M1's piecewise fader law is not ported; model 3 uses the V10 law.)
    if (pTrim < 0) { pTrim = g; pFade = Vt; }
    double qt = pTrim, Tt = (g - qt) / n, vt = pFade, ot = (Vt - vt) / n;
    pTrim = g; pFade = Vt;
    double xt = p.comp;
    double At = 1 - xt * .88, jt = 1 + xt * 4;
    double zt = std::pow(1 / At, 1 - 1 / jt) * (1 - xt * .15) + xt * .15;
    double Ut = 1 - std::exp(-1 / (.003 * sr)), Kt = 1 - std::exp(-1 / (.12 * sr));
    double cueTarget = p.cuePre >= .5 ? 1 : 0;
    double cueStep = 1 / (.005 * sr);
    double v10Step = 1 / (.010 * sr);
    double blockPeak = 0;
    for (int c = 0; c < 2; c++) {
      double* io = c == 0 ? L : R;
      double* cue = c == 0 ? cueL : cueR;
      double Hx = v10X, yt = cueX;
      for (int s = 0; s < n; s++) {
        double u = io[s] * (qt + Tt * (s + 1));
        if (xt > 0) {
          double st = std::fabs(u),& W = compEnv[c];
          W = (st > W ? W + (st - W) * Ut : W + (st - W) * Kt);
          double mt = W, rt = mt > At ? std::pow(mt / At, 1 / jt - 1) : 1;
          if (st > At) { double ft = std::pow(st / At, 1 / jt - 1) * 1.41; if (ft < rt) rt = ft; }
          u *= rt * zt;
        }
        double Wt = u;  // post-comp cue point (cuePre = 1)
        double v = eq[c][1].process(eq[c][0].process(u));
        if (mLo != 1) u = v;
        u = eq[c][2].process(u);
        u = eq[c][3].process(u);
        v = eq[c][5].process(eq[c][4].process(u));
        if (mHi != 1) u = v;
        svf[c].process(u);
        double shaped = v10Shape == 0 ? u : v10Shape == 1 ? svf[c].lo : v10Shape == 2 ? svf[c].hi : svf[c].bp;
        if (Hx >= 1) u = shaped;
        else {
          Hx = std::min(1.0, Hx + v10Step);
          double from = v10From == 0 ? u : v10From == 1 ? svf[c].lo : v10From == 2 ? svf[c].hi : svf[c].bp;
          u = Hx >= 1 ? shaped : from + (shaped - from) * Hx;
        }
        double au = std::fabs(u);
        if (au > blockPeak) blockPeak = au;
        if (yt != cueTarget) yt = cueTarget > yt ? std::min(cueTarget, yt + cueStep) : std::max(cueTarget, yt - cueStep);
        cue[s] = yt == 0 ? u : yt == 1 ? Wt : u + (Wt - u) * yt;
        u *= vt + ot * (s + 1);
        if (model == 1 || model == 3) u = railTanh(u);
        else u = std::min(kDjmRail, std::max(-kDjmRail, u));
        io[s] = u;
      }
      if (c == 0) { v10X = Hx; cueX = yt; }
      if (!(io[n - 1] == io[n - 1])) {  // NaN guard
        std::fill(io, io + n, 0.0); std::fill(cue, cue + n, 0.0);
        for (auto& b : eq[c]) b.reset();
        svf[c].reset(); compEnv[c] = 0;
      }
    }
    peak = blockPeak;
  }
};

// ---- BeatFx (worklet beat-fx) — subset port ----
// Faithful: parameter set, FX_PARAM_RANGE time ranges, beat-grid sync
// (delay time from beats/gridBps scaled by timeMul), 250 Hz / 3.5 kHz
// band split with fLow/fMid/fHi wet-band enables, 5 ms on-smoothing,
// depth as wet level. Deviation: all 17 fx types share one feedback-
// delay core (the worklet has per-type engines: roll/helix/phaser/
// crush etc.); see README.
struct BeatFxUnit {
  struct Params {
    double fx = 1, beats = 1, depth = .5, timeMul = .5, on = 0;
    double fLow = 1, fMid = 1, fHi = 1, desk = 0, pad = .5;
  };
  Params p;
  static constexpr double RANGE[17][2] = {
      {1, 4000}, {1, 4000}, {1, 4000}, {10, 4000}, {10, 4000}, {1, 100},
      {1, 100},  {10, 32000}, {10, 32000}, {10, 32000}, {10, 16000}, {10, 4000},
      {-50, 100}, {10, 16000}, {10, 32000}, {10, 4000}, {10, 32000}};
  std::vector<float> bufL, bufR;
  int bufN = 0, w = 0;
  Biquad splitLo[2], splitMid[2];
  double onSm = 0, dCur = -1;
  double gridBps = 2;  // beats/sec, from the engine grid state
  void ensure(double sr) {
    int n = (int)std::ceil(4 * sr) + 8;
    if (bufN != n) { bufL.assign(n, 0.f); bufR.assign(n, 0.f); bufN = n; w = 0; }
  }
  double rd(const std::vector<float>& t, double h) const {
    double e = std::fmod(std::fmod(w - h, (double)bufN) + bufN, (double)bufN);
    int i = (int)e; double a = e - i; int n = i + 1 >= bufN ? 0 : i + 1;
    return t[i] * (1 - a) + t[n] * a;
  }
  void processBlock(double* L, double* R, int n, double sr) {
    ensure(sr);
    int fx = std::min(16, std::max(0, (int)std::lround(p.fx)));
    double O = std::pow(2.0, (p.timeMul - .5) * 2);
    double bps = gridBps > 0 ? gridBps : 2;
    double wantMs = std::fabs(p.beats) / bps * 1000 * O;
    double lo = std::max(1.0, RANGE[fx][0]), hi = RANGE[fx][1];
    double J = std::min(hi, std::max(lo, wantMs));
    double target = std::min(4.0, J / 1000) * sr;
    if (dCur < 0) dCur = target;
    double x = p.on >= .5 ? 1 : 0;
    double aD = 1 - std::exp(-1 / (.020 * sr));
    double aOn = 1 - std::exp(-1 / (.005 * sr));
    bool vLo = p.fLow >= .5, vMid = p.fMid >= .5, vHi = p.fHi >= .5;
    const double fb = .45;
    for (int c = 0; c < 2; c++) { splitLo[c].lowpass(250, .7071, sr); splitMid[c].lowpass(3500, .7071, sr); }
    for (int s = 0; s < n; s++) {
      onSm += (x - onSm) * aOn;
      dCur += (target - dCur) * aD;
      for (int c = 0; c < 2; c++) {
        double in = c == 0 ? L[s] : R[s];
        double loOut = splitLo[c].process(in);
        double midLp = splitMid[c].process(in);
        double bandIn = (vLo ? loOut : 0) + (vMid ? (midLp - loOut) : 0) + (vHi ? (in - midLp) : 0);
        std::vector<float>& buf = c == 0 ? bufL : bufR;
        double d = rd(buf, dCur);
        buf[w] = (float)(bandIn + d * fb);
        double out = in + d * p.depth * onSm;
        if (c == 0) L[s] = out; else R[s] = out;
      }
      w = w + 1 >= bufN ? 0 : w + 1;
    }
  }
};

// Windowed-sinc interpolator (12 taps, Blackman window) — the deck
// resampler. Replaces linear interpolation: ~-70 dB aliasing vs ~-25 dB.
inline double sampleSinc(const float* buf, int len, double pos) {
  if (len <= 0 || pos < 0) return 0;
  int i = (int)std::floor(pos);
  double frac = pos - i;
  if (frac < 1e-9) return i < len ? buf[i] : 0;
  if (i >= len) return 0;
  double acc = 0;
  for (int k = -5; k <= 6; k++) {
    int idx = i + k;
    if (idx < 0 || idx >= len) continue;
    double d = frac - k;  // in (-6, 6]
    double sinc = std::sin(kPi * d) / (kPi * d);
    double t = (d + 6) / 12;  // window coordinate 0..1
    double win = .42 - .5 * std::cos(2 * kPi * t) + .08 * std::cos(4 * kPi * t);
    acc += buf[idx] * sinc * win;
  }
  return acc;
}
// Linear interpolation (kept for the resampling-quality test baseline).
inline double sampleLinear(const float* buf, int len, double pos) {
  if (len <= 0 || pos < 0) return 0;
  int i = (int)std::floor(pos);
  if (i >= len) return 0;
  double f = pos - i;
  double a = buf[i], b = i + 1 < len ? buf[i + 1] : 0;
  return a + (b - a) * f;
}

}  // namespace dsp
