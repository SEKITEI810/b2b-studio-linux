// b2b-engine (Linux, protocol-compatible reimplementation) — full build.
// Implements the spec milestones per ../engine-spec/ENGINE_PROTOCOL_
// SPEC.md, including the worklet DSP ports (strips/iso/limiter/send &
// beat FX in dsp.hpp), the deck worklet's jog platter model and WSOLA
// master tempo, bulk TCP patch lane, and mic AEC (WebRTC APM when
// built with it, NLMS fallback). See README.md for the honest
// deviation / remainder list.
//
// stdout is protocol-only. All logging goes to stderr (the shell relays
// it with an [engine] prefix).

#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

#include "aec.hpp"
#include "backend.hpp"
#include "graph.hpp"
#include "json.hpp"
#include "mic.hpp"

namespace {

// ---------------------------------------------------------------- clock
int64_t monoNs() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// ---------------------------------------------------------------- state
EngineConfig g_cfg;
std::unique_ptr<AudioBackend> g_backend;
std::unique_ptr<Graph> g_graph;
FrameRing g_deviceRing;  // graph -> device (backend channels)
FrameRing g_tapRing;     // graph -> tap scheduler (4 ch)
int64_t g_startNs = 0;   // monoNs() at engine start == frame 0
std::atomic<int> g_bulkPort{0};  // bulk TCP port (0 = no bulk lane)
std::atomic<int64_t> g_producedFrame{0};
std::atomic<int64_t> g_reporterBeat{0};
// Graph-mutex owner tracking (watchdog diagnostics): every acquisition
// of g_graph->mtx goes through GLock so a wedge names its holder.
std::atomic<const char*> g_graphHolder{""};
std::atomic<int64_t> g_graphHolderSince{0};
struct GLock {
  std::unique_lock<std::mutex> lk;
  explicit GLock(const char* tag) : lk(g_graph->mtx) {
    g_graphHolder.store(tag);
    g_graphHolderSince.store(monoNs());
  }
  ~GLock() { g_graphHolder.store(""); }
};

int64_t devRate() { return g_backend ? g_backend->rate() : 48000; }
int64_t frameAt(int64_t ns) {
  return (ns - g_startNs) * devRate() / 1000000000LL;
}
int64_t nsAtFrame(int64_t frame) {
  return g_startNs + frame * 1000000000LL / devRate();
}
int64_t curFrame() { return g_backend ? g_backend->currentFrame() : 0; }

std::atomic<bool> g_shutdown{false};
std::mutex g_cvMutex;
std::condition_variable g_cv;
void requestShutdown() {
  if (!g_shutdown.exchange(true)) {
    std::lock_guard<std::mutex> lk(g_cvMutex);
  }
  g_cv.notify_all();
}

// Stats for the stderr debug summary.
std::atomic<int64_t> g_patchCount{0};
std::atomic<int64_t> g_patchBytes{0};
std::atomic<double> g_tapPeak{0};

// ---------------------------------------------------------------- writer
// Single writer thread serializes everything on stdout so a JSON line
// and its PCM payload can never interleave with another message (3.1).
struct OutItem {
  std::string bytes;
  bool droppable = false;  // tap/mic blocks may drop under backpressure
};

std::mutex g_outMutex;
std::condition_variable g_outCv;
std::deque<OutItem> g_outQueue;
bool g_outDone = false;
constexpr size_t kOutQueueCap = 512;

void enqueueOut(std::string bytes, bool droppable = false) {
  {
    std::lock_guard<std::mutex> lk(g_outMutex);
    if (droppable && g_outQueue.size() >= kOutQueueCap) return;
    g_outQueue.push_back({std::move(bytes), droppable});
  }
  g_outCv.notify_one();
}

void enqueueLine(const std::string& jsonLine) { enqueueOut(jsonLine + "\n"); }

void writerMain() {
  // Non-blocking stdout: a stalled reader must not be able to wedge
  // the writer (and with it, engine shutdown) on a full pipe.
  int fl = ::fcntl(STDOUT_FILENO, F_GETFL, 0);
  if (fl >= 0) ::fcntl(STDOUT_FILENO, F_SETFL, fl | O_NONBLOCK);
  while (true) {
    OutItem item;
    {
      std::unique_lock<std::mutex> lk(g_outMutex);
      g_outCv.wait(lk, [] { return !g_outQueue.empty() || g_outDone; });
      if (g_outQueue.empty()) {
        if (g_outDone) return;
        continue;
      }
      item = std::move(g_outQueue.front());
      g_outQueue.pop_front();
    }
    const char* p = item.bytes.data();
    size_t left = item.bytes.size();
    while (left > 0) {
      ssize_t n = ::write(STDOUT_FILENO, p, left);
      if (n < 0) {
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          // The reader stalled (full pipe). Never wedge shutdown on
          // it: once the queue is marked done, abandon the item and
          // let the writer exit; otherwise back off briefly.
          bool done;
          {
            std::lock_guard<std::mutex> lk(g_outMutex);
            done = g_outDone;
          }
          if (done) return;
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
          continue;
        }
        requestShutdown();
        return;
      }
      p += n;
      left -= size_t(n);
    }
  }
}

bool outDrained() {
  std::lock_guard<std::mutex> lk(g_outMutex);
  return g_outQueue.empty();
}

// ---------------------------------------------------------------- output
std::string helloJson() {
  std::string mode = g_backend->mode();
  std::string s = "{\"t\":\"hello\"";
  s += ",\"device\":\"" + jsonEscape(g_backend->openedDeviceName()) + "\"";
  s += ",\"rate\":" + std::to_string(g_backend->rate());
  s += ",\"channels\":" + std::to_string(g_backend->outChannels());
  s += ",\"buffer_frames\":" + std::to_string(g_backend->blockFrames());
  s += ",\"mode\":\"" + mode + "\"";
  s += ",\"latency_ms\":" + fmtNum(g_backend->latencyMs());
  if (mode == "lowlat" || mode == "exclusive") {
    s += ",\"period_frames\":" + std::to_string(g_backend->blockFrames());
    s += ",\"default_period_frames\":" + std::to_string(g_backend->blockFrames());
    s += ",\"queue_frames\":" + std::to_string(g_backend->blockFrames() * 2);
  }
  int bulk = g_bulkPort.load();
  if (bulk > 0) s += ",\"bulk_port\":" + std::to_string(bulk);
  // No voice/micin: the page keeps its browser voice path (4.1).
  s += ",\"voice\":false,\"micin\":false";
  s += ",\"version\":\"0.3.0-full\"}";
  return s;
}

void sendTimeReply(int64_t id) {
  int64_t now = monoNs();
  std::string s = "{\"t\":\"time\",\"id\":" + std::to_string(id);
  s += ",\"host_ns\":" + std::to_string(now);
  s += ",\"frame\":" + std::to_string(curFrame()) + "}";
  enqueueLine(s);
}

double g_lastBendK[4] = {0, 0, 0, 0};

