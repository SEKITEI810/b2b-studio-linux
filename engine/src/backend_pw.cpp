// PipeWire backend (spec 9.2 primary): a native pw_stream in playback
// mode, driven by a pw_thread_loop. The RT process callback only copies
// frames out of the lock-free ring — no allocation, no locking, no JSON
// (spec 9.5).
//
// Device matching (spec 9.4): Audio/Sink nodes are enumerated from the
// registry; --device is matched against node.description (exact, then
// substring) and node.name; the stream targets the match via
// PW_KEY_TARGET_OBJECT (object serial). hello.device reports the
// description of the sink actually used (matched or default).
//
// If no session manager links the stream, the process callback never
// fires and currentFrame() stays 0; main() probes for frame advance
// and falls back to ALSA/null in that case.
#ifdef HAVE_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/param.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "backend.hpp"

namespace {

struct SinkInfo {
  uint32_t id = 0;
  std::string serial;
  std::string name;
  std::string description;
};

struct PwData {
  pw_thread_loop* loop = nullptr;
  pw_context* context = nullptr;
  pw_core* core = nullptr;
  pw_registry* registry = nullptr;
  spa_hook registryListener{};
  spa_hook coreListener{};
  pw_stream* stream = nullptr;
  spa_hook streamListener{};
  std::vector<SinkInfo> sinks;
  bool synced = false;
  bool streamError = false;
  FrameRing* ring = nullptr;
  std::atomic<int64_t>* frameCounter = nullptr;
  int channels = 2;
};

void registryGlobal(void* data, uint32_t id, uint32_t /*permissions*/,
                    const char* type, uint32_t /*version*/,
                    const spa_dict* props) {
  auto* d = static_cast<PwData*>(data);
  if (std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0) return;
  const char* cls = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
  if (!cls || std::strcmp(cls, "Audio/Sink") != 0) return;
  SinkInfo s;
  s.id = id;
  if (const char* v = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL)) s.serial = v;
  if (const char* v = spa_dict_lookup(props, PW_KEY_NODE_NAME)) s.name = v;
  if (const char* v = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION))
    s.description = v;
  if (s.description.empty()) s.description = s.name;
  d->sinks.push_back(std::move(s));
}

void coreDone(void* data, uint32_t /*id*/, int /*seq*/) {
  auto* d = static_cast<PwData*>(data);
  d->synced = true;
  pw_thread_loop_signal(d->loop, false);
}

void streamProcess(void* data) {
  auto* d = static_cast<PwData*>(data);
  pw_buffer* buf = pw_stream_dequeue_buffer(d->stream);
  if (!buf) return;
  spa_buffer* sb = buf->buffer;
  spa_data* sd = &sb->datas[0];
  if (!sd->data) {
    pw_stream_queue_buffer(d->stream, buf);
    return;
  }
  const int stride = d->channels * int(sizeof(float));
  uint32_t n = sd->maxsize / uint32_t(stride);
  if (buf->requested > 0 && buf->requested < n) n = uint32_t(buf->requested);
  d->ring->read(static_cast<float*>(sd->data), int(n));
  sd->chunk->offset = 0;
  sd->chunk->stride = stride;
  sd->chunk->size = n * uint32_t(stride);
  pw_stream_queue_buffer(d->stream, buf);
  d->frameCounter->fetch_add(n, std::memory_order_relaxed);
}

void streamStateChanged(void* data, pw_stream_state /*old*/,
                        pw_stream_state state, const char* error) {
  auto* d = static_cast<PwData*>(data);
  if (state == PW_STREAM_STATE_ERROR) {
    d->streamError = true;
    std::fprintf(stderr, "[b2b-engine] pipewire: stream error: %s\n",
                 error ? error : "?");
  }
}

void streamParamChanged(void* data, uint32_t id, const spa_pod* param) {
  auto* d = static_cast<PwData*>(data);
  if (!param || id != SPA_PARAM_Format) return;
  uint8_t buffer[1024];
  spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
  const int stride = d->channels * int(sizeof(float));
  const spa_pod* params[1];
  params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
      SPA_PARAM_BUFFERS_buffers, SPA_POD_Int(1), SPA_PARAM_BUFFERS_blocks,
      SPA_POD_Int(1), SPA_PARAM_BUFFERS_size, SPA_POD_Int(stride * 8192),
      SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
      SPA_PARAM_BUFFERS_dataType,
      SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemPtr)));
  pw_stream_update_params(d->stream, params, 1);
}

const pw_registry_events kRegistryEvents = [] {
  pw_registry_events e{};
  e.version = PW_VERSION_REGISTRY_EVENTS;
  e.global = registryGlobal;
  return e;
}();
const pw_core_events kCoreEvents = [] {
  pw_core_events e{};
  e.version = PW_VERSION_CORE_EVENTS;
  e.done = coreDone;
  return e;
}();
class PipeWireBackend : public AudioBackend {
 public:
  explicit PipeWireBackend(const EngineConfig& cfg) : cfg_(cfg) {}
  ~PipeWireBackend() override { stop(); }

