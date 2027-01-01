// tiramisu/src/trt/bridge_miles.cpp
// Miles Sound System (mss32.dll / miles.dll) bridge — per-handle sample &
// stream management with real PCM/WAV/MP3/Ogg decode routed into trt_audio.
#include "bridge_miles.h"
#include "audio_codecs.h"
#include "bridge_audio.h"
#include "images.h"
#include "thunk.h"
#include "trt.h"

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace {
namespace mileslog { static void line(const char* s) { trt_core_log(s); } }
#define log_line(s_) mileslog::line(s_)

constexpr int MILES_SUCCESS = 1;
constexpr int SMP_DONE = 0;
constexpr int SMP_PLAYING = 4;
constexpr int SMP_STOPPED = 8;

struct miles_handle {
  u64 voice_id = 0;
  std::vector<int16_t> pcm;
  u32 rate = 44100;
  u32 channels = 2;
  float volume = 1.0f;
  float pan = 0.5f;
  int loop_count = 1;
  int status = SMP_DONE;
  bool is_stream = false;
  // Sample-buffer surface. Miles streams audio through a ring of buffers the
  // guest fills with AIL_load_sample_buffer and queries with
  // AIL_sample_buffer_info; the ring size, the open buffer and the four
  // channel levels therefore have to be per handle, not constants.
  int buffer_count = 1;             // AIL_set_sample_buffer_count, 1..8
  unsigned buffer_size = 0;         // bytes per buffer (0 = not sized yet)
  unsigned buffer_used = 0;         // bytes the guest filled the open buffer with
  const void* buffer_ptr = nullptr; // where that buffer lives in guest memory
  unsigned format = 3;              // DIG_F_STEREO_16
  bool active = false;              // true after start/resume until stop/end
  u64 user_data[8] = {};            // AIL_set_sample_user_data slots (UINTa)
  void* eob_cb = nullptr;           // AIL_register_EOB_callback
  int in_eob = 0;                   // re-entrancy guard for the guest callback
  float channel_levels[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  // Core-sample surface (S1): type/address/position/loop-block and the
  // SOB/EOS callbacks are per handle, exactly like the buffer ring above.
  // Position is in guest-format bytes; while the voice is active it advances
  // from position_bytes at the handle's playback rate (the mixer takes the
  // whole buffer in one submit, so elapsed wall time is the only progress
  // signal the bridge honestly has).
  unsigned type_flags = 0;            // AIL_set_sample_type flags
  const void* address_ptr = nullptr;  // AIL_set_sample_address start
  unsigned address_len = 0;           // ... and its length in bytes
  unsigned position_bytes = 0;        // base position (guest-format bytes)
  unsigned long long started_ns = 0;  // steady_clock ns at (re)start, 0=held
  int loop_start = 0;                 // AIL_set_sample_loop_block offsets
  int loop_end = 0;                   // 0 = no loop block set
  void* sob_cb = nullptr;             // AIL_register_SOB_callback
  void* eos_cb = nullptr;             // AIL_register_EOS_callback
  int in_sob = 0;                     // re-entrancy guards, as in_eob
  int in_eos = 0;
};

// Miles packs format into DIG_F_* codes: low bit = 16-bit, bit 1 = stereo.
unsigned miles_bytes_per_sample(unsigned format) {
  return (format & 1u) ? 2u : 1u;
}
unsigned miles_channels_for(unsigned format) {
  return (format & 2u) ? 2u : 1u;
}

std::mutex g_miles_mu;
std::recursive_mutex g_miles_guest_mu;  // AIL_lock/AIL_unlock
thread_local int g_miles_lock_depth = 0;
std::atomic<u64> g_miles_seq{1};
std::unordered_set<miles_handle*> g_miles_handles;
int g_miles_driver_token = 1;
// Digital-driver state the guest set: master volume scales every voice the
// bridge submits, and the open parameters are what AIL_digital_latency /
// AIL_active_sample_count answer against.
int g_miles_master_volume = 127;  // 0..127, AIL_set_digital_master_volume
unsigned g_miles_driver_rate = 44100;
char g_miles_error[256] = "";     // AIL_set_error / AIL_last_error

unsigned long long miles_now_ns() {
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void miles_set_error_locked(const char* msg) {
  snprintf(g_miles_error, sizeof(g_miles_error), "%s", msg ? msg : "");
}

miles_handle* alloc_handle(bool is_stream) {
  auto* h = new miles_handle();
  h->voice_id = (0x4D494C53ull << 32) | g_miles_seq.fetch_add(1);
  h->is_stream = is_stream;
  h->status = SMP_DONE;
  std::lock_guard<std::mutex> lk(g_miles_mu);
  g_miles_handles.insert(h);
  return h;
}

miles_handle* find_handle_locked(void* p) {
  auto* h = static_cast<miles_handle*>(p);
  return (h && g_miles_handles.find(h) != g_miles_handles.end()) ? h : nullptr;
}

// Container-shaped payloads (a header announces a format) that do not decode
// get a named refusal; bare PCM buffers are not containers and stay quiet.
bool miles_container_shaped(const u8* d, size_t n) {
  if (!d || n < 4) return false;
  if (memcmp(d, "RIFF", 4) == 0 || memcmp(d, "OggS", 4) == 0) return true;
  if (memcmp(d, "ID3", 3) == 0 || memcmp(d, "FSB", 3) == 0) return true;
  if (memcmp(d, "MSS", 3) == 0) return true;
  return d[0] == 0xFF && (d[1] & 0xE0) == 0xE0;  // MPEG frame sync
}

bool decode_into_handle_locked(miles_handle* h, const u8* data, size_t len,
                               const char* label) {
  if (!h || !data || len == 0) return false;
  trt_decoded_pcm dec{};
  const char* why = nullptr;
  if (trt_decode_audio_buffer_ex(data, len, &dec, &why) == 0 && dec.samples &&
      dec.frames > 0) {
    h->rate = dec.rate ? dec.rate : 44100u;
    h->channels = dec.channels ? dec.channels : 2u;
    h->pcm.assign(dec.samples, dec.samples + static_cast<size_t>(dec.frames) * h->channels);
    free(dec.samples);
    return true;
  }
  // Named and silent: the handle still exists and reports a length, but a
  // container we cannot decode must say so instead of vanishing.
  if (miles_container_shaped(data, len)) {
    trt_audio_log_unsupported(label, "sample",
                              (why && why[0]) ? why : "decode failed");
  }
  return false;
}

unsigned miles_frame_bytes(const miles_handle* h) {
  const unsigned ch = h->channels ? h->channels : 1u;
  return ch * miles_bytes_per_sample(h->format);
}

// Total sample length in guest-format bytes (0 when nothing is loaded).
unsigned miles_total_bytes_locked(const miles_handle* h) {
  if (!h->pcm.empty()) {
    const unsigned ch = h->channels ? h->channels : 1u;
    return static_cast<unsigned>(h->pcm.size() / ch) * miles_frame_bytes(h);
  }
  return h->address_len;
}

unsigned miles_total_ms_locked(const miles_handle* h) {
  const unsigned fb = miles_frame_bytes(h);
  if (!fb || !h->rate) return 0;
  const unsigned long long frames = miles_total_bytes_locked(h) / fb;
  return static_cast<unsigned>(frames * 1000ull / h->rate);
}

// Current position in guest-format bytes. While active it advances from the
// base at the playback rate; an infinite loop wraps (inside the loop block
// when one is set), a finite play clamps at the end.
unsigned miles_position_locked(const miles_handle* h) {
  unsigned pos = h->position_bytes;
  if (h->active && h->started_ns) {
    const unsigned long long elapsed = miles_now_ns() - h->started_ns;
    const unsigned long long adv =
        elapsed * h->rate * miles_frame_bytes(h) / 1000000000ull;
    pos = static_cast<unsigned>(pos + adv);
  }
  const unsigned total = miles_total_bytes_locked(h);
  if (h->loop_count == 0 && h->loop_end > h->loop_start &&
      pos >= static_cast<unsigned>(h->loop_end)) {
    const unsigned span = static_cast<unsigned>(h->loop_end - h->loop_start);
    pos = static_cast<unsigned>(h->loop_start) +
          (pos - static_cast<unsigned>(h->loop_start)) % span;
  } else if (total && pos > total) {
    pos = (h->loop_count == 0) ? (pos % total) : total;
  }
  return pos;
}

// Ingest guest sample data at address/len: container decode first, then raw
// PCM in the handle's format (the AIL_load_sample_buffer fallback).
void miles_ingest_locked(miles_handle* h, const void* data, unsigned len) {
  if (!h || !data || len == 0) return;
  if (decode_into_handle_locked(h, static_cast<const u8*>(data), len, "(buffer)"))
    return;
  if ((h->format & 1u) == 0) {
    const auto* raw = static_cast<const u8*>(data);
    h->pcm.resize(len);
    for (unsigned i = 0; i < len; ++i)
      h->pcm[i] = static_cast<int16_t>((static_cast<int>(raw[i]) - 128) << 8);
  } else {
    const size_t n = len / sizeof(int16_t);
    h->pcm.resize(n);
    if (n > 0) memcpy(h->pcm.data(), data, n * sizeof(int16_t));
  }
}

bool load_file_bytes(const char* filename, std::vector<u8>* out) {
  if (!filename || !filename[0] || !out) return false;
  u16 wpath[512] = {};
  size_t n = 0;
  for (; filename[n] && n < 511u; ++n) {
    wpath[n] = static_cast<u16>(static_cast<unsigned char>(filename[n]));
  }
  wpath[n] = 0;
  char resolved[1024] = {};
  const char* open_p = filename;
  if (trt_vfs_resolve_utf16_rw(wpath, 0, resolved, sizeof(resolved)) == 0 && resolved[0]) {
    open_p = resolved;
  }
  FILE* f = fopen(open_p, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0 || sz > (64L << 20)) {
    fclose(f);
    return false;
  }
  out->resize(static_cast<size_t>(sz));
  const size_t got = fread(out->data(), 1, out->size(), f);
  fclose(f);
  out->resize(got);
  return got > 0;
}

void submit_handle_locked(miles_handle* h) {
  if (!h) return;
  if (!h->pcm.empty()) {
    const u32 bytes = static_cast<u32>(h->pcm.size() * sizeof(int16_t));
    const float gain = h->volume *
                       (static_cast<float>(g_miles_master_volume) / 127.0f);
    trt_audio_submit_voice(h->voice_id, h->pcm.data(), bytes, h->rate, h->channels,
                           2u, (h->loop_count == 0) ? 1u : 0u, gain);
  }
  // Mark done after submission so games polling AIL_sample_status / AIL_stream_status
  // for cutscene/dialogue completion never soft-lock.
  h->status = SMP_DONE;
}

}  // namespace

extern "C" {

int TRT_GUEST_ABI miles_AIL_startup(void) {
  log_line("miles: AIL_startup -> active PCM/WAV/MP3/Ogg bridge");
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_shutdown(void) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  for (auto* h : g_miles_handles) delete h;
  g_miles_handles.clear();
  return MILES_SUCCESS;
}

const char* TRT_GUEST_ABI miles_AIL_last_error(void) { return g_miles_error; }

int TRT_GUEST_ABI miles_AIL_set_error(const char* msg) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  miles_set_error_locked(msg);
  return MILES_SUCCESS;
}

void* TRT_GUEST_ABI miles_AIL_allocate_sample_handle(void* dig) {
  (void)dig;
  return alloc_handle(false);
}

int TRT_GUEST_ABI miles_AIL_free_sample_handle(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) {
    g_miles_handles.erase(h);
    delete h;
  }
  return MILES_SUCCESS;
}

void* TRT_GUEST_ABI miles_AIL_open_digital_driver(unsigned rate, unsigned bits,
                                                  int channels, unsigned flags) {
  (void)bits; (void)channels; (void)flags;
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (rate) g_miles_driver_rate = rate;
  return &g_miles_driver_token;
}

int TRT_GUEST_ABI miles_AIL_close_digital_driver(void* dig) {
  (void)dig;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_volume(void* sam, int vol) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) {
    h->volume = std::clamp(static_cast<float>(vol) / 127.0f, 0.0f, 1.0f);
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_volume_pan(void* sam, float vol, float pan) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) {
    h->volume = std::clamp(vol, 0.0f, 1.0f);
    h->pan = std::clamp(pan, 0.0f, 1.0f);
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_pan(void* sam, int pan) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) {
    h->pan = std::clamp(static_cast<float>(pan) / 127.0f, 0.0f, 1.0f);
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_loop_count(void* sam, int count) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) h->loop_count = count;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_file(void* sam, const void* file_image, int block) {
  (void)block;
  if (!file_image) return 0;
  // Best-effort RIFF/Ogg/MP3 size probe from header (RIFF carries explicit size).
  const auto* b = static_cast<const u8*>(file_image);
  size_t len = 0;
  if (memcmp(b, "RIFF", 4) == 0) {
    u32 rsz = 0;
    memcpy(&rsz, b + 4, 4);
    if (rsz > 0 && rsz < (64u << 20)) len = static_cast<size_t>(rsz) + 8u;
  }
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) {
    if (len > 0) decode_into_handle_locked(h, b, len, "AIL_set_sample_file");
    h->status = SMP_STOPPED;
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_load_sample_buffer(void* sam, unsigned index,
                                               const void* data, unsigned len) {
  (void)index;
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam); h && data && len > 0) {
    h->buffer_ptr = data;
    h->buffer_size = len;
    h->buffer_used = len;
    miles_ingest_locked(h, data, len);
    if (h->active) {
      submit_handle_locked(h);
      h->buffer_used = 0;
    }
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_start_sample(void* sam) {
  void* sob = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_miles_mu);
    if (auto* h = find_handle_locked(sam)) {
      h->active = true;
      h->status = SMP_PLAYING;
      h->position_bytes = 0;
      h->started_ns = miles_now_ns();
      submit_handle_locked(h);
      // The bridge hands the buffer to the mixer in one call, so the open
      // buffer is free again by the time start returns.
      h->buffer_used = 0;
      if (!h->in_sob && h->sob_cb) {
        h->in_sob = 1;
        sob = h->sob_cb;
      }
    }
  }
  // Start-of-buffer callback, lock dropped (same discipline as EOB): the
  // handler may re-enter the bridge.
  if (sob) {
    trt_call_guest(sob, (u64)(uintptr_t)sam, 0, 0, 0);
    std::lock_guard<std::mutex> lk(g_miles_mu);
    if (auto* h = find_handle_locked(sam)) h->in_sob = 0;
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_stop_sample(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) {
    h->position_bytes = miles_position_locked(h);  // freeze where it stopped
    h->started_ns = 0;
    h->active = false;
    h->status = SMP_STOPPED;
    h->buffer_used = 0;
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_end_sample(void* sam) {
  void* eob = nullptr;
  void* eos = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_miles_mu);
    auto* h = find_handle_locked(sam);
    if (!h) return 0;
    h->active = false;
    h->started_ns = 0;
    h->status = SMP_DONE;
    h->buffer_used = 0;  // the guest is done with the open buffer
    if (!h->in_eob && h->eob_cb) {
      h->in_eob = 1;
      eob = h->eob_cb;
    }
    if (!h->in_eos && h->eos_cb) {
      h->in_eos = 1;
      eos = h->eos_cb;
    }
  }
  // The callbacks run with the handle lock dropped: the guest handler is
  // expected to fill and start the next buffer, which re-enters this bridge.
  // The re-entrancy guards stop a handler that only chains buffers from
  // recursing without bound. EOB (buffer consumed) fires before EOS (sample
  // ended), matching the order Miles reports them.
  if (eob) {
    trt_call_guest(eob, (u64)(uintptr_t)sam, 0, 0, 0);
    std::lock_guard<std::mutex> lk(g_miles_mu);
    if (auto* h = find_handle_locked(sam)) h->in_eob = 0;
  }
  if (eos) {
    trt_call_guest(eos, (u64)(uintptr_t)sam, 0, 0, 0);
    std::lock_guard<std::mutex> lk(g_miles_mu);
    if (auto* h = find_handle_locked(sam)) h->in_eos = 0;
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_sample_status(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) return h->status;
  return SMP_DONE;
}

// No audio device exposes its latency to the bridge, so the honest answer is
// the mixer's own submission period: 20 ms. Named once in the log so a title
// timing against it is diagnosable instead of silently trusting a constant.
int TRT_GUEST_ABI miles_AIL_digital_latency(void* dig) {
  (void)dig;
  static std::atomic<int> s_named{0};
  if (s_named.fetch_add(1) == 0)
    log_line("miles: AIL_digital_latency -> 20ms mixer submission period "
             "(no device latency probe)");
  return 20;
}

int TRT_GUEST_ABI miles_AIL_init_sample(void* sam, int format) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  h->format = (unsigned)format;
  h->channels = miles_channels_for(h->format);
  h->buffer_size = 0;
  h->buffer_used = 0;
  h->buffer_ptr = nullptr;
  h->active = false;
  h->status = SMP_STOPPED;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_resume_sample(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) {
    h->active = true;
    h->started_ns = miles_now_ns();
    if (h->buffer_used > 0 && !h->pcm.empty()) {
      submit_handle_locked(h);
      h->buffer_used = 0;
    } else {
      h->status = SMP_PLAYING;
    }
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_register_EOB_callback(void* sam, void* cb) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  h->eob_cb = cb;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_sample_buffer_available(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  // An unsized handle always accepts the first buffer; after that the open
  // buffer is available again as soon as the mixer took it.
  return (h->buffer_size == 0 || h->buffer_used < h->buffer_size) ? 1 : 0;
}

int TRT_GUEST_ABI miles_AIL_sample_buffer_info(void* sam, void* p_pos, void* p_len,
                                               void* p_max_len, void* p_pool_len,
                                               void* p_buffer) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  if (p_pos) *(int*)p_pos = 0;  // submitted buffers are consumed immediately
  if (p_len) *(int*)p_len = (int)h->buffer_used;
  if (p_max_len) *(int*)p_max_len = (int)h->buffer_size;
  if (p_pool_len) *(int*)p_pool_len = (int)(h->buffer_size * (unsigned)h->buffer_count);
  if (p_buffer) *(const void**)p_buffer = h->buffer_ptr;
  return MILES_SUCCESS;
}

u32 TRT_GUEST_ABI miles_AIL_sample_user_data(void* sam, int idx) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h || idx < 0 || idx >= 8) return 0;
  return static_cast<u32>(h->user_data[idx]);
}