void sendPos(int64_t frame) {
  std::string decks = "[";
  bool first = true;
  std::string bendEvents;
  {
    GLock lk("sendPos");
    for (int d = 0; d < 4; ++d) {
      Deck& dk = g_graph->decks[d];
      // Bend coefficient reporting: emit when the smoothed jogBend
      // moves materially (grab, drag, release decay all included).
      if (std::fabs(dk.jogBend - g_lastBendK[d]) > .002) {
        g_lastBendK[d] = dk.jogBend;
        bendEvents += "{\"t\":\"deck\",\"r\":\"bend\",\"deck\":" +
                      std::to_string(d) +
                      ",\"k\":" + fmtNum(dk.jogBend) + "}\n";
      }
      if (!dk.hasBuffer && !dk.playing) continue;
      if (!first) decks += ",";
      first = false;
      decks += "{\"deck\":" + std::to_string(d);
      decks += ",\"pos\":" + fmtNum(dk.reportPos(frame, double(devRate())));
      decks += ",\"playing\":";
      decks += dk.playing ? "true" : "false";
      decks += "}";
    }
  }
  if (!bendEvents.empty()) enqueueLine(bendEvents.substr(0, bendEvents.size() - 1));
  decks += "]";
  std::string s = "{\"t\":\"pos\",\"frame\":" + std::to_string(frame);
  s += ",\"host_ns\":" + std::to_string(nsAtFrame(frame));
  s += ",\"decks\":" + decks;
  s += ",\"load\":0";
  s += ",\"overs\":" + std::to_string(g_backend ? g_backend->overs() : 0);
  s += ",\"gaps\":0,\"holes\":0";
  s += ",\"gap_worst_ms\":0,\"hole_worst_ms\":0";
  s += ",\"cb_frames\":" + std::to_string(g_backend->blockFrames());
  s += ",\"cb_first\":" + std::to_string(g_backend->blockFrames()) + "}";
  enqueueLine(s);
}

void sendTap(int64_t at, const float* pcm, int frames) {
  double peak = 0;
  for (int i = 0; i < frames * 4; ++i)
    peak = std::max(peak, double(std::fabs(pcm[i])));
  double cur = g_tapPeak.load();
  if (peak > cur) g_tapPeak.store(peak);
  std::string block = "{\"t\":\"tap\",\"frames\":" + std::to_string(frames);
  block += ",\"at\":" + std::to_string(at) + "}\n";
  block.append(reinterpret_cast<const char*>(pcm), size_t(frames) * 16);
  enqueueOut(std::move(block), /*droppable=*/true);
}

void sendMicBlock(const float* mono, int frames, int rate) {
  std::string block = "{\"t\":\"mic\",\"frames\":" + std::to_string(frames);
  block += ",\"rate\":" + std::to_string(rate) + "}\n";
  block.append(reinterpret_cast<const char*>(mono), size_t(frames) * 4);
  enqueueOut(std::move(block), /*droppable=*/true);
}

// ---------------------------------------------------------------- mic
struct MicMgr {
  std::mutex mtx;
  bool on = false;
  bool fed = false;
  int rate = 48000;
  std::thread th;
  std::atomic<bool> run{false};
  std::atomic<int64_t> framesIn{0};
} g_mic;

