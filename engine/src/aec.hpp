// aec.hpp — mic echo cancellation for the engine's mic path.
//
// Primary: WebRTC AudioProcessing (libwebrtc-audio-processing, the
// AEC/NS the spec points at — 0.3.x in Debian/Ubuntu, i.e. the AEC3-
// predecessor "AEC + NLP" generation; the official engine's AEC3 is a
// generation ahead — see README). Enabled at build time when
// pkg-config finds webrtc-audio-processing (HAVE_WEBRTC_APM).
//
// Fallback: a full-band NLMS adaptive filter (4096 taps @ 48 kHz,
// ~85 ms echo tail) with a simple double-talk freeze and a soft
// residual gate, plus honestly-computed ERL/ERLE statistics. It is
// respectable for desktop-speaker echo at short range; it is NOT
// AEC3-class on long/variable paths.
//
// Interface: 10 ms frames (480 samples) of 48 kHz mono float. The
// reference is the programme bus (what the device is playing), taken
// ~30 ms behind the playhead by the caller; both implementations
// absorb the remaining alignment error internally.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

struct AecStats {
  double erl = 0;       // echo return loss [dB]
  double erle = 0;      // echo return loss enhancement [dB]
  double delayMs = 0;   // estimated echo path delay [ms]
  double residual = 0;  // residual echo level indicator [dB]
  bool apm = false;     // true when the WebRTC APM is doing the work
};

#ifdef HAVE_WEBRTC_APM
#include <webrtc_audio_processing/webrtc/modules/audio_processing/include/audio_processing.h>

class Aec {
 public:
  Aec() {
    apm_ = webrtc::AudioProcessing::Create();
    if (!apm_) return;
    apm_->echo_cancellation()->Enable(true);
    apm_->echo_cancellation()->enable_metrics(true);
    apm_->echo_cancellation()->enable_delay_logging(true);
    apm_->noise_suppression()->Enable(true);
    apm_->noise_suppression()->set_level(webrtc::NoiseSuppression::kHigh);
    apm_->high_pass_filter()->Enable(true);
    // The page's own native-path mic delay compensation constant.
    apm_->set_stream_delay_ms(40);
    cfgIn_ = webrtc::StreamConfig(48000, 1, 48000);
    cfgOut_ = webrtc::StreamConfig(48000, 1, 48000);
  }
  ~Aec() { delete apm_; }
  bool ok() const { return apm_ != nullptr; }
  void processFrame(const float* mic, const float* ref, float* out) {
    if (!apm_) { std::memcpy(out, mic, 480 * sizeof(float)); return; }
    const float* refCh[1] = {ref};
    float* sinkCh[1] = {scratch_};
    apm_->ProcessReverseStream(refCh, cfgIn_, cfgOut_, sinkCh);
    const float* micCh[1] = {mic};
    float* outCh[1] = {out};
    apm_->ProcessStream(micCh, cfgIn_, cfgOut_, outCh);
  }
  AecStats stats() {
    AecStats st;
    st.apm = true;
    if (!apm_) return st;
    webrtc::EchoCancellation::Metrics m;
    if (apm_->echo_cancellation()->GetMetrics(&m) ==
        webrtc::AudioProcessing::kNoError) {
      if (m.echo_return_loss.instant > -100)
        st.erl = m.echo_return_loss.instant;
      if (m.echo_return_loss_enhancement.instant > -100)
        st.erle = m.echo_return_loss_enhancement.instant;
      if (m.a_nlp.instant > -100) st.residual = m.a_nlp.instant;
    }
    int median = -1, stddev = -1;
    if (apm_->echo_cancellation()->GetDelayMetrics(&median, &stddev) ==
            webrtc::AudioProcessing::kNoError &&
        median >= 0)
      st.delayMs = median;
    return st;
  }

 private:
  webrtc::AudioProcessing* apm_ = nullptr;
  webrtc::StreamConfig cfgIn_{48000, 1}, cfgOut_{48000, 1};
  float scratch_[480] = {0};
};

