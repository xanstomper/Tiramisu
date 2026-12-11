// tiramisu/src/host/record_core.cpp
// Recorder state machine, capture ring and subscriber fan-out (pure logic).
#include "record_core.h"

#include <algorithm>
#include <chrono>

namespace longan {

record_core::record_core(int ring_slots, size_t max_pending_bytes)
    : slot_busy_(static_cast<size_t>(ring_slots > 0 ? ring_slots : 1), false),
      max_pending_bytes_(max_pending_bytes) {}

bool record_core::start() {
  std::lock_guard<std::mutex> lock(mu_);
  active_ = true;
  error_.clear();
  audio_active_ = false;
  audio_error_.clear();
  std::fill(slot_busy_.begin(), slot_busy_.end(), false);
  dropped_frames_ = 0;
  return true;
}

void record_core::stop() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    active_ = false;
    audio_active_ = false;
    std::fill(slot_busy_.begin(), slot_busy_.end(), false);
    for (auto& s : subs_) {
      s.dropped = true;
      s.queue.clear();
      s.queued_bytes = 0;
    }
  }
  cv_.notify_all();
}

void record_core::fail(const std::string& why) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    active_ = false;
    audio_active_ = false;
    error_ = why;
    std::fill(slot_busy_.begin(), slot_busy_.end(), false);
    for (auto& s : subs_) {
      s.dropped = true;
      s.queue.clear();
      s.queued_bytes = 0;
    }
  }
  cv_.notify_all();
}

bool record_core::active() const {
  std::lock_guard<std::mutex> lock(mu_);
  return active_;
}

bool record_core::failed() const {
  std::lock_guard<std::mutex> lock(mu_);
  return !active_ && !error_.empty();
}

std::string record_core::error() const {
  std::lock_guard<std::mutex> lock(mu_);
  return error_;
}

int record_core::acquire_slot() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!active_) return -1;
  for (size_t i = 0; i < slot_busy_.size(); ++i) {
    if (!slot_busy_[i]) {
      slot_busy_[i] = true;
      return static_cast<int>(i);
    }
  }
  ++dropped_frames_;
  return -1;
}

void record_core::release_slot(int slot) {
  std::lock_guard<std::mutex> lock(mu_);
  if (slot < 0 || static_cast<size_t>(slot) >= slot_busy_.size()) return;
  slot_busy_[static_cast<size_t>(slot)] = false;
}

int record_core::dropped_frames() const {
  std::lock_guard<std::mutex> lock(mu_);
  return dropped_frames_;
}

void record_core::note_encoded(uint64_t bytes, uint64_t now_us) {
  std::lock_guard<std::mutex> lock(mu_);
  ++frames_encoded_;
  bytes_encoded_ += bytes;
  if (window_start_us_ == 0) window_start_us_ = now_us;
  ++window_frames_;
  window_bytes_ += bytes;
  const uint64_t elapsed = now_us > window_start_us_ ? now_us - window_start_us_ : 0;
  if (elapsed >= 1000000u) {
    fps_ = static_cast<double>(window_frames_) * 1e6 / static_cast<double>(elapsed);
    bitrate_bps_ = static_cast<uint32_t>(
        static_cast<double>(window_bytes_) * 8.0 * 1e6 / static_cast<double>(elapsed));
    window_start_us_ = now_us;
    window_frames_ = 0;
    window_bytes_ = 0;
  }
}

void record_core::note_audio_encoded(uint64_t bytes, uint64_t now_us) {
  std::lock_guard<std::mutex> lock(mu_);
  ++audio_frames_encoded_;
  if (audio_window_start_us_ == 0) audio_window_start_us_ = now_us;
  ++audio_window_frames_;
  audio_window_bytes_ += bytes;
  const uint64_t elapsed =
      now_us > audio_window_start_us_ ? now_us - audio_window_start_us_ : 0;
  if (elapsed >= 1000000u) {
    audio_bitrate_bps_ = static_cast<uint32_t>(
        static_cast<double>(audio_window_bytes_) * 8.0 * 1e6 /
        static_cast<double>(elapsed));
    audio_window_start_us_ = now_us;
    audio_window_frames_ = 0;
    audio_window_bytes_ = 0;
  }
}

void record_core::set_audio_active(bool active) {
  std::lock_guard<std::mutex> lock(mu_);
  audio_active_ = active;
  if (active) audio_error_.clear();
}

void record_core::set_audio_error(const std::string& why) {
  std::lock_guard<std::mutex> lock(mu_);
  audio_active_ = false;
  audio_error_ = why;
}