void micThreadMain(int wantRate) {
  AlsaMic mic;
  int rate = wantRate;
  if (!mic.open(rate)) {
    enqueueLine("{\"t\":\"error\",\"what\":\"mic: no capture device\"}");
    std::lock_guard<std::mutex> lk(g_mic.mtx);
    g_mic.on = false;
    return;
  }
  {
    std::lock_guard<std::mutex> lk(g_mic.mtx);
    g_mic.rate = rate;
  }
  std::string up = "{\"t\":\"micup\",\"device\":\"ALSA capture\"";
  up += ",\"rate\":" + std::to_string(rate) + ",\"channels\":1}";
  enqueueLine(up);
  Aec aec;
  std::fprintf(stderr, "[b2b-engine] mic open rate=%d aec=%s\n", rate,
               aec.stats().apm ? "webrtc-apm" : "nlms");
  float buf[480];
  int filled = 0;
  int64_t lastStat = monoNs();
  double sumSq = 0, sumSqOut = 0;
  int64_t sumN = 0;
  while (g_mic.run.load()) {
    int n = mic.readSome(buf + filled, 480 - filled);
    if (n < 0) {
      enqueueLine("{\"t\":\"error\",\"what\":\"mic: capture failed\"}");
      break;
    }
    if (n == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
    filled += n;
    if (filled < 480) continue;
    filled = 0;
    for (int i = 0; i < 480; ++i) sumSq += double(buf[i]) * buf[i];
    sumN += 480;
    g_mic.framesIn.fetch_add(480);
    // Echo reference: the programme bus ~30 ms behind the playhead
    // (the tap ring carries it as channels 0/1). Both AEC
    // implementations absorb the residual alignment error.
    float ref[480] = {0};
    {
      float tapBlk[480 * 4];
      int64_t refFrame = curFrame() - 1440;
      if (refFrame >= 0 && g_tapRing.peek(refFrame, tapBlk, 480)) {
        for (int i = 0; i < 480; ++i)
          ref[i] = (tapBlk[i * 4] + tapBlk[i * 4 + 1]) * 0.5f;
      }
    }
    float out[480];
    if (rate == 48000) {
      aec.processFrame(buf, ref, out);
    } else {
      // APM/NLMS are 48 kHz designs; other rates pass through.
      std::memcpy(out, buf, sizeof(out));
    }
    for (int i = 0; i < 480; ++i) sumSqOut += double(out[i]) * out[i];
    sendMicBlock(out, 480, rate);
    int64_t now = monoNs();
    if (now - lastStat > 1000000000LL) {
      lastStat = now;
      double rms = sumN ? std::sqrt(sumSq / double(sumN)) : 0;
      double db = rms > 1e-9 ? 20 * std::log10(rms) : -120;
      double rmsO = sumN ? std::sqrt(sumSqOut / double(sumN)) : 0;
      double dbO = rmsO > 1e-9 ? 20 * std::log10(rmsO) : -120;
      sumSq = 0;
      sumSqOut = 0;
      sumN = 0;
      AecStats st = aec.stats();
      int64_t fi = g_mic.framesIn.load();
      std::string s = "{\"t\":\"micstat\"";
      s += ",\"frames_in\":" + std::to_string(fi);
      s += ",\"frames_out\":" + std::to_string(fi);
      s += ",\"raw_db\":" + fmtNum(db);
      s += ",\"out_db\":" + fmtNum(dbO);
      s += ",\"erl\":" + fmtNum(st.erl);
      s += ",\"erle\":" + fmtNum(st.erle);
      s += ",\"delay\":" + fmtNum(st.delayMs);
      s += ",\"residual\":" + fmtNum(st.residual);
      s += ",\"ref_dropped\":0,\"mic_dropped\":0,\"voices_under\":0}";
      enqueueLine(s);
    }
  }
  mic.close();
}

void micStop() {
  g_mic.run.store(false);
  if (g_mic.th.joinable()) g_mic.th.join();
  std::lock_guard<std::mutex> lk(g_mic.mtx);
  g_mic.on = false;
  g_mic.fed = false;
}

void micCommand(const Json& msg) {
  bool on = msg.getBool("on", false);
  if (!on) {
    micStop();
    return;
  }
  micStop();
  bool fed = msg.getBool("fed", false);
  int rate = int(msg.getNum("rate", 48000));
  if (rate <= 0) rate = 48000;
  {
    std::lock_guard<std::mutex> lk(g_mic.mtx);
    g_mic.on = true;
    g_mic.fed = fed;
    g_mic.rate = rate;
  }
  if (fed) {
    // Page-captured mic arrives via micin; just report the mic as open.
    std::string up = "{\"t\":\"micup\",\"device\":\"fed\"";
    up += ",\"rate\":" + std::to_string(rate) + ",\"channels\":1}";
    enqueueLine(up);
    std::fprintf(stderr, "[b2b-engine] mic open (fed via micin)\n");
    return;
  }
  g_mic.run.store(true);
  g_mic.th = std::thread(micThreadMain, rate);
}

// ------------------------------------------------------------- WAV load
// Minimal RIFF/WAV decoder (PCM int + float) for the shell-origin
// `load` command (spec M12, partial). Anything else gets an error.
bool loadWavFile(const std::string& path, DeckBuffer& out, double& seconds) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  auto readAll = [&] {
    std::vector<uint8_t> data;
    uint8_t chunk[65536];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0)
      data.insert(data.end(), chunk, chunk + n);
    return data;
  };
  std::vector<uint8_t> d = readAll();
  std::fclose(f);
  if (d.size() < 44 || std::memcmp(d.data(), "RIFF", 4) != 0 ||
      std::memcmp(d.data() + 8, "WAVE", 4) != 0)
    return false;
  uint16_t fmtTag = 0, channels = 0, bits = 0;
  uint32_t rate = 0;
  size_t dataOff = 0, dataLen = 0;
  size_t p = 12;
  while (p + 8 <= d.size()) {
    uint32_t len = uint32_t(d[p + 4]) | (uint32_t(d[p + 5]) << 8) |
                   (uint32_t(d[p + 6]) << 16) | (uint32_t(d[p + 7]) << 24);
    if (std::memcmp(d.data() + p, "fmt ", 4) == 0 && len >= 16) {
      fmtTag = uint16_t(d[p + 8]) | (uint16_t(d[p + 9]) << 8);
      channels = uint16_t(d[p + 10]) | (uint16_t(d[p + 11]) << 8);
      rate = uint32_t(d[p + 12]) | (uint32_t(d[p + 13]) << 8) |
             (uint32_t(d[p + 14]) << 16) | (uint32_t(d[p + 15]) << 24);
      bits = uint16_t(d[p + 22]) | (uint16_t(d[p + 23]) << 8);
    } else if (std::memcmp(d.data() + p, "data", 4) == 0) {
      dataOff = p + 8;
      dataLen = len;
      break;
    }
    p += 8 + len + (len & 1);
  }
  if (!dataOff || !channels || !rate || channels > 2) return false;
  int bytesPer = bits / 8;
  if (bytesPer <= 0) return false;
  int64_t frames = int64_t(dataLen) / (bytesPer * channels);
  if (frames <= 0 || frames > 48000LL * 3600) return false;
  out.channels = channels;
  out.frames = frames;
  out.rate = rate;
  out.ch[0].assign(size_t(frames), 0.0f);
  out.ch[1].assign(size_t(frames), 0.0f);
  for (int64_t i = 0; i < frames; ++i) {
    for (int c = 0; c < channels; ++c) {
      size_t off = dataOff + (size_t(i) * channels + size_t(c)) * bytesPer;
      float v = 0;
      if (fmtTag == 3 && bits == 32) {
        std::memcpy(&v, d.data() + off, 4);
      } else if (fmtTag == 1 && bits == 16) {
        int16_t s = int16_t(uint16_t(d[off]) | (uint16_t(d[off + 1]) << 8));
        v = s / 32768.0f;
      } else if (fmtTag == 1 && bits == 24) {
        int32_t s = int32_t(d[off]) | (int32_t(d[off + 1]) << 8) |
                    (int32_t(d[off + 2]) << 16);
        if (s & 0x800000) s |= ~0xFFFFFF;
        v = float(s) / 8388608.0f;
      } else if (fmtTag == 1 && bits == 8) {
        v = (int(d[off]) - 128) / 128.0f;
      } else if (fmtTag == 1 && bits == 32) {
        int32_t s = 0;
        std::memcpy(&s, d.data() + off, 4);
        v = float(s / 2147483648.0);
      } else {
        return false;
      }
      out.ch[c][size_t(i)] = v;
    }
    if (channels == 1) out.ch[1][size_t(i)] = out.ch[0][size_t(i)];
  }
  if (channels == 1) out.channels = 2;
  seconds = double(frames) / rate;
  return true;
}

// ---------------------------------------------------------------- input
struct Pending {
  int kind = 0;  // 0 none, 1 patch, 2 voicein, 3 micin
  int deck = 0, tid = 0;
  int64_t off = 0;
  int frames = 0, channels = 0;
  size_t need = 0;
  std::string buf;
} g_pending;

void applyPayload(Pending& p) {
  if (p.kind == 1) {
    // patch: planar float32 into the deck buffer (spec 3.4)
    GLock lk("payload-patch");
    if (p.deck < 0 || p.deck > 3) return;
    Deck& dk = g_graph->decks[p.deck];
    DeckBuffer& b = dk.buffers[p.tid];
    if (b.frames == 0) {  // patch without alloc: create on the fly
      b.channels = p.channels;
      b.rate = double(devRate());
      b.frames = 0;
    }
    int64_t needFrames = p.off + p.frames;
    if (needFrames > b.frames) {
      b.ch[0].resize(size_t(needFrames), 0.0f);
      b.ch[1].resize(size_t(needFrames), 0.0f);
      b.frames = needFrames;
    }
    const float* src = reinterpret_cast<const float*>(p.buf.data());
    for (int c = 0; c < p.channels && c < 2; ++c) {
      std::memcpy(&b.ch[c][size_t(p.off)], src + size_t(c) * size_t(p.frames),
                  size_t(p.frames) * 4);
    }
    if (p.channels == 1) {
      std::memcpy(&b.ch[1][size_t(p.off)], src, size_t(p.frames) * 4);
      b.channels = 2;
    }
    if (needFrames > b.patchedEnd) b.patchedEnd = needFrames;
    dk.activeId = p.tid;
    dk.hasBuffer = true;
    g_patchCount.fetch_add(1);
    g_patchBytes.fetch_add(int64_t(p.buf.size()));
  } else if (p.kind == 2) {
    // voicein: stereo interleaved -> voice ring
    GLock lk("payload-voice");
    g_graph->voicePush(reinterpret_cast<const float*>(p.buf.data()),
                       p.frames);
  } else if (p.kind == 3) {
    // micin: page-captured mic; forward as mic blocks when fed mode.
    bool fed;
    int rate;
    {
      std::lock_guard<std::mutex> lk(g_mic.mtx);
      fed = g_mic.on && g_mic.fed;
      rate = g_mic.rate;
    }
    if (fed) {
      const float* src = reinterpret_cast<const float*>(p.buf.data());
      std::vector<float> mono(size_t(p.frames));
      for (int i = 0; i < p.frames; ++i)
        mono[size_t(i)] = (src[i * 2] + src[i * 2 + 1]) * 0.5f;
      g_mic.framesIn.fetch_add(p.frames);
      sendMicBlock(mono.data(), p.frames, rate);
    }
  }
}

