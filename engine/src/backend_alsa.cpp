// ALSA backend: opens the "default" PCM (which on PipeWire/PulseAudio
// desktops routes through the ALSA plugin to the session sound server)
// and writes rendered frames from a blocking writer thread.
//
// Device-name semantics (spec 9.4): ALSA PCM names do not correspond
// to the browser's enumerateDevices() labels, so --device cannot be
// matched reliably here; we open the default device and honestly
// report its PCM name in hello.device. The page treats a mismatch as
// "opened the default instead", which is exactly what happened.
//
// Built only when the ALSA dev files are present (HAVE_ALSA, set by the
// Makefile); otherwise the factory below is a stub returning nullptr
// and the backend chain falls back to PipeWire/null.
#ifdef HAVE_ALSA
#include <alsa/asoundlib.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "backend.hpp"

namespace {

class AlsaBackend : public AudioBackend {
 public:
  explicit AlsaBackend(const EngineConfig& cfg) : cfg_(cfg) {}
  ~AlsaBackend() override { stop(); }

  bool open() {
    const char* devName = "default";
    if (const char* env = std::getenv("B2B_ENGINE_ALSA_DEVICE")) devName = env;
    snd_pcm_t* pcm = nullptr;
    int oerr = snd_pcm_open(&pcm, devName, SND_PCM_STREAM_PLAYBACK, 0);
    if (oerr < 0) {
      std::fprintf(stderr, "[b2b-engine] alsa: snd_pcm_open(\"%s\") failed: "
                           "%s\n",
                   devName, snd_strerror(oerr));
      return false;
    }
    pcm_ = pcm;
    name_ = devName;

    unsigned rate = 48000;
    unsigned ch = unsigned(cfg_.channels);
    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm_, hw);
    snd_pcm_hw_params_set_access(pcm_, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (snd_pcm_hw_params_set_format(pcm_, hw, SND_PCM_FORMAT_FLOAT_LE) < 0) {
      std::fprintf(stderr,
                   "[b2b-engine] alsa: FLOAT_LE format not accepted by "
                   "\"%s\"\n",
                   devName);
      snd_pcm_close(pcm_);
      pcm_ = nullptr;
      return false;
    }
    snd_pcm_hw_params_set_rate_near(pcm_, hw, &rate, nullptr);
    snd_pcm_hw_params_set_channels_near(pcm_, hw, &ch);
    snd_pcm_uframes_t period = 480;
    snd_pcm_hw_params_set_period_size_near(pcm_, hw, &period, nullptr);
    snd_pcm_uframes_t buffer = period * 8;
    snd_pcm_hw_params_set_buffer_size_near(pcm_, hw, &buffer);
    int herr = snd_pcm_hw_params(pcm_, hw);
    if (herr < 0) {
      std::fprintf(stderr, "[b2b-engine] alsa: hw_params failed: %s\n",
                   snd_strerror(herr));
      snd_pcm_close(pcm_);
      pcm_ = nullptr;
      return false;
    }
    rate_ = int(rate);
    ch_ = int(ch);
    period_ = int(period);
    snd_pcm_sw_params_t* sw = nullptr;
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_sw_params_current(pcm_, sw);
    snd_pcm_sw_params_set_start_threshold(pcm_, sw, period);
    snd_pcm_sw_params(pcm_, sw);
    snd_pcm_prepare(pcm_);
    std::fprintf(stderr,
                 "[b2b-engine] alsa: opened \"%s\" rate=%d ch=%d period=%d\n",
                 name_.c_str(), rate_, ch_, period_);
    return true;
  }

  bool start(FrameRing* ring) override {
    ring_ = ring;
    running_.store(true);
    thread_ = std::thread([this] { writerLoop(); });
    return true;
  }

  void stop() override {
    if (!running_.exchange(false)) {
      if (pcm_) {
        snd_pcm_close(pcm_);
        pcm_ = nullptr;
      }
      return;
    }
    if (thread_.joinable()) thread_.join();
    if (pcm_) {
      snd_pcm_close(pcm_);
      pcm_ = nullptr;
    }
  }

  const char* kind() const override { return "alsa"; }
  int rate() const override { return rate_; }
  int outChannels() const override { return ch_; }
  int blockFrames() const override { return 480; }
  std::string openedDeviceName() const override {
    return name_ == "default" ? std::string("ALSA default") : name_;
  }
  std::string mode() const override {
    if (cfg_.exclusive) return "exclusive";
    if (cfg_.lowlat) return "lowlat";
    return "shared";
  }
  int64_t currentFrame() const override {
    return frame_.load(std::memory_order_relaxed);
  }
  int64_t overs() const override { return overs_.load(); }
  double latencyMs() const override {
    return period_ * 1000.0 / (rate_ ? rate_ : 48000);
  }