int TRT_GUEST_ABI miles_AIL_set_sample_user_data(void* sam, int idx, u32 val) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  if (idx < 0 || idx >= 8) return 0;
  h->user_data[idx] = val;
  return MILES_SUCCESS;
}

u64 TRT_GUEST_ABI miles_AIL_sample_user_data64(void* sam, int idx) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h || idx < 0 || idx >= 8) return 0;
  return h->user_data[idx];
}

int TRT_GUEST_ABI miles_AIL_set_sample_user_data64(void* sam, int idx, u64 val) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  if (idx < 0 || idx >= 8) return 0;
  h->user_data[idx] = val;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_buffer_count(void* sam, int count) {
  if (count < 1) count = 1;
  if (count > 8) count = 8;  // Miles caps the ring at 8 buffers
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  h->buffer_count = count;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_channel_levels(void* sam, float l1, float l2,
                                                      float l3, float l4) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  h->channel_levels[0] = std::clamp(l1, 0.0f, 1.0f);
  h->channel_levels[1] = std::clamp(l2, 0.0f, 1.0f);
  h->channel_levels[2] = std::clamp(l3, 0.0f, 1.0f);
  h->channel_levels[3] = std::clamp(l4, 0.0f, 1.0f);
  // The mixer voice has one gain: the mean of the levels in use is the honest
  // reduction of a per-channel request.
  const unsigned n = h->channels ? (h->channels > 4u ? 4u : h->channels) : 1u;
  float sum = 0.0f;
  for (unsigned i = 0; i < n; ++i) sum += h->channel_levels[i];
  h->volume = sum / (float)n;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_playback_rate(void* sam, int rate) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(sam)) h->rate = rate ? (u32)rate : 44100u;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_minimum_sample_buffer_size(void* dig, int rate, int format) {
  (void)dig;
  if (rate <= 0) rate = 44100;
  // A tenth of a second: one buffer never underruns at the rate the guest
  // asked for, in the format it asked for.
  unsigned bytes = (unsigned)rate / 10u * miles_bytes_per_sample((unsigned)format) *
                   miles_channels_for((unsigned)format);
  if (bytes < 1024u) bytes = 1024u;
  return (int)bytes;
}
void* TRT_GUEST_ABI miles_AIL_mem_alloc_lock(size_t bytes) {
  return calloc(1, bytes ? bytes : 64u);
}
int TRT_GUEST_ABI miles_AIL_init_sample12(void* sam, int format, unsigned flags) {
  (void)flags;
  return miles_AIL_init_sample(sam, format);
}
int TRT_GUEST_ABI miles_AIL_set_sample_channel_levels12(void* sam,
                                                        const float* levels,
                                                        int n) {
  float l1 = (levels && n > 0) ? levels[0] : 1.0f;
  float l2 = (levels && n > 1) ? levels[1] : l1;
  float l3 = (levels && n > 2) ? levels[2] : 0.0f;
  float l4 = (levels && n > 3) ? levels[3] : 0.0f;
  return miles_AIL_set_sample_channel_levels(sam, l1, l2, l3, l4);
}
int TRT_GUEST_ABI miles_AIL_sample_buffer_info20(void* sam, void* p_pos,
                                                 void* p_len, void* p_max_len,
                                                 void* p_pool_len) {
  return miles_AIL_sample_buffer_info(sam, p_pos, p_len, p_max_len, p_pool_len,
                                      nullptr);
}
void* TRT_GUEST_ABI miles_AIL_mem_alloc_lock_info(size_t bytes, void* p1, void* p2) {
  (void)p1; (void)p2;
  return calloc(1, bytes ? bytes : 64u);
}
void TRT_GUEST_ABI miles_AIL_mem_free_lock(void* ptr) {
  free(ptr);
}