// Returns payload byte count that follows this line (spec 3.3) and arms
// g_pending for its capture.
size_t handleLine(const std::string& line) {
  Json msg;
  JsonParser p(line);
  if (!p.parse(msg) || msg.type != Json::Obj) return 0;
  std::string t = msg.getStr("t");
  if (t.empty()) return 0;

  if (t == "patch") {
    double frames = msg.getNum("frames", 0);
    double channels = msg.getNum("channels", 1);
    if (frames < 0) frames = 0;
    if (frames > 48000.0 * 600) frames = 48000.0 * 600;
    if (channels < 1) channels = 1;
    if (channels > 2) channels = 2;
    g_pending.kind = 1;
    g_pending.deck = int(msg.getNum("deck", 0));
    g_pending.tid = int(msg.getNum("tid", 0));
    g_pending.off = int64_t(msg.getNum("off", 0));
    g_pending.frames = int(frames);
    g_pending.channels = int(channels);
    g_pending.buf.clear();
    g_pending.need = size_t(frames) * 4 * size_t(channels);
    return g_pending.need;
  }
  if (t == "voicein" || t == "micin") {
    double frames = msg.getNum("frames", 0);
    if (frames < 0) frames = 0;
    if (frames > 48000.0 * 60) frames = 48000.0 * 60;
    g_pending.kind = (t == "voicein") ? 2 : 3;
    g_pending.frames = int(frames);
    g_pending.buf.clear();
    g_pending.need = size_t(frames) * 8;
    return g_pending.need;
  }
  if (t == "time") {
    sendTimeReply(int64_t(msg.getNum("id", 0)));
    return 0;
  }
  if (t == "quit") {
    enqueueLine("{\"t\":\"bye\",\"why\":\"quit\"}");
    requestShutdown();
    return 0;
  }
  if (t == "mic") {
    micCommand(msg);
    return 0;
  }

  // Graph commands (all under the graph mutex; unique_lock because
  // the `load` path drops it during file I/O).
  GLock lkWrap("dispatch"); std::unique_lock<std::mutex>& lk = lkWrap.lk;
  Graph& g = *g_graph;
  int deck = int(msg.getNum("deck", 0));
  bool deckOk = deck >= 0 && deck < 4;

  if (t == "alloc" && deckOk) {
    int id = int(msg.getNum("id", 0));
    int64_t frames = int64_t(msg.getNum("frames", 0));
    double rate = msg.getNum("rate", double(devRate()));
    if (frames > 0 && frames <= 48000LL * 3600) {
      DeckBuffer b;
      b.channels = 2;
      b.rate = rate > 0 ? rate : double(devRate());
      b.frames = frames;
      b.ch[0].assign(size_t(frames), 0.0f);
      b.ch[1].assign(size_t(frames), 0.0f);
      Deck& dk = g.decks[deck];
      dk.buffers[id] = std::move(b);
      dk.activeId = id;
      dk.hasBuffer = true;
      dk.endedSent = false;
      std::fprintf(stderr, "[b2b-engine] alloc deck=%d id=%d frames=%lld "
                           "rate=%g\n",
                   deck, id, (long long)frames, rate);
    }
    return 0;
  }
  if (t == "unload" && deckOk) {
    Deck& dk = g.decks[deck];
    dk.buffers.clear();
    dk.hasBuffer = false;
    dk.playing = false;
    dk.jogActive = false;
    dk.settling = false;
    dk.rampLinear = false;
    dk.touchBrakeActive = false;
    dk.mtEngaged = false;
    dk.studioSent = false;
    return 0;
  }
  if (t == "load" && deckOk) {
    // Shell-origin only; carries a path the page could never send.
    std::string path = msg.getStr("path");
    int id = int(msg.getNum("id", 0));
    DeckBuffer b;
    double seconds = 0;
    lk.unlock();
    bool ok = loadWavFile(path, b, seconds);
    lk.lock();
    if (ok) {
      Deck& dk = g.decks[deck];
      dk.buffers[id] = std::move(b);
      dk.activeId = id;
      dk.hasBuffer = true;
      dk.endedSent = false;
      std::string s = "{\"t\":\"loaded\",\"deck\":" + std::to_string(deck);
      s += ",\"seconds\":" + fmtNum(seconds) + "}";
      enqueueLine(s);
      std::fprintf(stderr, "[b2b-engine] load deck=%d ok %.2fs\n", deck,
                   seconds);
    } else {
      enqueueLine("{\"t\":\"error\",\"what\":\"load: unsupported or "
                  "unreadable file\"}");
      std::fprintf(stderr, "[b2b-engine] load deck=%d failed: %s\n", deck,
                   path.c_str());
    }
    return 0;
  }
  if (t == "transport" && deckOk) {
    Deck& dk = g.decks[deck];
    int64_t now = curFrame();
    double atNs = msg.getNum("at_ns", 0);
    int64_t fe = atNs > 0 ? frameAt(int64_t(atNs)) : now;
    if (fe < 0) fe = 0;
    double dr = double(devRate());
    const Json* posV = msg.find("pos");
    double newPos = posV ? posV->num : dk.reportPos(fe, dr);
    bool wasPlaying = dk.playing;
    if (msg.find("rate")) dk.rateMul = msg.getNum("rate", dk.rateMul);
    if (msg.find("playing")) dk.playing = msg.getBool("playing", dk.playing);
    // Worklet transport ramps: with `ramp` set and a long brake, a
    // play/pause transition winds up / brakes quadratically over
    // jogBrakeSec via the platter model instead of snapping.
    bool ramped = false;
    if (msg.getBool("ramp", false) && dk.jogBrakeSec > .1 &&
        dk.hasBuffer && wasPlaying != dk.playing && !dk.jogActive) {
      if (!dk.playing) {  // brake to a stop from the audible rate
        dk.freePos = dk.reportPos(fe, dr);
        if (!dk.jogOwned()) dk.jogOmega = dk.effRate();
        dk.rampFrom = dk.jogOmega;
      } else {  // wind up from a standstill at the target position
        dk.freePos = newPos;
        dk.jogOmega = 0;
        dk.rampFrom = 0;
      }
      dk.rampT = 0;
      dk.rampLinear = true;
      dk.settling = true;
      ramped = true;
    }
    dk.anchorFrame = fe;
    dk.anchorPosSec = newPos;
    if (msg.getBool("releaseJog", false)) {
      dk.jogActive = false;
      dk.settling = false;
      dk.rampLinear = false;
      dk.touchBrakeActive = false;
      dk.jogBend = 0;
      dk.jogOmega = dk.playing ? dk.effRate() : 0;
      dk.freePos = newPos;
    }
    if (dk.playing) dk.endedSent = false;
    std::fprintf(stderr,
                 "[b2b-engine] transport deck=%d pos=%.3f rate=%g "
                 "playing=%d at_frame=%lld ramp=%d\n",
                 deck, newPos, dk.rateMul, int(dk.playing), (long long)fe,
                 int(ramped));
    return 0;
  }
  if (t == "loop" && deckOk) {
    Deck& dk = g.decks[deck];
    dk.loopActive = msg.getBool("active", false);
    dk.loopStartSec = msg.getNum("startSec", 0);
    dk.loopEndSec = msg.getNum("endSec", 0);
    return 0;
  }
  if (t == "gain" && deckOk) {
    g.decks[deck].gain = msg.getNum("value", 1.0);
    return 0;
  }
  if (t == "slip" && deckOk) {
    g.decks[deck].slip = msg.getBool("value", false);
    return 0;
  }
  if (t == "trim" && deckOk) {
    double v = msg.getNum("value", 1.0);
    if (v > 0.5 && v < 2.0) g.decks[deck].trim = v;
    return 0;
  }
  if (t == "mt" && deckOk) {
    // Master tempo: rendered by the WSOLA studio path in the graph
    // (engagement hysteresis mirrors the deck worklet).
    g.decks[deck].mtOn = msg.getBool("on", false);
    return 0;
  }
  if (t == "key" && deckOk) {
    g.decks[deck].keySemis = int(msg.getNum("semis", 0));
    return 0;
  }
  if (t == "jogfeel" && deckOk) {
    Deck& dk = g.decks[deck];
    // Worklet validation: mass in (0.05, 20), touch in (0, 20),
    // brake in [0, 60).
    if (msg.find("mass"))
      dk.jogMass = std::max(0.051, std::min(19.9,
                                            msg.getNum("mass", dk.jogMass)));
    if (msg.find("touch"))
      dk.jogTouchP = std::max(
          0.001, std::min(19.9, msg.getNum("touch", dk.jogTouchP)));
    if (msg.find("brake"))
      dk.jogBrakeSec = std::max(
          0.0, std::min(59.9, msg.getNum("brake", dk.jogBrakeSec)));
    return 0;
  }
  if (t == "jogmode" && deckOk) {
    // Accepted and stored nowhere: the page only sends jogmode when
    // hello advertises it (we do not), and the vinyl/CDJ distinction
    // already arrives per-touch as the scratch flag.
    return 0;
  }
  if (t == "jog" && deckOk) {
    Deck& dk = g.decks[deck];
    bool active = msg.getBool("active", dk.jogActive);
    int64_t now = curFrame();
    double dr = double(devRate());
    auto readHand = [&] {
      double h = msg.getNum("hand", dk.jogHand);
      dk.jogHand = std::max(-64.0, std::min(64.0, h));
      dk.jogHandAge = 0;
    };
    if (active && !dk.jogActive) {
      // Grab (worklet): freePos takes over from the audible position,
      // the platter keeps its current rate; touching a spinning record
      // with a still hand starts the touch-brake.
      dk.freePos = dk.reportPos(now, dr);
      dk.jogOmega = dk.playing ? dk.effRate() : 0.0;
      dk.settling = false;
      dk.rampLinear = false;
      dk.jogActive = true;
      if (msg.find("scratch"))
        dk.jogScratch = msg.getBool("scratch", false);
      if (msg.find("hand")) readHand();
      if (dk.jogScratch && dk.jogOmega != 0) {
        dk.tbFrom = dk.jogOmega;
        dk.tbT = 0;
        dk.tbLen = std::max(.02, dk.jogBrakeSec);
        dk.touchBrakeActive = true;
      }
      std::fprintf(stderr, "[b2b-engine] jog deck=%d grab scratch=%d\n",
                   deck, int(dk.jogScratch));
    } else if (active) {
      if (msg.find("scratch"))
        dk.jogScratch = msg.getBool("scratch", dk.jogScratch);
      if (msg.find("hand")) readHand();
    } else if (dk.jogActive) {
      // Release: the platter settles back to the transport rate in
      // the renderer (anchored event fires at settle-out); deadStop
      // snaps hand/bend/omega immediately.
      dk.jogActive = false;
      dk.settling = true;
      dk.touchBrakeActive = false;
      bool dead = msg.getBool("deadStop", false);
      if (dead) {
        dk.jogHand = 0;
        dk.jogBend = 0;
        dk.jogOmega = dk.playing ? dk.effRate() : 0.0;
      }
      std::fprintf(stderr,
                   "[b2b-engine] jog deck=%d release dead=%d\n",
                   deck, int(dead));
    }
    return 0;
  }
  if (t == "param") {
    std::string node = msg.getStr("node");
    std::string name = msg.getStr("name");
    std::string op = msg.getStr("op");
    double value = msg.getNum("value", 0);
    double atNs = msg.getNum("at_ns", 0);
    int64_t atFrame = atNs > 0 ? frameAt(int64_t(atNs)) : curFrame();
    if (atFrame < 0) atFrame = 0;
    if (name == "gain") {
      Automation& a = g.param(node, "gain");
      if (op == "set") a.addSet(value, atFrame);
      else if (op == "ramp") a.addRamp(value, atFrame);
      else if (op == "target")
        a.addTarget(value, atFrame, msg.getNum("tau", 0.03));
      else if (op == "cancel") a.addCancel(atFrame, double(devRate()));
      else if (op == "value") a.setValueNow(value, curFrame());
    } else if (!node.empty() && !name.empty()) {
      // Worklet param (strip/fx/iso/send/limiter coefficients):
      // consumed by the DSP units in the graph (dsp.hpp). k-rate
      // params take the value directly; ramp/target ops land on the
      // target value (the units smooth internally where the worklet
      // does).
      if (op == "set" || op == "value" || op == "ramp" || op == "target")
        g.miscParams[node + "." + name] = value;
    }
    return 0;
  }
  if (t == "route") {
    const Json* dc = msg.find("deckChannel");
    if (dc && dc->type == Json::Arr) {
      for (int i = 0; i < 4 && i < int(dc->arr.size()); ++i)
        if (dc->arr[size_t(i)].type == Json::Num)
          g.deckChannel[i] = int(dc->arr[size_t(i)].num);
    }
    if (msg.find("outChannels")) g.outChannels = int(msg.getNum("outChannels", 2));
    if (msg.find("phonesPair")) g.phonesPair = int(msg.getNum("phonesPair", 1));
    if (msg.find("mainsPair")) g.mainsPair = int(msg.getNum("mainsPair", 0));
    if (msg.find("pedals")) g.pedals = msg.getBool("pedals", false);
    if (msg.find("voicesMain")) g.voicesMain = msg.getBool("voicesMain", false);
    if (msg.find("voicesBoth")) g.voicesBoth = msg.getBool("voicesBoth", false);
    std::fprintf(stderr,
                 "[b2b-engine] route outCh=%d mainsPair=%d phonesPair=%d\n",
                 g.outChannels, g.mainsPair, g.phonesPair);
    return 0;
  }
  if (t == "mute") {
    g.muted = msg.getBool("on", false);
    std::fprintf(stderr, "[b2b-engine] mute=%d\n", int(g.muted));
    return 0;
  }
  if (t == "grid") {
    double atNs = msg.getNum("at_ns", 0);
    g.gridPhase = msg.getNum("phase", 0);
    g.gridBps = msg.getNum("bps", 0);
    g.gridFrame = atNs > 0 ? frameAt(int64_t(atNs)) : curFrame();
    return 0;
  }
  // Unknown t values are ignored by design (spec 2.4).
  return 0;
}

