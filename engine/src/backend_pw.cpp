// PipeWire backend (spec 9.2 primary): a native pw_stream in playback
// mode, driven by a pw_thread_loop. The RT process callback only copies
// frames out of the lock-free ring — no allocation, no locking, no JSON
// (spec 9.5).
//
// Device matching (spec 9.4): Audio/Sink nodes are enumerated from the
// registry; --device is matched against node.description (exact, then
// substring) and node.name; the stream targets the match via
// PW_KEY_TARGET_OBJECT (object serial). With no --device, the default
// sink is resolved from the "default" metadata (default.audio.sink)
// and pinned the same way, so routing is deterministic and
// hello.device truthfully reports the sink actually used. Only when
// neither a match nor a default can be resolved is the stream left
// unpinned (session-manager default routing) and reported as such.
//
// Every failure point logs its reason to stderr: a bare "unavailable"
// from the factory gave no clue when a user's machine fell back to the
// null backend (2026-11-29 field report).
#ifdef HAVE_PIPEWIRE
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/param/param.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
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
  pw_metadata* metadata = nullptr;
  spa_hook metadataListener{};
  bool metadataBound = false;
  std::string defaultSinkName;  // node.name of the default audio sink
  pw_stream* stream = nullptr;
  spa_hook streamListener{};
  std::vector<SinkInfo> sinks;
  bool synced = false;
  bool streamError = false;
  std::atomic<bool> wantReconnect{false};
  std::atomic<bool> stopping{false};
  std::atomic<bool> recovering{false};
  std::atomic<int> cycleFrames{0};  // frames per process cycle (quantum)
  std::atomic<int> streamState{PW_STREAM_STATE_UNCONNECTED};
  FrameRing* ring = nullptr;
  std::atomic<int64_t>* frameCounter = nullptr;
  int channels = 2;
};

void registryGlobal(void* data, uint32_t id, uint32_t /*permissions*/,
                    const char* type, uint32_t /*version*/,
                    const spa_dict* props) {
  auto* d = static_cast<PwData*>(data);
  if (std::strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
    // Bind only the "default" metadata object: it carries
    // default.audio.sink, which identifies the system default sink.
    const char* name = spa_dict_lookup(props, "metadata.name");
    if (name && std::strcmp(name, "default") == 0 && !d->metadataBound) {
      d->metadataBound = true;
      auto* md = static_cast<pw_metadata*>(pw_registry_bind(
          d->registry, id, type, PW_VERSION_METADATA, 0));
      if (md) {
        d->metadata = md;
        static const pw_metadata_events kMetadataEvents = [] {
          pw_metadata_events e{};
          e.version = PW_VERSION_METADATA_EVENTS;
          e.property = [](void* mdata, uint32_t /*subject*/,
                          const char* key, const char* /*type*/,
                          const char* value) -> int {
            auto* dd = static_cast<PwData*>(mdata);
            if (!key || std::strcmp(key, "default.audio.sink") != 0 ||
                !value)
              return 0;
            // value is JSON: {"name":"alsa_output...."}
            std::string v = value;
            auto np = v.find("\"name\"");
            if (np == std::string::npos) return 0;
            auto colon = v.find(':', np);
            if (colon == std::string::npos) return 0;
            auto q1 = v.find('"', colon);
            if (q1 == std::string::npos) return 0;
            auto q2 = v.find('"', q1 + 1);
            if (q2 == std::string::npos) return 0;
            dd->defaultSinkName = v.substr(q1 + 1, q2 - q1 - 1);
            std::fprintf(stderr,
                         "[b2b-engine] pipewire: default sink is \"%s\"\n",
                         dd->defaultSinkName.c_str());
            return 0;
          };
          return e;
        }();
        pw_metadata_add_listener(md, &d->metadataListener,
                                 &kMetadataEvents, d);
      }
    }
    return;
  }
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
  d->cycleFrames.store(int(n), std::memory_order_relaxed);
  if (buf->requested > 0 && buf->requested < n) n = uint32_t(buf->requested);
  d->ring->read(static_cast<float*>(sd->data), int(n));
  sd->chunk->offset = 0;
  sd->chunk->stride = stride;
  sd->chunk->size = n * uint32_t(stride);
  pw_stream_queue_buffer(d->stream, buf);
  d->frameCounter->fetch_add(n, std::memory_order_relaxed);
}