// AIL_service is the guest's manual pump: samples whose playback time has
// run past their (finite) length complete here -- status done, voice
// inactive, EOS/EOB delivered. Returns how many samples completed. An
// infinitely looping sample never completes, which is the point of it.
int TRT_GUEST_ABI miles_AIL_service(void) {
  struct done_cb { void* sam; void* eob; void* eos; };
  std::vector<done_cb> done;
  {
    std::lock_guard<std::mutex> lk(g_miles_mu);
    for (auto* h : g_miles_handles) {
      if (!h->active || !h->started_ns || h->loop_count == 0) continue;
      const unsigned total_ms = miles_total_ms_locked(h);
      if (!total_ms) continue;
      const unsigned long long elapsed_ms =
          (miles_now_ns() - h->started_ns) / 1000000ull;
      const unsigned long long want_ms =
          static_cast<unsigned long long>(total_ms) *
          static_cast<unsigned long long>(h->loop_count > 0 ? h->loop_count : 1);
      // Base position counts toward completion too.
      const unsigned fb = miles_frame_bytes(h);
      const unsigned long long base_ms =
          (fb && h->rate) ? (static_cast<unsigned long long>(h->position_bytes) /
                             fb * 1000ull / h->rate)
                          : 0;
      if (base_ms + elapsed_ms < want_ms) continue;
      h->active = false;
      h->started_ns = 0;
      h->status = SMP_DONE;
      h->position_bytes = miles_total_bytes_locked(h);
      done_cb d{h, nullptr, nullptr};
      if (!h->in_eob && h->eob_cb) { h->in_eob = 1; d.eob = h->eob_cb; }
      if (!h->in_eos && h->eos_cb) { h->in_eos = 1; d.eos = h->eos_cb; }
      done.push_back(d);
    }
  }
  for (auto& d : done) {
    if (d.eob) trt_call_guest(d.eob, (u64)(uintptr_t)d.sam, 0, 0, 0);
    if (d.eos) trt_call_guest(d.eos, (u64)(uintptr_t)d.sam, 0, 0, 0);
    std::lock_guard<std::mutex> lk(g_miles_mu);
    if (auto* h = find_handle_locked(d.sam)) { h->in_eob = 0; h->in_eos = 0; }
  }
  return static_cast<int>(done.size());
}