void readerMain() {
  std::string buf;
  size_t payloadLeft = 0;
  char chunk[65536];
  while (!g_shutdown.load()) {
    ssize_t n = ::read(STDIN_FILENO, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;  // EOF: shell is gone
    buf.append(chunk, size_t(n));
    size_t consumed = 0;
    while (true) {
      if (payloadLeft > 0) {
        size_t avail = buf.size() - consumed;
        size_t take = avail < payloadLeft ? avail : payloadLeft;
        g_pending.buf.append(buf.data() + consumed, take);
        consumed += take;
        payloadLeft -= take;
        if (payloadLeft > 0) break;
        applyPayload(g_pending);
        g_pending.kind = 0;
        g_pending.buf.clear();
        continue;
      }
      size_t nl = buf.find('\n', consumed);
      if (nl == std::string::npos) break;
      std::string line = buf.substr(consumed, nl - consumed);
      consumed = nl + 1;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (!line.empty()) payloadLeft = handleLine(line);
      if (g_shutdown.load()) break;
    }
    buf.erase(0, consumed);
  }
  requestShutdown();
}


// ------------------------------------------------------------- bulk TCP
// Spec 5: when hello carries bulk_port, the shell connects here and
// sends ONLY patch messages (same framing as stdio: JSON header line
// + raw planar PCM). The listener must keep accepting for the whole
// session — while bulk_port is advertised, the shell never falls back
// to stdin for patches.
void bulkConnMain(int fd) {
  std::string buf;
  Pending p;
  size_t payloadLeft = 0;
  char chunk[65536];
  while (!g_shutdown.load()) {
    ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    buf.append(chunk, size_t(n));
    size_t consumed = 0;
    while (true) {
      if (payloadLeft > 0) {
        size_t avail = buf.size() - consumed;
        size_t take = avail < payloadLeft ? avail : payloadLeft;
        p.buf.append(buf.data() + consumed, take);
        consumed += take;
        payloadLeft -= take;
        if (payloadLeft > 0) break;
        applyPayload(p);
        p.kind = 0;
        p.buf.clear();
        continue;
      }
      size_t nl = buf.find('\n', consumed);
      if (nl == std::string::npos) break;
      std::string line = buf.substr(consumed, nl - consumed);
      consumed = nl + 1;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty()) continue;
      Json msg;
      JsonParser jp(line);
      if (!jp.parse(msg) || msg.type != Json::Obj) continue;
      if (msg.getStr("t") != "patch") continue;  // patch only, by spec
      double frames = msg.getNum("frames", 0);
      double channels = msg.getNum("channels", 1);
      if (frames < 0) frames = 0;
      if (frames > 48000.0 * 600) frames = 48000.0 * 600;
      if (channels < 1) channels = 1;
      if (channels > 2) channels = 2;
      p.kind = 1;
      p.deck = int(msg.getNum("deck", 0));
      p.tid = int(msg.getNum("tid", 0));
      p.off = int64_t(msg.getNum("off", 0));
      p.frames = int(frames);
      p.channels = int(channels);
      p.buf.clear();
      p.need = size_t(frames) * 4 * size_t(channels);
      payloadLeft = p.need;
      if (payloadLeft == 0) { applyPayload(p); p.kind = 0; }
    }
    buf.erase(0, consumed);
  }
  ::close(fd);
  std::fprintf(stderr, "[b2b-engine] bulk: connection closed\n");
}