#else  // NLMS fallback

class Aec {
 public:
  static constexpr int kTaps = 4096;   // ~85 ms at 48 kHz
  static constexpr int kFrame = 480;   // 10 ms
  Aec() : w_(kTaps, 0.0), xhist_(kTaps + kFrame, 0.0) {}
  bool ok() const { return true; }
  void processFrame(const float* mic, const float* ref, float* out) {
    // Shift the reference history and append the new frame.
    std::memmove(&xhist_[0], &xhist_[kFrame],
                 kTaps * sizeof(double));
    for (int i = 0; i < kFrame; ++i) xhist_[kTaps + i] = ref[i];
    double pRef = 0, pMic = 0, pOut = 0;
    for (int i = 0; i < kFrame; ++i) { pRef += double(ref[i]) * ref[i]; pMic += double(mic[i]) * mic[i]; }
    // Frame-level normalisation: energy of the tap window (the span
    // holds kTaps + kFrame samples; scale to the window length).
    double spanE = 0;
    for (double v : xhist_) spanE += v * v;
    double norm = spanE * (double(kTaps) / (kTaps + kFrame)) + 1e-6;
    // Prediction pass with the current filter: the errors drive the
    // double-talk decision; the adaptive pass below recomputes them.
    double err[kFrame];
    double pEcho = 0;
    for (int n = 0; n < kFrame; ++n) {
      // xhist_[kTaps + n] is the reference sample aligned with mic[n];
      // the filter walks backwards from it.
      const double* x = &xhist_[kTaps + n];
      double y = 0;
      for (int t = 0; t < kTaps; ++t) y += w_[t] * x[-t];
      err[n] = mic[n] - y;
      pEcho += y * y;
    }
    // Double-talk heuristic: near-end much louder than the predicted
    // echo → adapt only slowly.
    double mu = (pMic > 4 * pEcho + 1e-9) ? 0.05 : 0.5;
    // Per-sample NLMS (a block update would multiply the effective
    // step by the frame length and diverge).
    for (int n = 0; n < kFrame; ++n) {
      const double* x = &xhist_[kTaps + n];
      double y = 0;
      for (int t = 0; t < kTaps; ++t) y += w_[t] * x[-t];
      double e = mic[n] - y;
      double g = mu * e / norm;
      for (int t = 0; t < kTaps; ++t) w_[t] += g * x[-t];
      err[n] = e;
    }
    // Soft residual gate: when the reference is loud and the output
    // is just residual mush well below it, pull it down a little.
    for (int n = 0; n < kFrame; ++n) pOut += err[n] * err[n];
    double gate = 1.0;
    if (pRef > 1e-4 && pOut > 0 && pOut < pRef * 0.001) gate = 0.5;
    for (int n = 0; n < kFrame; ++n) out[n] = float(err[n] * gate);
    // Running statistics (only meaningful while the far end talks).
    if (pRef > 1e-6) {
      double erl = 10 * std::log10((pRef + 1e-12) / (pMic + 1e-12));
      double erle = 10 * std::log10((pMic + 1e-12) / (pOut + 1e-12));
      erl_ = erl_ * .9 + erl * .1;
      erle_ = erle_ * .9 + erle * .1;
    }
  }
  AecStats stats() {
    AecStats st;
    st.apm = false;
    st.erl = erl_;
    st.erle = erle_;
    // Delay estimate: the tap with the most energy.
    int best = 0;
    double be = -1;
    for (int t = 0; t < kTaps; ++t) {
      double e = w_[t] * w_[t];
      if (e > be) { be = e; best = t; }
    }
    st.delayMs = best * 1000.0 / 48000.0;
    st.residual = -erle_;
    return st;
  }

 private:
  std::vector<double> w_;
  std::vector<double> xhist_;
  double erl_ = 0, erle_ = 0;
};
#endif