// There is no 3D provider behind this bridge (no positional mixer, no
// provider DLLs). Returning a token used to tell the title its 3D path came
// up and then every 3D call bound to nothing; named-fail lets it fall back
// to 2D samples, which are real.
void* TRT_GUEST_ABI miles_AIL_3D_provider_open(void* dig, const char* name) {
  (void)dig;
  {
    std::lock_guard<std::mutex> lk(g_miles_mu);
    miles_set_error_locked("AIL_3D_provider_open: no 3D provider in this bridge");
  }
  char line[192];
  snprintf(line, sizeof(line),
           "miles: AIL_3D_provider_open(%s) -> NULL (named fail, no 3D provider)",
           name ? name : "(null)");
  log_line(line);
  return nullptr;
}

int TRT_GUEST_ABI miles_AIL_3D_provider_close(void* prov) {
  (void)prov;
  return MILES_SUCCESS;
}


// ---- core-sample completion (S1) -------------------------------------------
// Type/address/position/loop-block, the volume/pan/rate/loop getters, the
// SOB/EOS callbacks, ms position, active count and digital master volume.
// Every one reads or writes the per-handle state above; none is a constant.

int TRT_GUEST_ABI miles_AIL_set_sample_type(void* sam, int format, unsigned flags) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  h->format = static_cast<unsigned>(format);
  h->type_flags = flags;
  h->channels = miles_channels_for(h->format);
  // Data already addressed is re-read in the new format.
  if (h->address_ptr && h->address_len)
    miles_ingest_locked(h, h->address_ptr, h->address_len);
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_address(void* sam, const void* start,
                                               unsigned len) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  h->address_ptr = start;
  h->address_len = len;
  h->position_bytes = 0;
  h->started_ns = 0;
  h->active = false;
  h->status = SMP_STOPPED;
  if (start && len) miles_ingest_locked(h, start, len);
  else h->pcm.clear();
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_position(void* sam, unsigned pos) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  const unsigned total = miles_total_bytes_locked(h);
  h->position_bytes = (total && pos > total) ? total : pos;
  if (h->active) h->started_ns = miles_now_ns();  // advance from the seek
  return MILES_SUCCESS;
}

