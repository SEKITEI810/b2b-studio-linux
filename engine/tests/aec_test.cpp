// AEC convergence test: synthetic echo path (25 ms delay, gain 0.4,
// one-pole lowpass colouration). Pure far-end signal: after
// convergence the residual must be far below the mic input (ERLE).
// Built twice by test_aec.py: NLMS fallback and WebRTC APM.
#include "../src/aec.hpp"

#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

int main() {
  Aec aec;
  std::mt19937 rng(42);
  std::normal_distribution<float> noise(0.0f, 0.25f);
  const int delay = 1200;  // 25 ms at 48 kHz
  std::vector<float> refHist(480 * 400 + delay, 0.0f);
  double lp = 0;
  double pMic = 0, pOut = 0;
  int64_t idx = 0;
  for (int blk = 0; blk < 400; ++blk) {  // 4 s
    float ref[480], mic[480], out[480];
    for (int i = 0; i < 480; ++i) {
      float r = noise(rng) + 0.3f * std::sin(2 * M_PI * 300 * idx / 48000.0);
      ref[i] = r;
      refHist[size_t(idx)] = r;
      float delayed = refHist[size_t(idx - delay < 0 ? 0 : idx - delay)];
      lp += (delayed - lp) * 0.5;
      mic[i] = float(0.4 * lp);
      ++idx;
    }
    aec.processFrame(mic, ref, out);
    if (blk >= 300) {  // last second: steady state
      for (int i = 0; i < 480; ++i) {
        pMic += double(mic[i]) * mic[i];
        pOut += double(out[i]) * out[i];
      }
    }
  }
  double erle = 10 * std::log10((pMic + 1e-12) / (pOut + 1e-12));
  AecStats st = aec.stats();
  std::printf("aec=%s erle=%.1f dB stats: erl=%.1f erle=%.1f delay=%.1f ms\n",
              st.apm ? "webrtc-apm" : "nlms", erle, st.erl, st.erle,
              st.delayMs);
  double want = st.apm ? 15.0 : 8.0;
  if (erle < want) {
    std::printf("FAIL erle %.1f < %.1f\n", erle, want);
    return 1;
  }
  std::printf("PASS\n");
  return 0;
}