void bulkAcceptMain(int listenFd) {
  while (!g_shutdown.load()) {
    int fd = ::accept(listenFd, nullptr, nullptr);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    std::fprintf(stderr, "[b2b-engine] bulk: shell connected\n");
    std::thread(bulkConnMain, fd).detach();
  }
  ::close(listenFd);
}

// Bind 127.0.0.1:0 and return the port (0 = unavailable; hello then
// omits bulk_port and all patches stay on stdin).
int startBulkServer() {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(fd, 4) != 0) {
    ::close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    ::close(fd);
    return 0;
  }
  int port = ntohs(addr.sin_port);
  std::thread(bulkAcceptMain, fd).detach();
  std::fprintf(stderr, "[b2b-engine] bulk: listening on 127.0.0.1:%d\n",
               port);
  return port;
}

// ------------------------------------------------------------- producer
// Renders graph blocks ahead of the playhead into the device ring and
// the tap ring. Lookahead ~6 blocks (60 ms) bounds command latency.
void producerMain() {
  const int block = g_backend->blockFrames();
  const int devCh = g_backend->outChannels();
  std::vector<float> devBuf(size_t(block) * size_t(devCh));
  std::vector<float> tapBuf(size_t(block) * 4);
  const int64_t lookahead = int64_t(block) * 6;
  while (!g_shutdown.load()) {
    int64_t target = curFrame() + lookahead;
    int64_t produced = g_producedFrame.load();
    if (produced >= target) {
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      continue;
    }
    {
      GLock lk("producer");
      g_graph->renderBlock(produced, block, devCh, devBuf.data(),
                           tapBuf.data());
    }
    g_deviceRing.write(produced, devBuf.data(), block);
    g_tapRing.write(produced, tapBuf.data(), block);
    g_producedFrame.store(produced + block);
  }
}