 private:
  // Write one period from the ring. Returns true if any frames were
  // accepted. Every error path sleeps and gives up on this period:
  // looping on a recurring error (e.g. -ESTRPIPE from a suspended
  // stream, where snd_pcm_recover reports success but writei keeps
  // failing) burned a full core and froze the frame clock in the
  // real shell.
  bool writePeriod(float* buf) {
    ring_->read(buf, period_);
    snd_pcm_sframes_t done = 0;
    bool progressed = false;
    while (done < period_ && running_.load(std::memory_order_relaxed)) {
      snd_pcm_sframes_t n =
          snd_pcm_writei(pcm_, buf + size_t(done) * size_t(ch_),
                         snd_pcm_uframes_t(period_ - done));
      if (n == -EPIPE) {
        overs_.fetch_add(1);
        snd_pcm_prepare(pcm_);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        break;
      }
      if (n == -EAGAIN) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      if (n <= 0) {
        if (n < 0) snd_pcm_recover(pcm_, int(n), 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        break;
      }
      done += n;
      frame_.fetch_add(n, std::memory_order_relaxed);
      progressed = true;
    }
    return progressed;
  }

  void writerLoop() {
    std::vector<float> buf(size_t(period_) * size_t(ch_));
    // No-progress backoff: a wedged stream (e.g. the PulseAudio plugin
    // losing its stream when the sink suspends during session setup)
    // must never spin: back off, and after ~2 s of no progress close
    // and reopen the PCM from scratch.
    int backoffMs = 1;
    auto lastProgress = std::chrono::steady_clock::now();
    bool reopened = false;
    while (running_.load(std::memory_order_relaxed)) {
      // Wait until at least one period is rendered (or a short timeout,
      // after which we feed silence so the clock keeps moving).
      int guard = 0;
      while (ring_->written() - ring_->readPos() < period_ &&
             guard++ < 10 && running_.load(std::memory_order_relaxed))
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      if (!pcm_) {  // a reopen attempt failed; keep retrying slowly
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        open();
        continue;
      }
      // Burst up to 4 periods: after an xrun the device buffer is
      // empty and refilling one period per pass (with the ring-wait
      // above in between) underruns again before the stream stabilises.
      bool progressed = false;
      for (int burst = 0; burst < 4; ++burst) {
        if (burst > 0 && ring_->written() - ring_->readPos() < period_)
          break;
        if (writePeriod(buf.data())) progressed = true;
      }
      if (progressed) {
        backoffMs = 1;
        reopened = false;
        lastProgress = std::chrono::steady_clock::now();
      } else if (running_.load(std::memory_order_relaxed)) {
        auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - lastProgress)
                        .count();
        if (idle > 2000 && !reopened) {
          std::fprintf(stderr,
                       "[b2b-engine] alsa: no progress for %lld ms, "
                       "reopening device\n",
                       (long long)idle);
          snd_pcm_close(pcm_);
          pcm_ = nullptr;
          if (open()) {
            reopened = true;
            lastProgress = std::chrono::steady_clock::now();
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
        if (backoffMs < 20) backoffMs *= 2;
      }
    }
    if (pcm_) snd_pcm_drain(pcm_);
  }

  EngineConfig cfg_;
  snd_pcm_t* pcm_ = nullptr;
  std::string name_;
  int rate_ = 48000;
  int ch_ = 2;
  int period_ = 480;
  FrameRing* ring_ = nullptr;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<int64_t> frame_{0};
  std::atomic<int64_t> overs_{0};
};

}  // namespace

AudioBackend* makeAlsaBackend(const EngineConfig& cfg) {
  auto* b = new AlsaBackend(cfg);
  if (!b->open()) {
    delete b;
    return nullptr;
  }
  return b;
}

#else  // !HAVE_ALSA

#include <cstdio>

#include "backend.hpp"

AudioBackend* makeAlsaBackend(const EngineConfig&) {
  std::fprintf(stderr,
               "[b2b-engine] alsa: not compiled in (build with "
               "libasound2-dev installed to enable it)\n");
  return nullptr;
}

#endif  // HAVE_ALSA
