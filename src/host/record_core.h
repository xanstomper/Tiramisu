// tiramisu/src/host/record_core.h
// Recorder state shared by the Present hook, the encoder thread and the HTTP
// stream endpoints (issue #16, slice 1). PURE LOGIC: no Media Foundation, no
// D3D, no sockets, so the lifecycle, the capture ring and the subscriber
// back-pressure rules are unit-testable offline (tests/test_record.cpp).
#ifndef TIRAMISU_RECORD_CORE_H
#define TIRAMISU_RECORD_CORE_H

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace longan {

// Shape mirrors trt_record_stats in src/trt/bridge_d3d.h (what the bridge and
// /api/render-status report); this is the host-side source of truth.
struct record_stats {
  bool active = false;
  double fps = 0.0;
  uint32_t bitrate_bps = 0;
  uint64_t frames_encoded = 0;
  uint64_t bytes_sent = 0;
  std::string error;
  // --- audio (slice 2) ------------------------------------------------------
  bool audio_active = false;  // the AAC encoder is up and encoding
  uint32_t audio_bitrate_bps = 0;  // rolling 1 s window, like video
  uint64_t audio_frames_encoded = 0;  // AAC frames (1024 samples each)
  std::string audio_error;  // last audio failure, "" when none
};

// Off -> active -> off. A failed start stays failed (with the reason) until the
// next start attempt: the stream endpoint answers 503 instead of serving an
// empty stream, which is the "fail loudly" rule for a missing H.264 encoder.
class record_core {
 public:
  explicit record_core(int ring_slots = 3,
                       size_t max_pending_bytes = 4u << 20);

  // --- lifecycle --------------------------------------------------------
  // off/failed -> active. Idempotent while active.
  bool start();
  // active -> off; clears the capture ring and every subscriber's queue.
  void stop();
  // active -> failed with the reason. Also drops every subscriber, so clients
  // see the stream end instead of waiting on a dead recorder.
  void fail(const std::string& why);
  bool active() const;
  bool failed() const;
  std::string error() const;

  // --- capture ring (Present thread <-> encoder thread) -----------------
  // One of `ring_slots` staging slots, or -1 when the recorder is not active or
  // every slot is still with the encoder (drop the frame, never wait).
  int acquire_slot();
  void release_slot(int slot);
  int dropped_frames() const;
  int ring_slots() const { return static_cast<int>(slot_busy_.size()); }

  // --- encoder reporting ------------------------------------------------
  // One encoded sample: frames_encoded, fps and bitrate are derived from a
  // rolling 1 s window, which is what the dashboard shows.
  void note_encoded(uint64_t bytes, uint64_t now_us);
  // One encoded AAC frame (1024 samples). Same rolling-window accounting as
  // video; audio_frames_encoded counts frames, not bytes.
  void note_audio_encoded(uint64_t bytes, uint64_t now_us);
  // The AAC encoder's liveness and last failure. Audio is allowed to fail
  // without failing the stream: video keeps going, the dashboard shows the
  // audio error, and the init segment simply has no audio track.
  void set_audio_active(bool active);
  void set_audio_error(const std::string& why);
  record_stats stats() const;
  uint32_t bitrate_bps() const;
  double fps() const;
  uint32_t audio_bitrate_bps() const;

  // --- subscribers (HTTP stream clients) --------------------------------
  // The init segment (ftyp+moov) is kept so a client that connects mid-stream
  // gets a playable prefix before the next fragment. A client that connected
  // before the encoder produced it receives it as the first queued item.
  void set_init_segment(const std::string& init);
  std::string init_segment() const;

  int subscribe();
  void unsubscribe(int id);
  size_t subscribers() const;
  // Hand one fragment to every subscriber. A subscriber whose queue would pass
  // the byte cap is dropped (counted, not blocked) so a slow client can never
  // stall the encoder. Returns the number of subscribers still alive.
  size_t broadcast(const std::string& bytes);
  // Block up to timeout_ms for queued bytes. Returns false on timeout, or when
  // the subscriber was dropped (dropped = true) or the recorder stopped.
  bool take(int id, std::string* bytes, int timeout_ms, bool* dropped);
  bool alive(int id) const;
  uint64_t bytes_dropped() const;

 private:
  struct subscriber {
    int id = 0;
    bool dropped = false;
    bool has_init = false;  // ftyp+moov already queued for this client
    std::deque<std::string> queue;
    size_t queued_bytes = 0;
  };
  subscriber* find_locked(int id);

  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool active_ = false;
  std::string error_;
  std::vector<bool> slot_busy_;
  int dropped_frames_ = 0;
  uint64_t frames_encoded_ = 0;
  uint64_t bytes_encoded_ = 0;
  uint64_t window_start_us_ = 0;
  uint64_t window_bytes_ = 0;
  uint64_t window_frames_ = 0;
  double fps_ = 0.0;
  uint32_t bitrate_bps_ = 0;
  // --- audio (slice 2) ------------------------------------------------------
  bool audio_active_ = false;
  std::string audio_error_;
  uint64_t audio_frames_encoded_ = 0;
  uint64_t audio_window_start_us_ = 0;
  uint64_t audio_window_bytes_ = 0;
  uint64_t audio_window_frames_ = 0;
  uint32_t audio_bitrate_bps_ = 0;
  uint64_t bytes_sent_ = 0;
  uint64_t bytes_dropped_ = 0;
  std::string init_;
  std::vector<subscriber> subs_;
  int next_sub_id_ = 1;
  size_t max_pending_bytes_;
};

// The process-wide recorder state. The encoder, the Present hook and the HTTP
// server all talk to this one instance.
record_core& record_shared();

}  // namespace longan

#endif  // TIRAMISU_RECORD_CORE_H