unsigned TRT_GUEST_ABI miles_AIL_sample_position(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  return h ? miles_position_locked(h) : 0;
}

int TRT_GUEST_ABI miles_AIL_sample_volume(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  return h ? static_cast<int>(h->volume * 127.0f + 0.5f) : 0;
}

int TRT_GUEST_ABI miles_AIL_sample_pan(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  return h ? static_cast<int>(h->pan * 127.0f + 0.5f) : 64;
}

int TRT_GUEST_ABI miles_AIL_sample_playback_rate(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  return h ? static_cast<int>(h->rate) : 0;
}

int TRT_GUEST_ABI miles_AIL_sample_loop_count(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  return h ? h->loop_count : 0;
}

int TRT_GUEST_ABI miles_AIL_sample_volume_pan(void* sam, float* vol, float* pan) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  if (vol) *vol = h->volume;
  if (pan) *pan = h->pan;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_volume_level(void* sam, float vol) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  h->volume = std::clamp(vol, 0.0f, 1.0f);
  return MILES_SUCCESS;
}

float TRT_GUEST_ABI miles_AIL_sample_volume_level(void* sam) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  return h ? h->volume : 0.0f;
}

int TRT_GUEST_ABI miles_AIL_sample_channel_levels(void* sam, float* levels, int n) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h || !levels || n <= 0) return 0;
  for (int i = 0; i < n; ++i) levels[i] = h->channel_levels[i < 4 ? i : 3];
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_loop_block(void* sam, int loop_start,
                                                  int loop_end) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  if (loop_start < 0 || loop_end <= loop_start) {
    h->loop_start = 0;
    h->loop_end = 0;  // an empty block clears the loop region
    return MILES_SUCCESS;
  }
  h->loop_start = loop_start;
  h->loop_end = loop_end;
  return MILES_SUCCESS;
}

// Miles returns the previously registered callback from these two.
void* TRT_GUEST_ABI miles_AIL_register_SOB_callback(void* sam, void* cb) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return nullptr;
  void* prev = h->sob_cb;
  h->sob_cb = cb;
  return prev;
}

void* TRT_GUEST_ABI miles_AIL_register_EOS_callback(void* sam, void* cb) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return nullptr;
  void* prev = h->eos_cb;
  h->eos_cb = cb;
  return prev;
}