// ------------------------------------------------------------- reporter
void reporterMain() {
  const int block = g_backend->blockFrames();
  const int64_t posEvery = 960;  // 20 ms at 48 kHz
  int64_t nextPosFrame = posEvery;
  int64_t tapCursor = 0;
  int64_t nextMeterFrame = devRate() / 5;  // 200 ms
  int64_t lastDebugNs = monoNs();
  int64_t lastDipNs = 0;
  // Frame-clock stall (lost) detection.
  int64_t lastFrameSeen = -1;
  int64_t lastAdvanceNs = monoNs();
  bool lostSent = false;
  int64_t lostSeq = 0;
  std::vector<float> tapBuf(size_t(block) * 4);
  while (!g_shutdown.load()) {
    g_reporterBeat.fetch_add(1, std::memory_order_relaxed);
    int64_t frame = curFrame();
    bool didWork = false;
    if (frame != lastFrameSeen) {
      lastFrameSeen = frame;
      lastAdvanceNs = monoNs();
      lostSent = false;
    } else if (!lostSent && frame > 0 &&
               monoNs() - lastAdvanceNs > 100000000LL) {
      // The device clock stalled > 100 ms: report `lost` for every
      // playing deck (the worklet's LostTime equivalent), once per
      // stall episode.
      lostSent = true;
      double stallMs = (monoNs() - lastAdvanceNs) / 1e6;
      GLock lk("rep-lost");
      for (int d = 0; d < 4; ++d) {
        Deck& dk = g_graph->decks[d];
        if (!dk.playing) continue;
        std::string s = "{\"t\":\"deck\",\"r\":\"lost\",\"deck\":" +
                        std::to_string(d);
        s += ",\"ms\":" + fmtNum(stallMs);
        s += ",\"seq\":" + std::to_string(++lostSeq) + "}";
        enqueueLine(s);
      }
      std::fprintf(stderr,
                   "[b2b-engine] frame clock stalled %.0f ms (lost)\n",
                   stallMs);
    }
    while (tapCursor + block <= frame) {
      if (g_tapRing.peek(tapCursor, tapBuf.data(), block)) {
        sendTap(tapCursor, tapBuf.data(), block);
      } else {
        std::vector<float> silence(size_t(block) * 4, 0.0f);
        sendTap(tapCursor, silence.data(), block);
      }
      tapCursor += block;
      didWork = true;
    }
    if (frame >= nextPosFrame) {
      sendPos(frame);
      nextPosFrame = frame + posEvery;
      didWork = true;
    }
    if (frame >= nextMeterFrame) {
      nextMeterFrame = frame + devRate() / 5;
      double peakL, peakR, sq;
      int64_t cnt;
      double stripPeak[6];
      double limMin;
      double dipFast = 0, dipSlow = 0;
      {
        GLock lk("rep-meter");
        peakL = g_graph->masterPeakL;
        peakR = g_graph->masterPeakR;
        sq = g_graph->masterSq;
        cnt = g_graph->masterCount;
        limMin = g_graph->limMinGain;
        for (int i = 0; i < 6; ++i) stripPeak[i] = g_graph->stripPeak[i];
        g_graph->masterPeakL = g_graph->masterPeakR = 0;
        g_graph->masterSq = 0;
        g_graph->masterCount = 0;
        g_graph->limMinGain = 1.0;
        g_graph->limMain.minGr = 1.0;
        dipFast = g_graph->masterRmsFast;
        dipSlow = g_graph->masterRmsSlow;
      }
      double rms = cnt ? std::sqrt(sq / double(cnt)) : 0;
      std::string m = "{\"t\":\"master\",\"peakL\":" + fmtNum(peakL);
      m += ",\"peakR\":" + fmtNum(peakR) + ",\"rms\":" + fmtNum(rms) + "}";
      enqueueLine(m);
      double gr = limMin < 1.0 ? -20 * std::log10(std::max(limMin, 1e-6)) : 0;
      enqueueLine("{\"t\":\"lim\",\"which\":\"master\",\"gr\":" +
                  fmtNum(gr) + "}");
      for (int ch = 0; ch < 4; ++ch) {
        double fade = 1.0;
        {
          GLock lk("rep-fade");
          char nb[32];
          std::snprintf(nb, sizeof(nb), "chanGain%d", ch);
          fade = g_graph->param(nb, "gain").valueAt(frame, double(devRate()));
        }
        double bite = stripPeak[ch] > 1.0 ? stripPeak[ch] - 1.0 : 0;
        std::string s = "{\"t\":\"meter\",\"channel\":" + std::to_string(ch);
        s += ",\"peak\":" + fmtNum(stripPeak[ch]);
        s += ",\"fade\":" + fmtNum(fade);
        s += ",\"bite\":" + fmtNum(bite) + "}";
        enqueueLine(s);
      }
      // Deck events (ended / anchored / bend / starved / studio /
      // studiostep / lost).
      std::vector<DeckEvent> evs;
      {
        GLock lk("rep-events");
        evs.swap(g_graph->pendingEvents);
      }
      for (const auto& e : evs) {
        std::string s = "{\"t\":\"deck\",\"r\":\"";
        if (e.kind == 2) {
          s += "bend\",\"deck\":" + std::to_string(e.deck);
          s += ",\"k\":" + fmtNum(e.k) + "}";
        } else if (e.kind == 3) {
          s += "starved\",\"deck\":" + std::to_string(e.deck);
          s += ",\"pos\":" + fmtNum(e.posSec) + ",\"ms\":0}";
        } else if (e.kind == 4) {
          s += "studio\",\"deck\":" + std::to_string(e.deck);
          s += ",\"on\":";
          s += e.on ? "true" : "false";
          s += ",\"rate\":" + fmtNum(e.k) + "}";
        } else if (e.kind == 5) {
          s += "studiostep\",\"deck\":" + std::to_string(e.deck);
          s += ",\"ms\":" + fmtNum(e.k) + ",\"jog\":false";
          s += ",\"settling\":false,\"omega\":0";
          s += ",\"rate\":" + fmtNum(e.posSec) + "}";
        } else if (e.kind == 6) {
          s += "lost\",\"deck\":" + std::to_string(e.deck);
          s += ",\"ms\":" + fmtNum(e.k);
          s += ",\"seq\":" + std::to_string(e.atFrame) + "}";
        } else {
          s += e.kind == 1 ? "anchored" : "ended";
          s += "\",\"deck\":" + std::to_string(e.deck);
          s += ",\"pos\":" + fmtNum(e.posSec);
          s += ",\"ctxTime\":" + std::to_string(nsAtFrame(e.atFrame)) +
               "}";
        }
        enqueueLine(s);
      }
      // Master RMS dip report (diagnostics): the fast RMS fell far
      // below the slow average while programme was audible.
      {
        int64_t now = monoNs();
        if (dipSlow > 0.02 && dipFast < 0.35 * dipSlow &&
            now - lastDipNs > 1000000000LL) {
          lastDipNs = now;
          std::string s = "{\"t\":\"dip\",\"fast\":" + fmtNum(dipFast);
          s += ",\"slow\":" + fmtNum(dipSlow);
          s += ",\"frame\":" + std::to_string(frame) + ",\"decks\":\"\"}";
          enqueueLine(s);
        }
      }
      didWork = true;
    }
    int64_t now = monoNs();
    if (now - lastDebugNs > 2000000000LL) {
      lastDebugNs = now;
      double peak = g_tapPeak.exchange(0);
      std::string decksInfo;
      {
        GLock lk("rep-debug");
        for (int d = 0; d < 4; ++d) {
          Deck& dk = g_graph->decks[d];
          if (!dk.hasBuffer && !dk.playing) continue;
          char b[96];
          std::snprintf(b, sizeof(b), " [d%d %s pos=%.2f]",
                        d, dk.playing ? "play" : "stop",
                        dk.reportPos(frame, double(devRate())));
          decksInfo += b;
        }
      }
      std::fprintf(stderr,
                   "[b2b-engine] frame=%lld patches=%lld (%lld B) "
                   "tapPeak=%.3f%s\n",
                   (long long)frame, (long long)g_patchCount.load(),
                   (long long)g_patchBytes.load(), peak, decksInfo.c_str());
    }
    if (!didWork) std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

// ---------------------------------------------------------------- args
void parseArgs(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--device" && i + 1 < argc) {
      g_cfg.device = argv[++i];
    } else if (a == "--exclusive") {
      g_cfg.exclusive = true;
    } else if (a == "--lowlat") {
      g_cfg.lowlat = true;
    } else if (a == "--channels" && i + 1 < argc) {
      int n = std::atoi(argv[++i]);
      if (n >= 1 && n <= 64) g_cfg.channels = n;
    }
    // Unknown args are ignored (spec 9.3).
  }
}

