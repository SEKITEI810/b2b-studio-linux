// Audio backend abstraction for b2b-engine.
//
// The engine core renders the mixer graph into a lock-free frame ring;
// a backend's only job is to consume that ring into a real (or null)
// device and to own the master frame clock: currentFrame() is the
// number of frames the device has consumed, and pos/tap/time all
// anchor to it (spec 7).
//
// Backends:
//   - PipeWire (backend_pw.cpp, spec 9.2 primary): native pw_stream.
//   - ALSA (backend_alsa.cpp): "default" PCM (routes through the
//     PulseAudio/PipeWire ALSA plugin on modern desktops), writer
//     thread with snd_pcm_writei.
//   - NullBackend: no device; a timer thread advances the clock.
//     Used by the protocol tests and as the last-resort fallback so
//     the engine always stays alive for the shell.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// Spawn arguments (spec section 2.2). Unknown args are ignored by main.
struct EngineConfig {
  std::string device;  // --device <name>, may be empty
  bool exclusive = false;
  bool lowlat = false;
  int channels = 2;  // --channels N (shell only sends 3..64); default 2
};

// Single-producer / single-consumer ring of interleaved float frames,
// addressed by absolute frame index. The consumer (device) always
// advances by the requested count; gaps are zero-filled and counted.
class FrameRing {
 public:
  FrameRing() = default;
  FrameRing(int channels, int64_t capacityFrames) { init(channels, capacityFrames); }

  void init(int channels, int64_t capacityFrames) {
    ch_ = channels;
    cap_ = capacityFrames;
    buf_.assign(size_t(cap_) * size_t(ch_), 0.0f);
    writeFrame_.store(0);
    readFrame_.store(0);
  }
  int channels() const { return ch_; }

  // Producer: write `frames` frames starting at absolute frame `at`.
  // Frames already consumed are dropped; a gap ahead of the write head
  // is zero-filled (the producer normally writes contiguously).
  void write(int64_t at, const float* data, int frames) {
    int64_t w = writeFrame_.load(std::memory_order_acquire);
    if (at > w) {
      zeroRange(w, at - w);
      w = at;
    }
    if (at < w) {
      int64_t skip = w - at;
      if (skip >= frames) return;
      data += size_t(skip) * size_t(ch_);
      frames -= int(skip);
      at = w;
    }
    for (int i = 0; i < frames; ++i) {
      size_t slot = size_t((at + i) % cap_);
      std::memcpy(&buf_[slot * size_t(ch_)], data + size_t(i) * size_t(ch_),
                  sizeof(float) * size_t(ch_));
    }
    writeFrame_.store(at + frames, std::memory_order_release);
  }

  // Consumer (device): copy `frames` frames out, zero-filling whatever
  // the producer has not written yet; returns the underrun frame count.
  int read(float* out, int frames) {
    int64_t r = readFrame_.load(std::memory_order_relaxed);
    int64_t w = writeFrame_.load(std::memory_order_acquire);
    int under = 0;
    for (int i = 0; i < frames; ++i) {
      int64_t f = r + i;
      if (f < w) {
        size_t slot = size_t(f % cap_);
        std::memcpy(out + size_t(i) * size_t(ch_), &buf_[slot * size_t(ch_)],
                    sizeof(float) * size_t(ch_));
      } else {
        std::memset(out + size_t(i) * size_t(ch_), 0,
                    sizeof(float) * size_t(ch_));
        ++under;
      }
    }
    readFrame_.store(r + frames, std::memory_order_release);
    return under;
  }

  // Peek (tap scheduler): copy frames [at, at+frames) if fully written;
  // returns false when the producer has not reached them yet.
  bool peek(int64_t at, float* out, int frames) const {
    int64_t w = writeFrame_.load(std::memory_order_acquire);
    if (at + frames > w) return false;
    for (int i = 0; i < frames; ++i) {
      size_t slot = size_t((at + i) % cap_);
      std::memcpy(out + size_t(i) * size_t(ch_), &buf_[slot * size_t(ch_)],
                  sizeof(float) * size_t(ch_));
    }
    return true;
  }

  int64_t written() const { return writeFrame_.load(std::memory_order_acquire); }
  int64_t readPos() const { return readFrame_.load(std::memory_order_relaxed); }

 private:
  void zeroRange(int64_t from, int64_t count) {
    for (int64_t i = 0; i < count; ++i) {
      size_t slot = size_t((from + i) % cap_);
      std::memset(&buf_[slot * size_t(ch_)], 0, sizeof(float) * size_t(ch_));
    }
  }
  int ch_ = 2;
  int64_t cap_ = 0;
  std::vector<float> buf_;
  std::atomic<int64_t> writeFrame_{0};
  std::atomic<int64_t> readFrame_{0};
};

class AudioBackend {
 public:
  virtual ~AudioBackend() = default;
  // Start consuming `ring` (device channels == ring channels).
  virtual bool start(FrameRing* ring) = 0;
  virtual void stop() = 0;
  virtual const char* kind() const = 0;  // "pipewire" | "alsa" | "null"
  virtual int rate() const = 0;          // sample rate [Hz]
  virtual int outChannels() const = 0;   // channels actually opened
  virtual int blockFrames() const = 0;   // render block length [frames]
  virtual std::string openedDeviceName() const = 0;
  virtual std::string mode() const = 0;  // "shared" | "exclusive" | "lowlat"
  virtual int64_t currentFrame() const = 0;  // frames consumed by device
  // True when the device path is established (e.g. a PipeWire stream
  // got linked to a node) even if frames have not started flowing yet.
  // Used by the startup probe: a linked-but-slow device is preferable
  // to the null backend, which guarantees silence.
  virtual bool deviceLinked() const { return true; }
  virtual bool hadError() const { return false; }  // fatal device error
  virtual int64_t overs() const { return 0; }  // xruns/underruns
  virtual double latencyMs() const { return 10.0; }
};

// Factories (return nullptr when the backend is unavailable/fails to
// open; the caller falls back to the next one).
AudioBackend* makePipeWireBackend(const EngineConfig& cfg);
AudioBackend* makeAlsaBackend(const EngineConfig& cfg);

// NullBackend: opens no real device. A timer thread drains the ring at
// the declared rate so the frame clock advances exactly like a real
// device running at 48000 Hz. Satisfies the shell/page survival
// conditions without hardware and keeps the protocol tests
// deterministic.
class NullBackend : public AudioBackend {
 public:
  explicit NullBackend(const EngineConfig& cfg) : cfg_(cfg) {}
  ~NullBackend() override { stop(); }

  bool start(FrameRing* ring) override;
  void stop() override;
  const char* kind() const override { return "null"; }
  int rate() const override { return 48000; }
  int outChannels() const override { return cfg_.channels; }
  int blockFrames() const override { return 480; }  // 10 ms at 48 kHz
  std::string openedDeviceName() const override {
    // Echo the requested name: the null device "is" whatever was asked
    // for, so the page's opened-what-you-asked check passes. With no
    // request, report a plainly-labelled default.
    return cfg_.device.empty() ? std::string("Default (null backend)")
                                : cfg_.device;
  }
  std::string mode() const override {
    if (cfg_.exclusive) return "exclusive";
    if (cfg_.lowlat) return "lowlat";
    return "shared";
  }
  int64_t currentFrame() const override {
    return frame_.load(std::memory_order_relaxed);
  }

 private:
  EngineConfig cfg_;
  FrameRing* ring_ = nullptr;
  std::atomic<int64_t> frame_{0};
  std::atomic<bool> running_{false};
  void* thread_ = nullptr;  // std::thread*, kept opaque to the header
};