int TRT_GUEST_ABI miles_AIL_sample_ms_position(void* sam, int* total_ms,
                                               int* current_ms) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  const unsigned fb = miles_frame_bytes(h);
  if (total_ms) *total_ms = static_cast<int>(miles_total_ms_locked(h));
  if (current_ms) {
    unsigned cur = 0;
    if (fb && h->rate)
      cur = static_cast<unsigned>(
          static_cast<unsigned long long>(miles_position_locked(h)) / fb *
          1000ull / h->rate);
    *current_ms = static_cast<int>(cur);
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_sample_ms_position(void* sam, int ms) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  auto* h = find_handle_locked(sam);
  if (!h) return 0;
  if (ms < 0) ms = 0;
  const unsigned long long frames =
      static_cast<unsigned long long>(ms) * h->rate / 1000ull;
  unsigned pos = static_cast<unsigned>(frames * miles_frame_bytes(h));
  const unsigned total = miles_total_bytes_locked(h);
  if (total && pos > total) pos = total;
  h->position_bytes = pos;
  if (h->active) h->started_ns = miles_now_ns();
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_active_sample_count(void* dig) {
  (void)dig;
  std::lock_guard<std::mutex> lk(g_miles_mu);
  int n = 0;
  for (auto* h : g_miles_handles)
    if (h->active && !h->is_stream) ++n;
  return n;
}

int TRT_GUEST_ABI miles_AIL_set_digital_master_volume(void* dig, int vol) {
  (void)dig;
  std::lock_guard<std::mutex> lk(g_miles_mu);
  g_miles_master_volume = std::clamp(vol, 0, 127);
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_digital_master_volume(void* dig) {
  (void)dig;
  std::lock_guard<std::mutex> lk(g_miles_mu);
  return g_miles_master_volume;
}

// AIL_lock/AIL_unlock: the guest's critical section around AIL calls. A real
// recursive mutex, depth-tracked per thread so a stray unlock cannot release
// another thread's lock.
int TRT_GUEST_ABI miles_AIL_lock(void) {
  if (g_miles_lock_depth == 0) g_miles_guest_mu.lock();
  ++g_miles_lock_depth;
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_unlock(void) {
  if (g_miles_lock_depth > 0 && --g_miles_lock_depth == 0)
    g_miles_guest_mu.unlock();
  return MILES_SUCCESS;
}

void* TRT_GUEST_ABI miles_AIL_open_stream(void* dig, const char* filename, int stream_flags) {
  (void)dig; (void)stream_flags;
  auto* h = alloc_handle(true);
  std::vector<u8> raw;
  if (load_file_bytes(filename, &raw) && !raw.empty()) {
    std::lock_guard<std::mutex> lk(g_miles_mu);
    decode_into_handle_locked(h, raw.data(), raw.size(), filename);
  }
  return h;
}

int TRT_GUEST_ABI miles_AIL_close_stream(void* stream) {
  return miles_AIL_free_sample_handle(stream);
}

int TRT_GUEST_ABI miles_AIL_start_stream(void* stream) {
  return miles_AIL_start_sample(stream);
}

int TRT_GUEST_ABI miles_AIL_stop_stream(void* stream) {
  return miles_AIL_stop_sample(stream);
}

int TRT_GUEST_ABI miles_AIL_pause_stream(void* stream, int pause) {
  std::lock_guard<std::mutex> lk(g_miles_mu);
  if (auto* h = find_handle_locked(stream)) {
    h->status = pause ? SMP_STOPPED : SMP_DONE;
  }
  return MILES_SUCCESS;
}

int TRT_GUEST_ABI miles_AIL_set_stream_volume(void* stream, int vol) {
  return miles_AIL_set_sample_volume(stream, vol);
}

int TRT_GUEST_ABI miles_AIL_set_stream_volume_pan(void* stream, float vol, float pan) {
  return miles_AIL_set_sample_volume_pan(stream, vol, pan);
}

int TRT_GUEST_ABI miles_AIL_set_stream_loop_count(void* stream, int count) {
  return miles_AIL_set_sample_loop_count(stream, count);
}

int TRT_GUEST_ABI miles_AIL_stream_status(void* stream) {
  return miles_AIL_sample_status(stream);
}

}  // extern "C"

extern "C" int trt_bridge_register_miles(void) {
  static const trt_named_fn k_fns[] = {
      {"AIL_startup", (void*)&miles_AIL_startup},
      {"AIL_shutdown", (void*)&miles_AIL_shutdown},
      {"AIL_last_error", (void*)&miles_AIL_last_error},
      {"AIL_allocate_sample_handle", (void*)&miles_AIL_allocate_sample_handle},
      {"AIL_free_sample_handle", (void*)&miles_AIL_free_sample_handle},
      {"AIL_release_sample_handle", (void*)&miles_AIL_free_sample_handle},
      {"AIL_open_digital_driver", (void*)&miles_AIL_open_digital_driver},
      {"AIL_close_digital_driver", (void*)&miles_AIL_close_digital_driver},
      {"AIL_set_sample_volume", (void*)&miles_AIL_set_sample_volume},
      {"AIL_set_sample_volume_pan", (void*)&miles_AIL_set_sample_volume_pan},
      {"AIL_set_sample_pan", (void*)&miles_AIL_set_sample_pan},
      {"AIL_set_sample_loop_count", (void*)&miles_AIL_set_sample_loop_count},
      {"AIL_set_sample_file", (void*)&miles_AIL_set_sample_file},
      {"AIL_start_sample", (void*)&miles_AIL_start_sample},
      {"AIL_stop_sample", (void*)&miles_AIL_stop_sample},
      {"AIL_end_sample", (void*)&miles_AIL_end_sample},
      {"AIL_sample_status", (void*)&miles_AIL_sample_status},
      {"AIL_load_sample_buffer", (void*)&miles_AIL_load_sample_buffer},
      {"AIL_service", (void*)&miles_AIL_service},
      {"AIL_3D_provider_open", (void*)&miles_AIL_3D_provider_open},
      {"AIL_3D_provider_close", (void*)&miles_AIL_3D_provider_close},
      {"AIL_open_stream", (void*)&miles_AIL_open_stream},
      {"AIL_close_stream", (void*)&miles_AIL_close_stream},
      {"AIL_start_stream", (void*)&miles_AIL_start_stream},
      {"AIL_stop_stream", (void*)&miles_AIL_stop_stream},
      {"AIL_pause_stream", (void*)&miles_AIL_pause_stream},
      {"AIL_set_stream_volume", (void*)&miles_AIL_set_stream_volume},
      {"AIL_set_stream_volume_pan", (void*)&miles_AIL_set_stream_volume_pan},
      {"AIL_set_stream_loop_count", (void*)&miles_AIL_set_stream_loop_count},
      {"AIL_stream_status", (void*)&miles_AIL_stream_status},
      {"AIL_digital_latency", (void*)&miles_AIL_digital_latency},
      {"AIL_init_sample", (void*)&miles_AIL_init_sample},
      {"AIL_resume_sample", (void*)&miles_AIL_resume_sample},
      {"AIL_register_EOB_callback", (void*)&miles_AIL_register_EOB_callback},
      {"AIL_sample_buffer_available", (void*)&miles_AIL_sample_buffer_available},
      {"AIL_sample_buffer_ready", (void*)&miles_AIL_sample_buffer_available},
      {"AIL_sample_buffer_info", (void*)&miles_AIL_sample_buffer_info},
      {"AIL_sample_user_data", (void*)&miles_AIL_sample_user_data},
      {"AIL_set_sample_user_data", (void*)&miles_AIL_set_sample_user_data},
      {"AIL_set_sample_buffer_count", (void*)&miles_AIL_set_sample_buffer_count},
      {"AIL_set_sample_channel_levels", (void*)&miles_AIL_set_sample_channel_levels},
      {"AIL_set_sample_playback_rate", (void*)&miles_AIL_set_sample_playback_rate},
      {"AIL_minimum_sample_buffer_size", (void*)&miles_AIL_minimum_sample_buffer_size},
      {"AIL_mem_alloc_lock", (void*)&miles_AIL_mem_alloc_lock},
      {"AIL_mem_alloc_lock_info", (void*)&miles_AIL_mem_alloc_lock_info},
      {"AIL_mem_free_lock", (void*)&miles_AIL_mem_free_lock},
      {"AIL_set_error", (void*)&miles_AIL_set_error},
      {"AIL_set_sample_type", (void*)&miles_AIL_set_sample_type},
      {"AIL_set_sample_address", (void*)&miles_AIL_set_sample_address},
      {"AIL_set_sample_position", (void*)&miles_AIL_set_sample_position},
      {"AIL_sample_position", (void*)&miles_AIL_sample_position},
      {"AIL_sample_volume", (void*)&miles_AIL_sample_volume},
      {"AIL_sample_pan", (void*)&miles_AIL_sample_pan},
      {"AIL_sample_playback_rate", (void*)&miles_AIL_sample_playback_rate},
      {"AIL_sample_loop_count", (void*)&miles_AIL_sample_loop_count},
      {"AIL_sample_volume_pan", (void*)&miles_AIL_sample_volume_pan},
      {"AIL_set_sample_volume_level", (void*)&miles_AIL_set_sample_volume_level},
      {"AIL_sample_volume_level", (void*)&miles_AIL_sample_volume_level},
      {"AIL_sample_channel_levels", (void*)&miles_AIL_sample_channel_levels},
      {"AIL_set_sample_loop_block", (void*)&miles_AIL_set_sample_loop_block},
      {"AIL_register_SOB_callback", (void*)&miles_AIL_register_SOB_callback},
      {"AIL_register_EOS_callback", (void*)&miles_AIL_register_EOS_callback},
      {"AIL_sample_ms_position", (void*)&miles_AIL_sample_ms_position},
      {"AIL_set_sample_ms_position", (void*)&miles_AIL_set_sample_ms_position},
      {"AIL_active_sample_count", (void*)&miles_AIL_active_sample_count},
      {"AIL_set_digital_master_volume", (void*)&miles_AIL_set_digital_master_volume},
      {"AIL_digital_master_volume", (void*)&miles_AIL_digital_master_volume},
      {"AIL_lock", (void*)&miles_AIL_lock},
      {"AIL_unlock", (void*)&miles_AIL_unlock},
      // stdcall @n names for 32-bit imports. Symbol lookup is exact +
      // case-insensitive only (module_table.cpp find_symbol_ci): there
      // is NO stdcall-decorated normalization, so a PE32 title importing
      // _AIL_start_sample@4 binds only because the decorated spelling
      // is registered here. Every name above gets its decorated twin.
      {"_AIL_startup@0", (void*)&miles_AIL_startup},
      {"_AIL_shutdown@0", (void*)&miles_AIL_shutdown},
      {"_AIL_last_error@0", (void*)&miles_AIL_last_error},
      {"_AIL_set_error@4", (void*)&miles_AIL_set_error},
      {"_AIL_allocate_sample_handle@4", (void*)&miles_AIL_allocate_sample_handle},
      {"_AIL_free_sample_handle@4", (void*)&miles_AIL_free_sample_handle},
      {"_AIL_release_sample_handle@4", (void*)&miles_AIL_free_sample_handle},
      {"_AIL_open_digital_driver@16", (void*)&miles_AIL_open_digital_driver},
      {"_AIL_close_digital_driver@4", (void*)&miles_AIL_close_digital_driver},
      {"_AIL_set_sample_volume@8", (void*)&miles_AIL_set_sample_volume},
      {"_AIL_set_sample_volume_pan@12", (void*)&miles_AIL_set_sample_volume_pan},
      {"_AIL_set_sample_pan@8", (void*)&miles_AIL_set_sample_pan},
      {"_AIL_set_sample_loop_count@8", (void*)&miles_AIL_set_sample_loop_count},
      {"_AIL_set_sample_file@12", (void*)&miles_AIL_set_sample_file},
      {"_AIL_start_sample@4", (void*)&miles_AIL_start_sample},
      {"_AIL_stop_sample@4", (void*)&miles_AIL_stop_sample},
      {"_AIL_end_sample@4", (void*)&miles_AIL_end_sample},
      {"_AIL_sample_status@4", (void*)&miles_AIL_sample_status},
      {"_AIL_load_sample_buffer@16", (void*)&miles_AIL_load_sample_buffer},
      {"_AIL_service@0", (void*)&miles_AIL_service},
      {"_AIL_3D_provider_open@8", (void*)&miles_AIL_3D_provider_open},
      {"_AIL_3D_provider_close@4", (void*)&miles_AIL_3D_provider_close},
      {"_AIL_open_stream@12", (void*)&miles_AIL_open_stream},
      {"_AIL_close_stream@4", (void*)&miles_AIL_close_stream},
      {"_AIL_start_stream@4", (void*)&miles_AIL_start_stream},
      {"_AIL_stop_stream@4", (void*)&miles_AIL_stop_stream},
      {"_AIL_pause_stream@8", (void*)&miles_AIL_pause_stream},
      {"_AIL_set_stream_volume@8", (void*)&miles_AIL_set_stream_volume},
      {"_AIL_set_stream_volume_pan@12", (void*)&miles_AIL_set_stream_volume_pan},
      {"_AIL_set_stream_loop_count@8", (void*)&miles_AIL_set_stream_loop_count},
      {"_AIL_stream_status@4", (void*)&miles_AIL_stream_status},
      {"_AIL_digital_latency@4", (void*)&miles_AIL_digital_latency},
      {"_AIL_init_sample@8", (void*)&miles_AIL_init_sample},
      {"_AIL_init_sample@12", (void*)&miles_AIL_init_sample12},
      {"_AIL_resume_sample@4", (void*)&miles_AIL_resume_sample},
      {"_AIL_register_EOB_callback@8", (void*)&miles_AIL_register_EOB_callback},
      {"_AIL_sample_buffer_available@4", (void*)&miles_AIL_sample_buffer_available},
      {"_AIL_sample_buffer_ready@4", (void*)&miles_AIL_sample_buffer_available},
      {"_AIL_sample_buffer_info@20", (void*)&miles_AIL_sample_buffer_info20},
      {"_AIL_sample_buffer_info@24", (void*)&miles_AIL_sample_buffer_info},
      {"_AIL_sample_user_data@8", (void*)&miles_AIL_sample_user_data},
      {"_AIL_set_sample_user_data@12", (void*)&miles_AIL_set_sample_user_data},
      {"_AIL_set_sample_buffer_count@8", (void*)&miles_AIL_set_sample_buffer_count},
      {"_AIL_set_sample_channel_levels@12", (void*)&miles_AIL_set_sample_channel_levels12},
      {"_AIL_set_sample_channel_levels@20", (void*)&miles_AIL_set_sample_channel_levels},
      {"_AIL_set_sample_playback_rate@8", (void*)&miles_AIL_set_sample_playback_rate},
      {"_AIL_minimum_sample_buffer_size@12", (void*)&miles_AIL_minimum_sample_buffer_size},
      {"_AIL_mem_alloc_lock@4", (void*)&miles_AIL_mem_alloc_lock},
      {"_AIL_mem_alloc_lock_info@12", (void*)&miles_AIL_mem_alloc_lock_info},
      {"_AIL_mem_free_lock@4", (void*)&miles_AIL_mem_free_lock},
      {"_AIL_set_sample_type@12", (void*)&miles_AIL_set_sample_type},
      {"_AIL_set_sample_address@12", (void*)&miles_AIL_set_sample_address},
      {"_AIL_set_sample_position@8", (void*)&miles_AIL_set_sample_position},
      {"_AIL_sample_position@4", (void*)&miles_AIL_sample_position},
      {"_AIL_sample_volume@4", (void*)&miles_AIL_sample_volume},
      {"_AIL_sample_pan@4", (void*)&miles_AIL_sample_pan},
      {"_AIL_sample_playback_rate@4", (void*)&miles_AIL_sample_playback_rate},
      {"_AIL_sample_loop_count@4", (void*)&miles_AIL_sample_loop_count},
      {"_AIL_sample_volume_pan@12", (void*)&miles_AIL_sample_volume_pan},
      {"_AIL_set_sample_volume_level@8", (void*)&miles_AIL_set_sample_volume_level},
      {"_AIL_sample_volume_level@4", (void*)&miles_AIL_sample_volume_level},
      {"_AIL_sample_channel_levels@12", (void*)&miles_AIL_sample_channel_levels},
      {"_AIL_set_sample_loop_block@12", (void*)&miles_AIL_set_sample_loop_block},
      {"_AIL_register_SOB_callback@8", (void*)&miles_AIL_register_SOB_callback},
      {"_AIL_register_EOS_callback@8", (void*)&miles_AIL_register_EOS_callback},
      {"_AIL_sample_ms_position@12", (void*)&miles_AIL_sample_ms_position},
      {"_AIL_set_sample_ms_position@8", (void*)&miles_AIL_set_sample_ms_position},
      {"_AIL_active_sample_count@4", (void*)&miles_AIL_active_sample_count},
      {"_AIL_set_digital_master_volume@8", (void*)&miles_AIL_set_digital_master_volume},
      {"_AIL_digital_master_volume@4", (void*)&miles_AIL_digital_master_volume},
      {"_AIL_lock@0", (void*)&miles_AIL_lock},
      {"_AIL_unlock@0", (void*)&miles_AIL_unlock},
  };
  trt_module_register("mss32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("miles.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  // 64-bit Miles (mss64.dll): unmangled exports with Win64 MSS7+/Bink2 ABIs
  // (5-arg AIL_sample_buffer_info without trailing buffer pointer, 3-arg
  // AIL_set_sample_channel_levels taking (levels*, count), 3-arg init,
  // and pointer-width UINTa user_data).
  static const trt_named_fn k_mss64_fns[] = {
      {"AIL_startup", (void*)&miles_AIL_startup},
      {"AIL_shutdown", (void*)&miles_AIL_shutdown},
      {"AIL_last_error", (void*)&miles_AIL_last_error},
      {"AIL_allocate_sample_handle", (void*)&miles_AIL_allocate_sample_handle},
      {"AIL_free_sample_handle", (void*)&miles_AIL_free_sample_handle},
      {"AIL_release_sample_handle", (void*)&miles_AIL_free_sample_handle},
      {"AIL_open_digital_driver", (void*)&miles_AIL_open_digital_driver},
      {"AIL_close_digital_driver", (void*)&miles_AIL_close_digital_driver},
      {"AIL_set_sample_volume", (void*)&miles_AIL_set_sample_volume},
      {"AIL_set_sample_volume_pan", (void*)&miles_AIL_set_sample_volume_pan},
      {"AIL_set_sample_pan", (void*)&miles_AIL_set_sample_pan},
      {"AIL_set_sample_loop_count", (void*)&miles_AIL_set_sample_loop_count},
      {"AIL_set_sample_file", (void*)&miles_AIL_set_sample_file},
      {"AIL_load_sample_buffer", (void*)&miles_AIL_load_sample_buffer},
      {"AIL_start_sample", (void*)&miles_AIL_start_sample},
      {"AIL_stop_sample", (void*)&miles_AIL_stop_sample},
      {"AIL_end_sample", (void*)&miles_AIL_end_sample},
      {"AIL_sample_status", (void*)&miles_AIL_sample_status},
      {"AIL_service", (void*)&miles_AIL_service},
      {"AIL_3D_provider_open", (void*)&miles_AIL_3D_provider_open},
      {"AIL_3D_provider_close", (void*)&miles_AIL_3D_provider_close},
      {"AIL_open_stream", (void*)&miles_AIL_open_stream},
      {"AIL_close_stream", (void*)&miles_AIL_close_stream},
      {"AIL_start_stream", (void*)&miles_AIL_start_stream},
      {"AIL_stop_stream", (void*)&miles_AIL_stop_stream},
      {"AIL_pause_stream", (void*)&miles_AIL_pause_stream},
      {"AIL_set_stream_volume", (void*)&miles_AIL_set_stream_volume},
      {"AIL_set_stream_volume_pan", (void*)&miles_AIL_set_stream_volume_pan},
      {"AIL_set_stream_loop_count", (void*)&miles_AIL_set_stream_loop_count},
      {"AIL_stream_status", (void*)&miles_AIL_stream_status},
      {"AIL_digital_latency", (void*)&miles_AIL_digital_latency},
      {"AIL_init_sample", (void*)&miles_AIL_init_sample12},
      {"AIL_resume_sample", (void*)&miles_AIL_resume_sample},
      {"AIL_register_EOB_callback", (void*)&miles_AIL_register_EOB_callback},
      {"AIL_sample_buffer_available", (void*)&miles_AIL_sample_buffer_available},
      {"AIL_sample_buffer_ready", (void*)&miles_AIL_sample_buffer_available},
      {"AIL_sample_buffer_info", (void*)&miles_AIL_sample_buffer_info20},
      {"AIL_sample_user_data", (void*)&miles_AIL_sample_user_data64},
      {"AIL_set_sample_user_data", (void*)&miles_AIL_set_sample_user_data64},
      {"AIL_set_sample_buffer_count", (void*)&miles_AIL_set_sample_buffer_count},
      {"AIL_set_sample_channel_levels", (void*)&miles_AIL_set_sample_channel_levels12},
      {"AIL_set_sample_playback_rate", (void*)&miles_AIL_set_sample_playback_rate},
      {"AIL_minimum_sample_buffer_size", (void*)&miles_AIL_minimum_sample_buffer_size},
      {"AIL_mem_alloc_lock", (void*)&miles_AIL_mem_alloc_lock},
      {"AIL_mem_alloc_lock_info", (void*)&miles_AIL_mem_alloc_lock_info},
      {"AIL_mem_free_lock", (void*)&miles_AIL_mem_free_lock},
      {"AIL_set_error", (void*)&miles_AIL_set_error},
      {"AIL_set_sample_type", (void*)&miles_AIL_set_sample_type},
      {"AIL_set_sample_address", (void*)&miles_AIL_set_sample_address},
      {"AIL_set_sample_position", (void*)&miles_AIL_set_sample_position},
      {"AIL_sample_position", (void*)&miles_AIL_sample_position},
      {"AIL_sample_volume", (void*)&miles_AIL_sample_volume},
      {"AIL_sample_pan", (void*)&miles_AIL_sample_pan},
      {"AIL_sample_playback_rate", (void*)&miles_AIL_sample_playback_rate},
      {"AIL_sample_loop_count", (void*)&miles_AIL_sample_loop_count},
      {"AIL_sample_volume_pan", (void*)&miles_AIL_sample_volume_pan},
      {"AIL_set_sample_volume_level", (void*)&miles_AIL_set_sample_volume_level},
      {"AIL_sample_volume_level", (void*)&miles_AIL_sample_volume_level},
      {"AIL_sample_channel_levels", (void*)&miles_AIL_sample_channel_levels},
      {"AIL_set_sample_loop_block", (void*)&miles_AIL_set_sample_loop_block},
      {"AIL_register_SOB_callback", (void*)&miles_AIL_register_SOB_callback},
      {"AIL_register_EOS_callback", (void*)&miles_AIL_register_EOS_callback},
      {"AIL_sample_ms_position", (void*)&miles_AIL_sample_ms_position},
      {"AIL_set_sample_ms_position", (void*)&miles_AIL_set_sample_ms_position},
      {"AIL_active_sample_count", (void*)&miles_AIL_active_sample_count},
      {"AIL_set_digital_master_volume", (void*)&miles_AIL_set_digital_master_volume},
      {"AIL_digital_master_volume", (void*)&miles_AIL_digital_master_volume},
      {"AIL_lock", (void*)&miles_AIL_lock},
      {"AIL_unlock", (void*)&miles_AIL_unlock},
  };
  trt_module_register("mss64.dll", TRT_ROUTE_BUILTIN, k_mss64_fns,
                      (int)(sizeof(k_mss64_fns) / sizeof(k_mss64_fns[0])));
  return 0;
}