  bool init() {
    static std::atomic<bool> pwInited{false};
    if (!pwInited.exchange(true)) pw_init(nullptr, nullptr);

    d_.frameCounter = &frame_;
    d_.channels = cfg_.channels;
    d_.loop = pw_thread_loop_new("b2b-engine", nullptr);
    if (!d_.loop) return false;
    d_.context = pw_context_new(pw_thread_loop_get_loop(d_.loop), nullptr, 0);
    if (!d_.context) return fail();
    if (pw_thread_loop_start(d_.loop) != 0) return fail();
    pw_thread_loop_lock(d_.loop);
    d_.core = pw_context_connect(d_.context, nullptr, 0);
    if (!d_.core) {
      pw_thread_loop_unlock(d_.loop);
      return fail();
    }
    pw_core_add_listener(d_.core, &d_.coreListener, &kCoreEvents, &d_);
    d_.registry = pw_core_get_registry(d_.core, PW_VERSION_REGISTRY, 0);
    pw_registry_add_listener(d_.registry, &d_.registryListener,
                             &kRegistryEvents, &d_);
    pw_core_sync(d_.core, PW_ID_CORE, 0);
    // Wait (bounded) for the initial global scan.
    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
    while (!d_.synced && std::chrono::steady_clock::now() < deadline)
      pw_thread_loop_timed_wait(d_.loop, 1);
    pw_thread_loop_unlock(d_.loop);

    // Pick the target sink.
    const SinkInfo* match = nullptr;
    const SinkInfo* fallback = d_.sinks.empty() ? nullptr : &d_.sinks[0];
    if (!cfg_.device.empty()) {
      for (const auto& s : d_.sinks)
        if (s.description == cfg_.device) { match = &s; break; }
      if (!match)
        for (const auto& s : d_.sinks)
          if (s.description.find(cfg_.device) != std::string::npos ||
              s.name.find(cfg_.device) != std::string::npos) {
            match = &s;
            break;
          }
    }
    const SinkInfo* used = match ? match : fallback;
    openedName_ = used ? used->description : std::string("PipeWire default");
    targetSerial_ = match ? match->serial : "";
    std::fprintf(stderr,
                 "[b2b-engine] pipewire: %zu sink(s), target=\"%s\" "
                 "requested=\"%s\"\n",
                 d_.sinks.size(), openedName_.c_str(), cfg_.device.c_str());
    return true;
  }

  bool start(FrameRing* ring) override {
    d_.ring = ring;
    d_.channels = ring->channels();
    pw_thread_loop_lock(d_.loop);
    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Music", PW_KEY_APP_NAME, "b2b-engine",
        PW_KEY_NODE_NAME, "b2b-engine", PW_KEY_NODE_DESCRIPTION,
        "B2B Studio engine", nullptr);
    if (!targetSerial_.empty())
      pw_properties_set(props, PW_KEY_TARGET_OBJECT, targetSerial_.c_str());
    d_.stream = pw_stream_new_simple(pw_thread_loop_get_loop(d_.loop),
                                     "b2b-engine", props, &streamEvents_, &d_);
    if (!d_.stream) {
      pw_thread_loop_unlock(d_.loop);
      return false;
    }
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32_LE;
    info.rate = 48000;
    info.channels = uint32_t(d_.channels);
    static const uint32_t kPos[8] = {
        SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR, SPA_AUDIO_CHANNEL_FC,
        SPA_AUDIO_CHANNEL_LFE, SPA_AUDIO_CHANNEL_RL, SPA_AUDIO_CHANNEL_RR,
        SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR};
    for (int i = 0; i < d_.channels && i < 8; ++i)
      info.position[i] = kPos[i];
    uint8_t buffer[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const spa_pod* params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);
    int rc = pw_stream_connect(
        d_.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
        pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                        PW_STREAM_FLAG_RT_PROCESS),
        params, 1);
    pw_thread_loop_unlock(d_.loop);
    if (rc < 0) {
      std::fprintf(stderr, "[b2b-engine] pipewire: connect failed %d\n", rc);
      return false;
    }
    return true;
  }

  void stop() override {
    if (!d_.loop) return;
    pw_thread_loop_lock(d_.loop);
    if (d_.stream) {
      pw_stream_destroy(d_.stream);
      d_.stream = nullptr;
    }
    if (d_.registry) {
      spa_hook_remove(&d_.registryListener);
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(d_.registry));
      d_.registry = nullptr;
    }
    if (d_.core) {
      spa_hook_remove(&d_.coreListener);
      pw_core_disconnect(d_.core);
      d_.core = nullptr;
    }
    pw_thread_loop_unlock(d_.loop);
    pw_thread_loop_stop(d_.loop);
    if (d_.context) pw_context_destroy(d_.context);
    pw_thread_loop_destroy(d_.loop);
    d_.context = nullptr;
    d_.loop = nullptr;
  }

  const char* kind() const override { return "pipewire"; }
  int rate() const override { return 48000; }
  int outChannels() const override { return cfg_.channels; }
  int blockFrames() const override { return 480; }
  std::string openedDeviceName() const override { return openedName_; }
  std::string mode() const override {
    if (cfg_.exclusive) return "exclusive";
    if (cfg_.lowlat) return "lowlat";
    return "shared";
  }
  int64_t currentFrame() const override {
    return frame_.load(std::memory_order_relaxed);
  }
  double latencyMs() const override { return 10.0; }
  bool streamError() const { return d_.streamError; }

 private:
  bool fail() {
    stop();
    return false;
  }

  EngineConfig cfg_;
  PwData d_;
  std::string openedName_ = "PipeWire default";
  std::string targetSerial_;
  std::atomic<int64_t> frame_{0};
  pw_stream_events streamEvents_ = [] {
    pw_stream_events e{};
    e.version = PW_VERSION_STREAM_EVENTS;
    e.state_changed = streamStateChanged;
    e.param_changed = streamParamChanged;
    e.process = streamProcess;
    return e;
  }();
};

}  // namespace

AudioBackend* makePipeWireBackend(const EngineConfig& cfg) {
  auto* b = new PipeWireBackend(cfg);
  if (!b->init()) {
    delete b;
    return nullptr;
  }
  return b;
}

#else  // !HAVE_PIPEWIRE

#include "backend.hpp"

AudioBackend* makePipeWireBackend(const EngineConfig&) { return nullptr; }

#endif  // HAVE_PIPEWIRE