uint32_t record_core::bitrate_bps() const {
  std::lock_guard<std::mutex> lock(mu_);
  return bitrate_bps_;
}

uint32_t record_core::audio_bitrate_bps() const {
  std::lock_guard<std::mutex> lock(mu_);
  return audio_bitrate_bps_;
}

double record_core::fps() const {
  std::lock_guard<std::mutex> lock(mu_);
  return fps_;
}

record_stats record_core::stats() const {
  std::lock_guard<std::mutex> lock(mu_);
  record_stats s;
  s.active = active_;
  s.fps = fps_;
  s.bitrate_bps = active_ ? bitrate_bps_ : 0;
  s.frames_encoded = frames_encoded_;
  s.bytes_sent = bytes_sent_;
  s.error = error_;
  s.audio_active = audio_active_;
  s.audio_bitrate_bps = audio_active_ ? audio_bitrate_bps_ : 0;
  s.audio_frames_encoded = audio_frames_encoded_;
  s.audio_error = audio_error_;
  return s;
}

void record_core::set_init_segment(const std::string& init) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    init_ = init;
    // Clients already waiting for the header get it now, in front of whatever
    // has queued up behind them. A client that connected before the encoder
    // produced the init has an EMPTY queue, so this must not require a queued
    // item: it is that client's very first byte.
    for (auto& s : subs_) {
      if (s.dropped || s.has_init) continue;
      s.queue.push_front(init_);
      s.queued_bytes += init_.size();
      s.has_init = true;
    }
  }
  cv_.notify_all();
}

std::string record_core::init_segment() const {
  std::lock_guard<std::mutex> lock(mu_);
  return init_;
}

int record_core::subscribe() {
  std::lock_guard<std::mutex> lock(mu_);
  subscriber s;
  s.id = next_sub_id_++;
  if (!init_.empty()) {
    s.queue.push_back(init_);
    s.queued_bytes = init_.size();
    s.has_init = true;
  }
  subs_.push_back(std::move(s));
  return subs_.back().id;
}

void record_core::unsubscribe(int id) {
  std::lock_guard<std::mutex> lock(mu_);
  subs_.erase(std::remove_if(subs_.begin(), subs_.end(),
                             [id](const subscriber& s) { return s.id == id; }),
              subs_.end());
}

size_t record_core::subscribers() const {
  std::lock_guard<std::mutex> lock(mu_);
  return subs_.size();
}

record_core::subscriber* record_core::find_locked(int id) {
  for (auto& s : subs_)
    if (s.id == id) return &s;
  return nullptr;
}

size_t record_core::broadcast(const std::string& bytes) {
  size_t alive = 0;
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto& s : subs_) {
      if (s.dropped) continue;
      if (s.queued_bytes + bytes.size() > max_pending_bytes_) {
        // The client is not draining its queue: cut it loose rather than
        // letting it hold the encoder's thread.
        s.dropped = true;
        s.queue.clear();
        s.queued_bytes = 0;
        bytes_dropped_ += bytes.size();
        continue;
      }
      s.queue.push_back(bytes);
      s.queued_bytes += bytes.size();
    }
    for (const auto& s : subs_)
      if (!s.dropped) ++alive;
  }
  if (alive) cv_.notify_all();
  return alive;
}

bool record_core::take(int id, std::string* bytes, int timeout_ms, bool* dropped) {
  if (dropped) *dropped = false;
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0), [&]() {
    subscriber* s = find_locked(id);
    if (!s) return true;
    return s->dropped || !s->queue.empty() || !active_;
  });
  subscriber* s = find_locked(id);
  if (!s) {
    if (dropped) *dropped = true;
    return false;
  }
  if (s->queue.empty()) {
    if (s->dropped) {
      if (dropped) *dropped = true;
      return false;
    }
    return false;  // timeout (or the recorder stopped with nothing queued)
  }
  *bytes = std::move(s->queue.front());
  s->queue.pop_front();
  s->queued_bytes -= bytes->size();
  bytes_sent_ += bytes->size();
  return true;
}

bool record_core::alive(int id) const {
  std::lock_guard<std::mutex> lock(mu_);
  for (const auto& s : subs_)
    if (s.id == id) return !s.dropped;
  return false;
}

uint64_t record_core::bytes_dropped() const {
  std::lock_guard<std::mutex> lock(mu_);
  return bytes_dropped_;
}

record_core& record_shared() {
  static record_core core;
  return core;
}

}  // namespace longan