// Probe: wait until the backend's frame clock advances (or timeout).
bool probeBackend(AudioBackend* b, int timeoutMs) {
  auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  int64_t f0 = b->currentFrame();
  while (std::chrono::steady_clock::now() < deadline) {
    if (b->currentFrame() > f0) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return b->currentFrame() > f0;
}

}  // namespace

int main(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  parseArgs(argc, argv);
  g_startNs = monoNs();

  // Backend selection: B2B_ENGINE_BACKEND forces one; otherwise
  // PipeWire -> ALSA -> null, probing that frames actually advance
  // (a PipeWire stream nobody links never advances: spec 9.2 caveat).
  const char* force = std::getenv("B2B_ENGINE_BACKEND");
  std::vector<std::string> order;
  if (force && *force) {
    order.push_back(force);
    if (std::string(force) != "null") order.push_back("null");
  } else {
    order = {"pipewire", "alsa", "null"};
  }
  for (const std::string& kind : order) {
    std::unique_ptr<AudioBackend> cand;
    if (kind == "pipewire") cand.reset(makePipeWireBackend(g_cfg));
    else if (kind == "alsa") cand.reset(makeAlsaBackend(g_cfg));
    else if (kind == "null") cand.reset(new NullBackend(g_cfg));
    if (!cand) {
      std::fprintf(stderr, "[b2b-engine] backend %s unavailable\n",
                   kind.c_str());
      continue;
    }
    g_deviceRing.init(cand->outChannels(), 32768);
    if (!cand->start(&g_deviceRing)) {
      std::fprintf(stderr, "[b2b-engine] backend %s failed to start\n",
                   kind.c_str());
      cand->stop();
      continue;
    }
    // PipeWire gets a patient probe: on a real desktop the session
    // manager can take a second or more to link a stream to a pro
    // interface (profile probing), and the old 900 ms window fell
    // back to the null backend — guaranteed silence — on the user's
    // machine (2026-11-29 field report).
    int probeMs = kind == "pipewire" ? 2500 : 400;
    if (!probeBackend(cand.get(), probeMs)) {
      // A PipeWire stream that is linked (PAUSED/STREAMING with a
      // node) but has not flowed yet is still preferable to the null
      // backend: the link exists, the graph will run, and falling
      // back would guarantee silence for the whole session.
      if (kind == "pipewire" && cand->deviceLinked() &&
          !cand->hadError()) {
        std::fprintf(stderr,
                     "[b2b-engine] backend pipewire: stream linked but "
                     "frames not advancing yet; keeping it rather than "
                     "falling back to silence\n");
        g_backend = std::move(cand);
        break;
      }
      std::fprintf(stderr,
                   "[b2b-engine] backend %s: frames not advancing, "
                   "falling back\n",
                   kind.c_str());
      cand->stop();
      continue;
    }
    g_backend = std::move(cand);
    break;
  }
  if (!g_backend) {  // cannot happen (null always works), but be safe
    g_backend.reset(new NullBackend(g_cfg));
    g_deviceRing.init(g_backend->outChannels(), 32768);
    g_backend->start(&g_deviceRing);
  }
  g_tapRing.init(4, 32768);
  g_graph.reset(new Graph(double(g_backend->rate())));

  std::fprintf(stderr,
               "[b2b-engine] start (%s backend) device=\"%s\" opened=\"%s\" "
               "mode=%s rate=%d channels=%d\n",
               g_backend->kind(), g_cfg.device.c_str(),
               g_backend->openedDeviceName().c_str(),
               g_backend->mode().c_str(), g_backend->rate(),
               g_backend->outChannels());

  g_bulkPort.store(startBulkServer());
  std::thread writer(writerMain);
  enqueueLine(helloJson());
  if (g_cfg.exclusive) {
    // Protocol completeness (the current page cannot request
    // exclusive — spec 2.2/7): report honestly whether this backend
    // actually holds the device exclusively.
    if (std::string(g_backend->kind()) == "alsa") {
      enqueueLine("{\"t\":\"card\",\"held\":true,\"why\":\"alsa "
                  "direct open\"}");
    } else {
      std::string s = "{\"t\":\"card\",\"held\":false,\"why\":\"refused: "
                      "exclusive mode is not available on the ";
      s += g_backend->kind();
      s += " backend\"}";
      enqueueLine(s);
    }
  }
  std::thread reader(readerMain);
  std::thread producer(producerMain);
  std::thread reporter(reporterMain);
  // Watchdog: proves which subsystem is alive when something wedges.
  // try_lock only — it must never become part of a deadlock.
  std::thread watchdog([] {
    rusage ruPrev{};
    getrusage(RUSAGE_SELF, &ruPrev);
    int64_t ruPrevNs = monoNs();
    while (!g_shutdown.load()) {
      std::this_thread::sleep_for(std::chrono::seconds(5));
      if (g_shutdown.load()) break;
      rusage ruNow{};
      getrusage(RUSAGE_SELF, &ruNow);
      int64_t nowNs = monoNs();
      double cpuSec =
          (ruNow.ru_utime.tv_sec + ruNow.ru_stime.tv_sec) -
          (ruPrev.ru_utime.tv_sec + ruPrev.ru_stime.tv_sec) +
          ((ruNow.ru_utime.tv_usec + ruNow.ru_stime.tv_usec) -
           (ruPrev.ru_utime.tv_usec + ruPrev.ru_stime.tv_usec)) / 1e6;
      double cpuPct = nowNs > ruPrevNs
                          ? cpuSec / ((nowNs - ruPrevNs) / 1e9) * 100
                          : 0;
      ruPrev = ruNow;
      ruPrevNs = nowNs;
      long outq = -1;
      if (g_outMutex.try_lock()) {
        outq = long(g_outQueue.size());
        g_outMutex.unlock();
      }
      long graphLocked = -1;
      if (g_graph && g_graph->mtx.try_lock()) {
        graphLocked = 0;
        g_graph->mtx.unlock();
      }
      const char* holder = g_graphHolder.load();
      double heldSec =
          graphLocked != 0 && g_graphHolderSince.load() > 0
              ? (monoNs() - g_graphHolderSince.load()) / 1e9
              : 0;
      std::fprintf(stderr,
                   "[b2b-engine] wd frame=%lld produced=%lld repBeat=%lld "
                   "outq=%ld graphBusy=%ld holder=%s held=%.1fs "
                   "overs=%lld cpu=%.1f%%\n",
                   (long long)curFrame(),
                   (long long)g_producedFrame.load(),
                   (long long)g_reporterBeat.load(), outq, graphLocked,
                   holder ? holder : "?", heldSec,
                   (long long)(g_backend ? g_backend->overs() : 0), cpuPct);
    }
  });
  watchdog.detach();

  {
    std::unique_lock<std::mutex> lk(g_cvMutex);
    g_cv.wait(lk, [] { return g_shutdown.load(); });
  }

  micStop();
  if (g_backend) g_backend->stop();
  for (int i = 0; i < 50 && !outDrained(); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  {
    std::lock_guard<std::mutex> lk(g_outMutex);
    g_outDone = true;
  }
  g_outCv.notify_all();
  writer.join();
  producer.detach();
  reporter.detach();
  reader.detach();
  std::fprintf(stderr, "[b2b-engine] exit\n");
  return 0;
}
