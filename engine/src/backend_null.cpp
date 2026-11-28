// NullBackend: timer-driven frame clock, no real device.
// See backend.hpp for the rationale.
#include <chrono>
#include <thread>

#include "backend.hpp"

bool NullBackend::start(FrameRing* ring) {
  ring_ = ring;
  running_.store(true);
  auto* th = new std::thread([this] {
    const int block = blockFrames();
    std::vector<float> scratch(size_t(block) * size_t(ring_->channels()));
    auto next = std::chrono::steady_clock::now();
    while (running_.load(std::memory_order_relaxed)) {
      next += std::chrono::microseconds(block * 1000000 / rate());
      ring_->read(scratch.data(), block);  // drain like a device would
      frame_.fetch_add(block, std::memory_order_relaxed);
      std::this_thread::sleep_until(next);
    }
  });
  thread_ = th;
  return true;
}

void NullBackend::stop() {
  if (!running_.exchange(false)) return;
  auto* th = static_cast<std::thread*>(thread_);
  if (th) {
    if (th->joinable()) th->join();
    delete th;
    thread_ = nullptr;
  }
}