void streamStateChanged(void* data, pw_stream_state old,
                        pw_stream_state state, const char* error) {
  auto* d = static_cast<PwData*>(data);
  d->streamState.store(int(state), std::memory_order_relaxed);
  std::fprintf(stderr,
               "[b2b-engine] pipewire: stream state %d -> %d (node %u)\n",
               int(old), int(state),
               d->stream ? pw_stream_get_node_id(d->stream) : PW_ID_ANY);
  if (state == PW_STREAM_STATE_ERROR && !d->stopping.load() &&
      !d->recovering.load()) {
    d->streamError = true;
    d->wantReconnect.store(true, std::memory_order_relaxed);
    std::fprintf(stderr, "[b2b-engine] pipewire: stream error: %s\n",
                 error ? error : "?");
  }
  // A stream that falls back to UNCONNECTED after having been linked
  // (device removed, session manager restart) gets the same recovery
  // treatment: silence is the only alternative.
  if (state == PW_STREAM_STATE_UNCONNECTED && !d->stopping.load() &&
      !d->recovering.load() &&
      (old == PW_STREAM_STATE_PAUSED || old == PW_STREAM_STATE_STREAMING)) {
    d->wantReconnect.store(true, std::memory_order_relaxed);
    std::fprintf(stderr,
                 "[b2b-engine] pipewire: stream unlinked after being "
                 "live; scheduling recovery\n");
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
    if (!d_.loop) {
      std::fprintf(stderr,
                   "[b2b-engine] pipewire: pw_thread_loop_new failed\n");
      return false;
    }
    d_.context = pw_context_new(pw_thread_loop_get_loop(d_.loop), nullptr, 0);
    if (!d_.context) {
      std::fprintf(stderr, "[b2b-engine] pipewire: pw_context_new failed\n");
      return fail();
    }
    if (pw_thread_loop_start(d_.loop) != 0) {
      std::fprintf(stderr,
                   "[b2b-engine] pipewire: pw_thread_loop_start failed\n");
      return fail();
    }
    pw_thread_loop_lock(d_.loop);
    d_.core = pw_context_connect(d_.context, nullptr, 0);
    if (!d_.core) {
      std::fprintf(stderr,
                   "[b2b-engine] pipewire: pw_context_connect failed "
                   "(daemon unreachable? XDG_RUNTIME_DIR=%s)\n",
                   std::getenv("XDG_RUNTIME_DIR")
                       ? std::getenv("XDG_RUNTIME_DIR")
                       : "<unset>");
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
        std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (!d_.synced && std::chrono::steady_clock::now() < deadline)
      pw_thread_loop_timed_wait(d_.loop, 1);
    if (!d_.synced)
      std::fprintf(stderr,
                   "[b2b-engine] pipewire: core sync timed out; continuing "
                   "with %zu sink(s)\n",
                   d_.sinks.size());
    // The default-sink metadata can arrive slightly after the node
    // scan; when no device was requested it decides our target, so
    // give it one more short round before giving up on it.
    if (cfg_.device.empty() && d_.defaultSinkName.empty() &&
        !d_.sinks.empty()) {
      pw_core_sync(d_.core, PW_ID_CORE, 0);
      auto mdDeadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
      while (d_.defaultSinkName.empty() &&
             std::chrono::steady_clock::now() < mdDeadline)
        pw_thread_loop_timed_wait(d_.loop, 1);
    }
    pw_thread_loop_unlock(d_.loop);

    // Pick the target sink: explicit request first (exact description,
    // then substring over description/name); otherwise the system
    // default resolved from metadata. Pinning the default too makes
    // routing deterministic and hello.device truthful.
    const SinkInfo* target = nullptr;
    if (!cfg_.device.empty()) {
      for (const auto& s : d_.sinks)
        if (s.description == cfg_.device) { target = &s; break; }
      if (!target)
        for (const auto& s : d_.sinks)
          if (s.description.find(cfg_.device) != std::string::npos ||
              s.name.find(cfg_.device) != std::string::npos) {
            target = &s;
            break;
          }
    } else if (!d_.defaultSinkName.empty()) {
      for (const auto& s : d_.sinks)
        if (s.name == d_.defaultSinkName) { target = &s; break; }
    }
    targetSerial_ = target ? target->serial : "";
    openedName_ = target ? target->description
                         : std::string("PipeWire default");
    std::fprintf(stderr,
                 "[b2b-engine] pipewire: %zu sink(s), default=\"%s\" "
                 "target=\"%s\" serial=%s requested=\"%s\"\n",
                 d_.sinks.size(), d_.defaultSinkName.c_str(),
                 openedName_.c_str(),
                 targetSerial_.empty() ? "<unpinned>"
                                       : targetSerial_.c_str(),
                 cfg_.device.c_str());
    return true;
  }

  bool start(FrameRing* ring) override {
    d_.ring = ring;
    d_.channels = ring->channels();
    if (!connectStream()) return false;
    stopRecovery_ = false;
    recovery_ = std::thread([this] { recoveryMain(); });
    return true;
  }

  // Create + connect the playback stream (also used by recovery).
  // Caller must NOT hold the thread-loop lock.
  bool connectStream() {
    pw_thread_loop_lock(d_.loop);
    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Music", PW_KEY_APP_NAME, "b2b-engine",
        PW_KEY_NODE_NAME, "b2b-engine", PW_KEY_NODE_DESCRIPTION,
        "B2B Studio engine", nullptr);
    // Ask the session manager for a low quantum (128 frames ~= 2.7 ms
    // at 48 kHz): PipeWire honours node.latency as the stream's
    // requested graph quantum when the device allows it. The actual
    // cycle size is measured in streamProcess and reported via
    // latencyMs()/the state log — never just assumed.
    pw_properties_set(props, PW_KEY_NODE_LATENCY, "128/48000");
  // Ask the graph to run at our quantum (honoured when this stream
  // drives or constrains the graph; ignored harmlessly otherwise).
  pw_properties_set(props, "node.force-quantum", "128");
    if (!targetSerial_.empty())
      pw_properties_set(props, PW_KEY_TARGET_OBJECT, targetSerial_.c_str());
    d_.stream = pw_stream_new_simple(pw_thread_loop_get_loop(d_.loop),
                                     "b2b-engine", props, &streamEvents_, &d_);
    if (!d_.stream) {
      std::fprintf(stderr, "[b2b-engine] pipewire: pw_stream_new failed\n");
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
    if (rc >= 0) {
      // Ask for activation ourselves too: after a session-manager
      // restart a freshly linked stream can sit PAUSED waiting for
      // the manager to start it; set_active is idempotent and the
      // manager still owns routing.
      pw_stream_set_active(d_.stream, true);
    }
    pw_thread_loop_unlock(d_.loop);
    if (rc < 0) {
      std::fprintf(stderr, "[b2b-engine] pipewire: connect failed %d\n", rc);
      return false;
    }
    return true;
  }

  // Never-silent recovery: when the stream errors out (device
  // unplugged, session manager restart), tear it down and reconnect —
  // re-resolving the target by name, since a re-plugged device comes
  // back with a new object serial. The frame clock is ours and keeps
  // its value; the graph and deck state survive untouched.
  void recoveryMain() {
    int backoffMs = 500;
    // Wedge detection: a stream that was STREAMING and then sits
    // PAUSED with a frozen frame counter (session manager died and
    // the stream was parked, target vanished without an unlink
    // event, ...) never recovers by itself — recreate it. The stall
    // threshold backs off so a long session-manager outage does not
    // spin the recreation.
    int64_t lastFrame = frame_.load();
    auto lastAdvance = std::chrono::steady_clock::now();
    auto lastWedge = lastAdvance;
    bool hasStreamed = false;
    int wedgeMs = 2000;
    while (!stopRecovery_) {
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
      if (stopRecovery_) break;
      int64_t cur = frame_.load();
      auto now = std::chrono::steady_clock::now();
      if (cur != lastFrame) {
        lastFrame = cur;
        lastAdvance = now;
        wedgeMs = 2000;
      }
      int st = d_.streamState.load();
      if (st == PW_STREAM_STATE_STREAMING) hasStreamed = true;
      if (hasStreamed && st == PW_STREAM_STATE_PAUSED &&
          now - lastAdvance > std::chrono::milliseconds(wedgeMs) &&
          now - lastWedge > std::chrono::milliseconds(wedgeMs)) {
        lastWedge = now;
        wedgeMs = std::min(wedgeMs * 2, 30000);
        std::fprintf(stderr,
                     "[b2b-engine] pipewire: stream parked with no "
                     "frames for %d ms; scheduling recovery\n",
                     wedgeMs / 2);
        d_.wantReconnect.store(true);
      }
      if (!d_.wantReconnect.load()) continue;
      d_.wantReconnect.store(false);
      std::fprintf(stderr,
                   "[b2b-engine] pipewire: recovering stream (device "
                   "loss?) — reconnecting\n");
      d_.recovering.store(true);
      pw_thread_loop_lock(d_.loop);
      if (d_.stream) {
        pw_stream_destroy(d_.stream);
        d_.stream = nullptr;
      }
      pw_thread_loop_unlock(d_.loop);
      // Re-resolve the target: newest registry entry matching the
      // opened name (or the default sink name) wins.
      const SinkInfo* target = nullptr;
      for (const auto& sk : d_.sinks)
        if (sk.description == openedName_ || sk.name == openedName_)
          target = &sk;
      if (!target && !d_.defaultSinkName.empty())
        for (const auto& sk : d_.sinks)
          if (sk.name == d_.defaultSinkName) target = &sk;
      if (target) {
        targetSerial_ = target->serial;
        openedName_ = target->description;
      }
      d_.streamError = false;
      bool okc = connectStream();
      d_.recovering.store(false);
      if (okc) {
        std::fprintf(stderr,
                     "[b2b-engine] pipewire: stream recovered, target "
                     "\"%s\" serial=%s\n",
                     openedName_.c_str(),
                     targetSerial_.empty() ? "<unpinned>"
                                           : targetSerial_.c_str());
        backoffMs = 500;
      } else {
        std::fprintf(stderr,
                     "[b2b-engine] pipewire: reconnect failed; will "
                     "retry\n");
        std::this_thread::sleep_for(std::chrono::milliseconds(backoffMs));
        backoffMs = std::min(backoffMs * 2, 5000);
        d_.wantReconnect.store(true);
      }
    }
  }

  void stop() override {
    d_.stopping.store(true);
    stopRecovery_ = true;
    if (recovery_.joinable()) recovery_.join();
    if (!d_.loop) return;
    pw_thread_loop_lock(d_.loop);
    if (d_.stream) {
      pw_stream_destroy(d_.stream);
      d_.stream = nullptr;
    }
    if (d_.metadata) {
      spa_hook_remove(&d_.metadataListener);
      pw_proxy_destroy(reinterpret_cast<pw_proxy*>(d_.metadata));
      d_.metadata = nullptr;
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
  bool deviceLinked() const override {
    int s = d_.streamState.load(std::memory_order_relaxed);
    return (s == PW_STREAM_STATE_PAUSED || s == PW_STREAM_STATE_STREAMING) &&
           !d_.streamError;
  }
  bool hadError() const override { return d_.streamError; }
  // Measured, not nominal: one process cycle (the negotiated graph
  // quantum) at the stream rate. Falls back to the render block until
  // the first cycle has run.
  double latencyMs() const override {
    int q = d_.cycleFrames.load(std::memory_order_relaxed);
    return (q > 0 ? q : 480) * 1000.0 / 48000.0;
  }
  int quantumFrames() const {
    return d_.cycleFrames.load(std::memory_order_relaxed);
  }
  bool streamError() const { return d_.streamError; }

 private:
  bool fail() {
    stop();
    return false;
  }

  EngineConfig cfg_;
  PwData d_;
  std::thread recovery_;
  bool stopRecovery_ = false;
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

#include <cstdio>

#include "backend.hpp"

AudioBackend* makePipeWireBackend(const EngineConfig&) {
  std::fprintf(stderr,
               "[b2b-engine] pipewire: not compiled in (build with "
               "libpipewire-0.3-dev installed to enable it)\n");
  return nullptr;
}

#endif  // HAVE_PIPEWIRE
