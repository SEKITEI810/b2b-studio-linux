// Minimal ALSA capture for the engine mic path (spec M9, without AEC).
// Opens the "default" capture PCM (PulseAudio/PipeWire plugin on modern
// desktops) as mono float32. Used regardless of the output backend.
//
// Without the ALSA dev files (HAVE_ALSA unset) a stub is compiled in:
// open() always fails and the engine reports the mic as unavailable.
#pragma once

#ifdef HAVE_ALSA
#include <alsa/asoundlib.h>

#include <cstdint>
#include <string>

class AlsaMic {
 public:
  ~AlsaMic() { close(); }

  // rate is in/out (nearest supported). Returns false on failure.
  bool open(int& rate) {
    const char* devName = "default";
    if (const char* env = std::getenv("B2B_ENGINE_ALSA_CAPTURE"))
      devName = env;
    snd_pcm_t* pcm = nullptr;
    if (snd_pcm_open(&pcm, devName, SND_PCM_STREAM_CAPTURE, 0) < 0)
      return false;
    pcm_ = pcm;
    snd_pcm_hw_params_t* hw = nullptr;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm_, hw);
    snd_pcm_hw_params_set_access(pcm_, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (snd_pcm_hw_params_set_format(pcm_, hw, SND_PCM_FORMAT_FLOAT_LE) < 0) {
      close();
      return false;
    }
    unsigned r = unsigned(rate);
    snd_pcm_hw_params_set_rate_near(pcm_, hw, &r, nullptr);
    unsigned ch = 1;
    if (snd_pcm_hw_params_set_channels_near(pcm_, hw, &ch) < 0 || ch != 1) {
      // Stereo capture with software downmix in read().
      ch = 2;
      snd_pcm_hw_params_set_channels_near(pcm_, hw, &ch);
      if (ch != 2) {
        close();
        return false;
      }
    }
    channels_ = int(ch);
    snd_pcm_uframes_t period = 480;
    snd_pcm_hw_params_set_period_size_near(pcm_, hw, &period, nullptr);
    if (snd_pcm_hw_params(pcm_, hw) < 0) {
      close();
      return false;
    }
    rate = int(r);
    snd_pcm_prepare(pcm_);
    // Non-blocking reads: a suspended/silent source must never wedge
    // the mic thread (and with it, engine shutdown).
    snd_pcm_nonblock(pcm_, 1);
    return true;
  }

  void close() {
    if (pcm_) {
      snd_pcm_close(pcm_);
      pcm_ = nullptr;
    }
  }

  // Single non-blocking read of up to `frames` mono frames (downmixing
  // stereo). Returns frames read (0 when nothing is ready yet), or -1
  // on unrecoverable error.
  int readSome(float* mono, int frames) {
    float buf[480 * 2];
    if (frames > 480) frames = 480;
    snd_pcm_sframes_t n = snd_pcm_readi(pcm_, buf, snd_pcm_uframes_t(frames));
    if (n == -EAGAIN) return 0;
    if (n == -EPIPE) {
      snd_pcm_prepare(pcm_);
      return 0;
    }
    if (n < 0) {
      if (snd_pcm_recover(pcm_, int(n), 1) < 0) return -1;
      return 0;
    }
    for (int i = 0; i < n; ++i)
      mono[i] = channels_ == 2 ? (buf[i * 2] + buf[i * 2 + 1]) * 0.5f
                               : buf[i];
    return int(n);
  }

 private:
  snd_pcm_t* pcm_ = nullptr;
  int channels_ = 1;
};

#else  // !HAVE_ALSA

#include <cstdint>
#include <string>

class AlsaMic {
 public:
  bool open(int&) { return false; }
  void close() {}
  int readSome(float*, int) { return -1; }
};

#endif  // HAVE_ALSA
