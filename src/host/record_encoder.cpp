// tiramisu/src/host/record_encoder.cpp
// Slice 1 of issue #16: capture the presented frame, encode it with the Media
// Foundation H.264 MFT on the GPU, mux fMP4 and fan the fragments out to the
// HTTP stream clients.
//
// Threading:
//   Present thread  : CopyResource backbuffer -> ring slot, GPU NV12 convert,
//                     queue the slot. Never waits for the encoder or the net.
//   Encoder thread  : ProcessInput/ProcessOutput on the MFT, build fMP4
//                     fragments, broadcast to subscribers.
//   HTTP threads    : drain each subscriber's queue (record_core).
//
// The immediate D3D11 context is shared with the guest. All capture work is
// queued on it from the presenting thread; the encoder thread only touches the
// MFT, which reaches the GPU through the DXGI device manager (MF serializes its
// own calls there). Nothing in the capture path reads back to the CPU.
#include "record_encoder.h"

#include "record_core.h"
#include "record_fmp4.h"
#include "settings.h"
#include "host_log.h"
#include "swapchain.h"
#include "../trt/bridge_d3d.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <codecapi.h>
#include <d3d11_1.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

namespace longan {
namespace {

constexpr int kRingSlots = 3;
constexpr uint32_t kNominalFps = 60;   // MFT nominal rate when record_fps = 0
constexpr uint64_t kOneSecond100ns = 10000000ull;
constexpr uint32_t kGopFrames = 60;    // keyframe every ~1 s at 60 fps

// --- audio (slice 2) --------------------------------------------------------
constexpr uint32_t kAudioRate = 48000;        // mixer output rate (Hz)
constexpr uint32_t kAudioChannels = 2;        // mixer output is stereo
constexpr uint32_t kAudioFrameSamples = 1024;  // one AAC frame
constexpr uint32_t kAudioBitrateBps = 128000;   // AAC LC, stereo
constexpr size_t kMaxAudioChunks = 240;    // 2.4 s of 10 ms mixer chunks
constexpr size_t kMaxPendingAudio = 128;   // ~2.7 s of AAC frames pre-base

// Hot-path flag: false means the Present hook does nothing but this load.
std::atomic<bool> g_live{false};
// Serializes capture against teardown (taken only while recording is on).
std::mutex g_capture_mu;
// Serializes start/stop from the HTTP layer.
std::mutex g_start_mu;

uint64_t now_100ns() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count() /
      100);
}

void log_msg(const std::string& text) { log_line(("record: " + text).c_str()); }

void log_hr(const char* what, HRESULT hr) {
  char buf[192];
  snprintf(buf, sizeof(buf), "record: %s failed (hr=0x%08lx)", what,
           static_cast<unsigned long>(hr));
  log_line(buf);
}

bool throttle_log(std::atomic<long long>* last_ms, long long interval_ms) {
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  const long long prev = last_ms->load();
  if (prev && now - prev < interval_ms) return false;
  last_ms->store(now);
  return true;
}

std::atomic<long long> g_drop_log_ms{0};
std::atomic<long long> g_stats_log_ms{0};

struct slot_textures {
  winrt::com_ptr<ID3D11Texture2D> rgb;   // backbuffer copy (same format)
  winrt::com_ptr<ID3D11Texture2D> nv12;  // encoder input (NV12)
  winrt::com_ptr<ID3D11VideoProcessorInputView> in_view;
  winrt::com_ptr<ID3D11VideoProcessorOutputView> out_view;
};

struct encoder_state {
  winrt::com_ptr<ID3D11Device> device;
  winrt::com_ptr<ID3D11DeviceContext> ctx;
  winrt::com_ptr<IDXGISwapChain> swap;
  winrt::com_ptr<ID3D11VideoDevice> video_device;
  winrt::com_ptr<ID3D11VideoContext> video_ctx;
  winrt::com_ptr<ID3D11VideoProcessorEnumerator> vp_enum;
  winrt::com_ptr<ID3D11VideoProcessor> vp;
  slot_textures slots[kRingSlots];

  uint32_t src_w = 0, src_h = 0;
  DXGI_FORMAT src_fmt = DXGI_FORMAT_UNKNOWN;
  uint32_t enc_w = 0, enc_h = 0;
  bool nv12_input = true;
  uint32_t fps = kNominalFps;
  uint32_t bitrate_bps = 12000000;

  winrt::com_ptr<IMFTransform> mft;
  winrt::com_ptr<IMFDXGIDeviceManager> dev_mgr;
  UINT dev_mgr_token = 0;
  bool mf_started = false;

  fmp4_writer muxer;
  bool init_sent = false;

  std::thread worker;
  std::mutex q_mu;
  std::condition_variable q_cv;
  std::deque<int> ready;        // captured slots waiting for the encoder
  std::deque<uint64_t> ready_ts;  // their present timestamps, 100 ns units
  bool stopping = false;
  bool failed = false;

  // Encoded-sample timing. Duration is only known when the next sample shows
  // up, so one sample is always held back.
  bool have_pending = false;
  std::vector<uint8_t> pending_sample;
  uint64_t pending_ts = 0;
  bool pending_key = false;
  uint64_t last_duration = kOneSecond100ns / kNominalFps;
  uint64_t first_ts = 0;
  bool base_set = false;
  uint64_t capture_ts = 0;   // last captured frame (record_fps pacing)
  uint64_t last_stats_100ns = 0;

  // --- audio (slice 2) ------------------------------------------------------
  winrt::com_ptr<IMFTransform> aac_mft;
  bool audio_enabled = false;  // settings record_audio, AAC encoder is up
  bool audio_failed = false;   // AAC setup or encode failed: video-only
  // PCM chunks from the mixer thread + their 100 ns timestamps. Guarded by
  // q_mu (shared with the video ready queue); the worker wakes on either.
  std::deque<std::vector<int16_t>> audio_in;
  std::deque<uint64_t> audio_in_ts;
  // Encoded AAC frames waiting for the video time base (first_ts). The muxer
  // needs the base to compute audio decode times, so frames encoded before
  // the first video sample are held here, not dropped.
  std::vector<std::vector<uint8_t>> pending_audio;
  std::vector<uint64_t> pending_audio_ts;  // absolute 100 ns timestamps
  // Fallback timing when the AAC MFT does not stamp its output samples: the
  // steady-clock time of the first fed chunk, plus one AAC frame per emitted
  // frame. Computed from the frame count, never accumulated, so it cannot
  // drift.
  uint64_t audio_first_ts = 0;
  bool audio_first_ts_set = false;
  uint64_t audio_frames_out = 0;
};

std::unique_ptr<encoder_state> g_state;

void publish_stats() {
  const record_stats s = record_shared().stats();
  trt_record_stats out{};
  out.active = s.active ? 1u : 0u;
  out.fps = static_cast<u32>(s.fps + 0.5);
  out.bitrate_bps = s.bitrate_bps;
  out.frames_encoded = s.frames_encoded;
  out.bytes_sent = s.bytes_sent;
  snprintf(out.error, sizeof(out.error), "%s", s.error.c_str());
  out.audio_active = s.audio_active ? 1u : 0u;
  out.audio_bitrate_bps = s.audio_bitrate_bps;
  out.audio_frames_encoded = s.audio_frames_encoded;
  snprintf(out.audio_error, sizeof(out.audio_error), "%s",
           s.audio_error.c_str());
  trt_gpu_set_record_stats(&out);
}

// A recorder-side failure is logged, kept in record_error and broadcast to the
// clients as the end of the stream. The game keeps running untouched.
void fail_state(encoder_state& st, const char* what, HRESULT hr) {
  if (st.failed) return;
  st.failed = true;
  char buf[224];
  if (hr == E_FAIL) {
    snprintf(buf, sizeof(buf), "%s", what);
  } else {
    snprintf(buf, sizeof(buf), "%s (hr=0x%08lx)", what,
             static_cast<unsigned long>(hr));
  }
  log_msg(buf);
  record_shared().fail(buf);
  publish_stats();
}

// An audio-side failure is logged and kept in record_audio_error, but it
// never fails the stream: the video keeps going and the init segment simply
// has no audio track (or the audio track stops receiving samples). The game
// keeps running untouched, exactly as a video failure leaves it.
void fail_audio(encoder_state& st, const char* what, HRESULT hr) {
  if (st.audio_failed) return;
  st.audio_failed = true;
  char buf[224];
  if (hr == E_FAIL) {
    snprintf(buf, sizeof(buf), "audio: %s", what);
  } else {
    snprintf(buf, sizeof(buf), "audio: %s (hr=0x%08lx)", what,
             static_cast<unsigned long>(hr));
  }
  log_msg(buf);
  record_shared().set_audio_error(buf);
  publish_stats();
  // The AAC MFT is done; drop the queued audio so the mixer thread keeps
  // flowing and the worker stops waking for it.
  st.aac_mft = nullptr;
  {
    std::lock_guard<std::mutex> lock(st.q_mu);
    st.audio_in.clear();
    st.audio_in_ts.clear();
  }
  st.pending_audio.clear();
  st.pending_audio_ts.clear();
}

void release_targets(encoder_state& st) {
  for (auto& s : st.slots) {
    s.in_view = nullptr;
    s.out_view = nullptr;
    s.nv12 = nullptr;
    s.rgb = nullptr;
  }
  st.vp = nullptr;
  st.vp_enum = nullptr;
  st.src_w = st.src_h = 0;
  st.src_fmt = DXGI_FORMAT_UNKNOWN;
}

// Create the staging ring and the video processor for this backbuffer shape.
// Returns false when the console cannot do the conversion: the caller then
// fails the recorder instead of streaming wrong or empty video.
bool ensure_targets(encoder_state& st, const D3D11_TEXTURE2D_DESC& back) {
  if (st.src_w == back.Width && st.src_h == back.Height &&
      st.src_fmt == back.Format && st.slots[0].rgb)
    return true;
  release_targets(st);

  st.src_w = back.Width;
  st.src_h = back.Height;
  st.src_fmt = back.Format;
  if (!st.src_w || !st.src_h) return false;

  const host_settings cfg = settings_get();
  uint32_t want_w = cfg.record_width > 0 ? static_cast<uint32_t>(cfg.record_width)
                                         : st.src_w;
  uint32_t want_h = cfg.record_height > 0 ? static_cast<uint32_t>(cfg.record_height)
                                          : st.src_h;
  // H.264 needs even dimensions (4:2:0 chroma); round down, never up.
  want_w = (std::min)(want_w, st.src_w) & ~1u;
  want_h = (std::min)(want_h, st.src_h) & ~1u;
  if (want_w < 32 || want_h < 32) return false;
  st.enc_w = want_w;
  st.enc_h = want_h;
  st.fps = cfg.record_fps > 0 ? static_cast<uint32_t>(cfg.record_fps) : kNominalFps;
  st.bitrate_bps = static_cast<uint32_t>(cfg.record_bitrate_bps);

  // Video processor: BGRA/RGBA -> NV12 on the GPU.
  st.video_device = nullptr;
  st.video_ctx = nullptr;
  if (FAILED(st.device->QueryInterface(__uuidof(ID3D11VideoDevice),
                                       st.video_device.put_void())) ||
      FAILED(st.ctx->QueryInterface(__uuidof(ID3D11VideoContext),
                                    st.video_ctx.put_void()))) {
    log_msg("the console's D3D11 device has no video processor interface");
    return false;
  }

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
  content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  content.InputWidth = st.src_w;
  content.InputHeight = st.src_h;
  content.OutputWidth = st.enc_w;
  content.OutputHeight = st.enc_h;
  content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
  HRESULT hr = st.video_device->CreateVideoProcessorEnumerator(
      &content, st.vp_enum.put());
  if (FAILED(hr)) {
    log_hr("CreateVideoProcessorEnumerator", hr);
    return false;
  }
  UINT vp_flags = 0;
  if (FAILED(st.vp_enum->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &vp_flags)) ||
      !(vp_flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
    log_msg("the console's video processor cannot output NV12");
    return false;
  }
  hr = st.video_device->CreateVideoProcessor(st.vp_enum.get(), 0, st.vp.put());
  if (FAILED(hr)) {
    log_hr("CreateVideoProcessor", hr);
    return false;
  }

  D3D11_TEXTURE2D_DESC rgb_desc{};
  rgb_desc.Width = st.src_w;
  rgb_desc.Height = st.src_h;
  rgb_desc.MipLevels = 1;
  rgb_desc.ArraySize = 1;
  rgb_desc.Format = st.src_fmt;
  rgb_desc.SampleDesc.Count = 1;
  rgb_desc.Usage = D3D11_USAGE_DEFAULT;
  rgb_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

  D3D11_TEXTURE2D_DESC nv12_desc = rgb_desc;
  nv12_desc.Width = st.enc_w;
  nv12_desc.Height = st.enc_h;
  nv12_desc.Format = DXGI_FORMAT_NV12;

  for (int i = 0; i < kRingSlots; ++i) {
    slot_textures& s = st.slots[i];
    hr = st.device->CreateTexture2D(&rgb_desc, nullptr, s.rgb.put());
    if (FAILED(hr)) {
      log_hr("CreateTexture2D(capture)", hr);
      release_targets(st);
      return false;
    }
    if (st.nv12_input) {
      hr = st.device->CreateTexture2D(&nv12_desc, nullptr, s.nv12.put());
      if (FAILED(hr)) {
        log_hr("CreateTexture2D(NV12)", hr);
        release_targets(st);
        return false;
      }
      D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
      ivd.FourCC = 0;
      ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
      ivd.Texture2D.MipSlice = 0;
      ivd.Texture2D.ArraySlice = 0;
      hr = st.video_device->CreateVideoProcessorInputView(
          s.rgb.get(), st.vp_enum.get(), &ivd, s.in_view.put());
      if (FAILED(hr)) {
        log_hr("CreateVideoProcessorInputView", hr);
        release_targets(st);
        return false;
      }
      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
      ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      ovd.Texture2D.MipSlice = 0;
      hr = st.video_device->CreateVideoProcessorOutputView(
          s.nv12.get(), st.vp_enum.get(), &ovd, s.out_view.put());
      if (FAILED(hr)) {
        log_hr("CreateVideoProcessorOutputView", hr);
        release_targets(st);
        return false;
      }
    }
  }

  if (st.nv12_input) {
    // BT.709 limited range, the standard for H.264 HD; the frame is RGB full
    // range. Setting it explicitly keeps colours stable across titles instead
    // of inheriting whatever the driver guesses.
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
    in_cs.Usage = 0;
    in_cs.RGB_Range = 0;          // 0-255
    in_cs.Nominal_Range = 2;      // 0-255
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
    out_cs.Usage = 0;
    out_cs.YCbCr_Matrix = 1;      // BT.709
    out_cs.Nominal_Range = 1;     // 16-235
    st.video_ctx->VideoProcessorSetStreamColorSpace(st.vp.get(), 0, &in_cs);
    st.video_ctx->VideoProcessorSetOutputColorSpace(st.vp.get(), &out_cs);
    st.video_ctx->VideoProcessorSetStreamFrameFormat(
        st.vp.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  }

  char line[160];
  snprintf(line, sizeof(line), "capture ring ready: %ux%u fmt=%u -> %ux%u NV12",
           st.src_w, st.src_h, static_cast<unsigned>(st.src_fmt), st.enc_w,
           st.enc_h);
  log_msg(line);
  return true;
}

HRESULT blt_to_nv12(encoder_state& st, int slot) {
  slot_textures& s = st.slots[slot];
  if (!s.in_view || !s.out_view) return E_FAIL;
  D3D11_VIDEO_PROCESSOR_STREAM stream{};
  stream.Enable = TRUE;
  stream.OutputIndex = 0;
  stream.InputFrameOrField = 0;
  stream.PastFrames = 0;
  stream.FutureFrames = 0;
  stream.pInputSurface = s.in_view.get();
  return st.video_ctx->VideoProcessorBlt(st.vp.get(), s.out_view.get(), 0, 1,
                                         &stream);
}

HRESULT make_input_sample(encoder_state& st, int slot, uint64_t ts,
                          IMFSample** out) {
  winrt::com_ptr<IMFSample> sample;
  HRESULT hr = MFCreateSample(sample.put());
  if (FAILED(hr)) return hr;
  ID3D11Texture2D* tex =
      st.nv12_input ? st.slots[slot].nv12.get() : st.slots[slot].rgb.get();
  winrt::com_ptr<IMFMediaBuffer> buffer;
  hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), tex, 0, FALSE,
                                 buffer.put());
  if (FAILED(hr)) return hr;
  hr = sample->AddBuffer(buffer.get());
  if (FAILED(hr)) return hr;
  sample->SetSampleTime(static_cast<LONGLONG>(ts));
  sample->SetSampleDuration(static_cast<LONGLONG>(kOneSecond100ns / st.fps));
  *out = sample.detach();
  return S_OK;
}

bool read_sequence_header(encoder_state& st, std::vector<uint8_t>* sps,
                          std::vector<uint8_t>* pps) {
  winrt::com_ptr<IMFMediaType> type;
  if (FAILED(st.mft->GetOutputCurrentType(0, type.put()))) return false;
  UINT32 size = 0;
  if (FAILED(type->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &size)) || !size ||
      size > 8192)
    return false;
  std::vector<uint8_t> blob(size);
  if (FAILED(type->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, blob.data(), size,
                           nullptr)))
    return false;
  return fmp4_annexb_split_ps(blob.data(), blob.size(), sps, pps);
}

// Move the AAC frames encoded before the video time base existed into the
// muxer now that first_ts is known. Called on the worker thread, after the
// base is set, so the decode times are on the same base as the video.
void flush_pending_audio(encoder_state& st) {
  if (st.pending_audio.empty() || !st.init_sent || !st.base_set) return;
  for (size_t i = 0; i < st.pending_audio.size(); ++i) {
    const uint64_t ts = st.pending_audio_ts[i];
    const uint64_t dts = fmp4_100ns_to_samples(
        ts >= st.first_ts ? ts - st.first_ts : 0, kAudioRate);
    if (!st.muxer.add_audio_sample(st.pending_audio[i].data(),
                                   st.pending_audio[i].size(), dts,
                                   kAudioFrameSamples)) {
      break;
    }
    record_shared().note_audio_encoded(st.pending_audio[i].size(),
                                       now_100ns() / 10);
  }
  st.pending_audio.clear();
  st.pending_audio_ts.clear();
}

// Hold-back logic: the previous sample's duration is the delta to this one.
void hand_sample_to_muxer(encoder_state& st, uint32_t duration) {
  if (!st.have_pending) return;
  if (!st.base_set) {
    st.first_ts = st.pending_ts;
    st.base_set = true;
  }
  const uint64_t dts = st.pending_ts >= st.first_ts ? st.pending_ts - st.first_ts : 0;
  std::string fragment;
  if (st.muxer.add_sample(st.pending_sample.data(), st.pending_sample.size(), dts,
                          duration, st.pending_key, &fragment)) {
    record_shared().broadcast(fragment);
  }
  st.have_pending = false;
  // The time base now exists: any AAC frames held for it can join the muxer.
  flush_pending_audio(st);
}

void on_encoded_sample(encoder_state& st, const uint8_t* data, size_t len,
                       uint64_t ts) {
  if (!len) return;
  if (!st.init_sent) {
    std::vector<uint8_t> sps, pps;
    if (!read_sequence_header(st, &sps, &pps) &&
        !fmp4_annexb_split_ps(data, len, &sps, &pps)) {
      fail_state(st, "the H.264 encoder produced no SPS/PPS", E_FAIL);
      return;
    }
    fmp4_config cfg;
    cfg.width = st.enc_w;
    cfg.height = st.enc_h;
    cfg.timescale = static_cast<uint32_t>(kOneSecond100ns);
    cfg.bitrate_bps = st.bitrate_bps;
    cfg.sps = std::move(sps);
    cfg.pps = std::move(pps);
    // Audio track (slice 2): only when the AAC encoder is actually up. If it
    // failed at start, the init segment is video-only and the stream still
    // plays, silently — the audio failure is in record_audio_error.
    if (st.audio_enabled && !st.audio_failed) {
      cfg.has_audio = true;
      cfg.audio_timescale = kAudioRate;
      cfg.audio_channels = kAudioChannels;
      cfg.audio_bitrate_bps = kAudioBitrateBps;
      if (!fmp4_aac_config(2, kAudioRate, kAudioChannels, &cfg.audio_config)) {
        // Cannot happen for AAC LC / 48 kHz / stereo, but never build a bad
        // init segment: fall back to video-only rather than a broken track.
        cfg.has_audio = false;
      }
    }
    if (!st.muxer.init(cfg)) {
      fail_state(st, "could not build the fMP4 init segment", E_FAIL);
      return;
    }
    record_shared().set_init_segment(st.muxer.init_segment());
    st.init_sent = true;
    char line[160];
    snprintf(line, sizeof(line), "stream ready: %s %ux%u @%u fps, %u bps",
             st.muxer.codec_string().c_str(), st.enc_w, st.enc_h, st.fps,
             st.bitrate_bps);
    log_msg(line);
  }

  const bool key = fmp4_annexb_has_idr(data, len);
  std::vector<uint8_t> avcc;
  if (!fmp4_annexb_to_sample(data, len, &avcc)) {
    if (throttle_log(&g_drop_log_ms, 1000))
      log_msg("skipping an encoder output that is not Annex B");
    return;
  }

  if (st.have_pending) {
    // Time the previous sample against this one; clamp so a stall in the
    // encoder can never produce a zero-length or backwards sample.
    uint64_t dur = ts > st.pending_ts ? ts - st.pending_ts : 0;
    if (!dur) dur = st.last_duration;
    st.last_duration = dur;
    hand_sample_to_muxer(st, static_cast<uint32_t>((std::min)(dur, 10 * kOneSecond100ns)));
  }
  st.pending_sample = std::move(avcc);
  st.pending_ts = ts;
  st.pending_key = key;
  st.have_pending = true;

  record_shared().note_encoded(len, now_100ns() / 10);
}

void renegotiate_output(encoder_state& st) {
  winrt::com_ptr<IMFMediaType> type;
  HRESULT hr = st.mft->GetOutputAvailableType(0, 0, type.put());
  if (SUCCEEDED(hr)) hr = st.mft->SetOutputType(0, type.get(), 0);
  if (FAILED(hr)) log_hr("renegotiating the H.264 output type", hr);
}

// Pull every available output sample.
void drain_output(encoder_state& st, uint64_t ts) {
  MFT_OUTPUT_STREAM_INFO info{};
  if (FAILED(st.mft->GetOutputStreamInfo(0, &info))) {
    fail_state(st, "GetOutputStreamInfo", E_FAIL);
    return;
  }
  for (;;) {
    MFT_OUTPUT_DATA_BUFFER out{};
    out.dwStreamID = 0;
    winrt::com_ptr<IMFSample> own;
    if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
      if (FAILED(MFCreateSample(own.put()))) {
        fail_state(st, "MFCreateSample(output)", E_FAIL);
        return;
      }
      winrt::com_ptr<IMFMediaBuffer> buf;
      if (FAILED(MFCreateMemoryBuffer(info.cbSize, buf.put())) ||
          FAILED(own->AddBuffer(buf.get()))) {
        fail_state(st, "allocating an encoder output buffer", E_FAIL);
        return;
      }
      out.pSample = own.get();
    }
    DWORD status = 0;
    HRESULT hr = st.mft->ProcessOutput(0, 1, &out, &status);
    IMFSample* got = out.pSample;
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
      if (out.pEvents) out.pEvents->Release();
      break;
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      if (out.pEvents) out.pEvents->Release();
      renegotiate_output(st);
      continue;
    }
    if (FAILED(hr)) {
      if (out.pEvents) out.pEvents->Release();
      if (got && !own) got->Release();
      fail_state(st, "ProcessOutput", hr);
      return;
    }
    if (got) {
      winrt::com_ptr<IMFMediaBuffer> contiguous;
      if (SUCCEEDED(got->ConvertToContiguousBuffer(contiguous.put()))) {
        BYTE* bytes = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(contiguous->Lock(&bytes, nullptr, &len)) && bytes && len) {
          on_encoded_sample(st, bytes, len, ts);
          contiguous->Unlock();
        }
      }
      if (!own) got->Release();
    }
    if (out.pEvents) out.pEvents->Release();
    if (st.failed) return;
  }
}

void encode_frame(encoder_state& st, int slot, uint64_t ts) {
  winrt::com_ptr<IMFSample> sample;
  HRESULT hr = make_input_sample(st, slot, ts, sample.put());
  if (FAILED(hr)) {
    fail_state(st, "building the encoder input sample", hr);
    return;
  }
  hr = st.mft->ProcessInput(0, sample.get(), 0);
  if (hr == MF_E_NOTACCEPTING) {
    drain_output(st, ts);
    if (st.failed) return;
    hr = st.mft->ProcessInput(0, sample.get(), 0);
  }
  if (FAILED(hr)) {
    fail_state(st, "ProcessInput", hr);
    return;
  }
  drain_output(st, ts);
}

// --- audio (slice 2) ------------------------------------------------------

// The AAC encoder (CLSID_CMSAACEncoderMFT): 48 kHz stereo 16-bit PCM in,
// raw AAC LC frames out (MF_MT_AAC_PAYLOAD_TYPE 0, no ADTS headers — the
// fMP4 muxer carries raw frames). Returns false with *error filled when the
// MFT or the media types cannot be set up; the caller then runs video-only
// instead of refusing the stream.
bool create_aac_encoder(encoder_state& st, std::string* error) {
  // CLSID_CMSAACEncoderMFT is not declared in the SDK headers this builds
  // against; enumerate the audio-encoder category for an AAC-output MFT
  // and activate the first one instead (same Microsoft AAC encoder).
  MFT_REGISTER_TYPE_INFO out_info{MFMediaType_Audio, MFAudioFormat_AAC};
  IMFActivate** activates = nullptr;
  UINT32 count = 0;
  HRESULT hr = MFTEnumEx(MFT_CATEGORY_AUDIO_ENCODER,
                         MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER,
                         nullptr, &out_info, &activates, &count);
  if (SUCCEEDED(hr) && count > 0 && activates && activates[0])
    hr = activates[0]->ActivateObject(IID_PPV_ARGS(st.aac_mft.put()));
  else if (SUCCEEDED(hr))
    hr = MF_E_NOT_FOUND;
  for (UINT32 i = 0; i < count; ++i)
    if (activates && activates[i]) activates[i]->Release();
  CoTaskMemFree(activates);
  if (FAILED(hr) || !st.aac_mft) {
    log_hr("MFTEnumEx(AAC encoder)", hr);
    if (error) *error = "the AAC encoder MFT is not available";
    return false;
  }

  winrt::com_ptr<IMFMediaType> in_type;
  hr = MFCreateMediaType(in_type.put());
  if (SUCCEEDED(hr)) {
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    in_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    in_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
    in_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
    in_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    in_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kAudioChannels * 2);
    in_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                       kAudioRate * kAudioChannels * 2);
    hr = st.aac_mft->SetInputType(0, in_type.get(), 0);
  }
  if (FAILED(hr)) {
    log_hr("SetInputType(AAC PCM)", hr);
    if (error) *error = "the AAC encoder refused PCM input";
    return false;
  }

  winrt::com_ptr<IMFMediaType> out_type;
  hr = MFCreateMediaType(out_type.put());
  if (SUCCEEDED(hr)) {
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    out_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
    out_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kAudioChannels);
    out_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kAudioRate);
    out_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    out_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                        kAudioBitrateBps / 8);
    out_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
    // Raw AAC frames (payload type 0): the MP4 muxer carries raw frames,
    // not ADTS. The encoder's default profile is AAC LC, which is what the
    // muxer's AudioSpecificConfig declares.
    out_type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
    hr = st.aac_mft->SetOutputType(0, out_type.get(), 0);
  }
  if (FAILED(hr)) {
    log_hr("SetOutputType(AAC)", hr);
    if (error) *error = "the AAC encoder refused the AAC output type";
    return false;
  }

  st.aac_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  st.aac_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  return true;
}

void on_encoded_audio_sample(encoder_state& st, const uint8_t* data,
                             size_t len, uint64_t ts) {
  if (!len) return;
  if (!st.init_sent || !st.base_set) {
    // No time base yet (no video frame has established first_ts): hold the
    // frame until the base exists. Bounded, oldest dropped, so a game that
    // never presents cannot grow this without limit.
    if (st.pending_audio.size() >= kMaxPendingAudio) {
      st.pending_audio.erase(st.pending_audio.begin());
      st.pending_audio_ts.erase(st.pending_audio_ts.begin());
    }
    st.pending_audio.emplace_back(data, data + len);
    st.pending_audio_ts.push_back(ts);
    return;
  }
  const uint64_t dts = fmp4_100ns_to_samples(
      ts >= st.first_ts ? ts - st.first_ts : 0, kAudioRate);
  if (!st.muxer.add_audio_sample(data, len, dts, kAudioFrameSamples)) {
    if (throttle_log(&g_drop_log_ms, 1000))
      log_msg("dropping an AAC frame the muxer would not take");
    return;
  }
  record_shared().note_audio_encoded(len, now_100ns() / 10);
}

// Pull every available AAC output sample. Timestamps come from the MFT when
// it stamps them (it propagates the input sample times); otherwise they are
// derived from the first fed chunk plus one AAC frame per emitted frame,
// computed from the frame count so the timing cannot drift.
void drain_aac_output(encoder_state& st) {
  if (!st.aac_mft || st.audio_failed) return;
  MFT_OUTPUT_STREAM_INFO info{};
  if (FAILED(st.aac_mft->GetOutputStreamInfo(0, &info))) {
    fail_audio(st, "GetOutputStreamInfo(AAC)", E_FAIL);
    return;
  }
  for (;;) {
    MFT_OUTPUT_DATA_BUFFER out{};
    out.dwStreamID = 0;
    winrt::com_ptr<IMFSample> own;
    if (!(info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
      if (FAILED(MFCreateSample(own.put()))) {
        fail_audio(st, "MFCreateSample(AAC output)", E_FAIL);
        return;
      }
      winrt::com_ptr<IMFMediaBuffer> buf;
      if (FAILED(MFCreateMemoryBuffer(info.cbSize, buf.put())) ||
          FAILED(own->AddBuffer(buf.get()))) {
        fail_audio(st, "allocating an AAC output buffer", E_FAIL);
        return;
      }
      out.pSample = own.get();
    }
    DWORD status = 0;
    HRESULT hr = st.aac_mft->ProcessOutput(0, 1, &out, &status);
    IMFSample* got = out.pSample;
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
      if (out.pEvents) out.pEvents->Release();
      break;
    }
    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
      if (out.pEvents) out.pEvents->Release();
      // The AAC encoder does not renegotiate mid-stream in practice; if it
      // asks, the audio track ends rather than the stream.
      fail_audio(st, "the AAC encoder changed its output type", E_FAIL);
      return;
    }
    if (FAILED(hr)) {
      if (out.pEvents) out.pEvents->Release();
      if (got && !own) got->Release();
      fail_audio(st, "ProcessOutput(AAC)", hr);
      return;
    }
    if (got) {
      uint64_t ts = 0;
      LONGLONG sample_time = 0;
      if (SUCCEEDED(got->GetSampleTime(&sample_time)) && sample_time >= 0) {
        ts = static_cast<uint64_t>(sample_time);
      } else if (st.audio_first_ts_set) {
        ts = st.audio_first_ts +
             (st.audio_frames_out * kAudioFrameSamples * kOneSecond100ns) /
                 kAudioRate;
      }
      ++st.audio_frames_out;
      winrt::com_ptr<IMFMediaBuffer> contiguous;
      if (SUCCEEDED(got->ConvertToContiguousBuffer(contiguous.put()))) {
        BYTE* bytes = nullptr;
        DWORD len = 0;
        if (SUCCEEDED(contiguous->Lock(&bytes, nullptr, &len)) && bytes && len) {
          on_encoded_audio_sample(st, bytes, len, ts);
          contiguous->Unlock();
        }
      }
      if (!own) got->Release();
    }
    if (out.pEvents) out.pEvents->Release();
    if (st.audio_failed) return;
  }
}

// Feed queued mixer chunks to the AAC encoder. One 10 ms chunk is 480
// frames; the MFT buffers internally until it has a full 1024-sample frame.
void feed_audio(encoder_state& st) {
  if (!st.aac_mft || st.audio_failed) return;
  for (;;) {
    std::vector<int16_t> chunk;
    uint64_t ts = 0;
    {
      std::lock_guard<std::mutex> lock(st.q_mu);
      if (st.audio_in.empty()) return;
      chunk = std::move(st.audio_in.front());
      st.audio_in.pop_front();
      ts = st.audio_in_ts.front();
      st.audio_in_ts.pop_front();
    }
    if (chunk.empty()) continue;
    const uint64_t frames = chunk.size() / kAudioChannels;
    if (!st.audio_first_ts_set) {
      st.audio_first_ts = ts;
      st.audio_first_ts_set = true;
    }
    winrt::com_ptr<IMFSample> sample;
    HRESULT hr = MFCreateSample(sample.put());
    if (FAILED(hr)) {
      fail_audio(st, "MFCreateSample(audio)", hr);
      return;
    }
    winrt::com_ptr<IMFMediaBuffer> buffer;
    const DWORD bytes = static_cast<DWORD>(chunk.size() * sizeof(int16_t));
    hr = MFCreateMemoryBuffer(bytes, buffer.put());
    if (FAILED(hr)) {
      fail_audio(st, "allocating an audio input buffer", hr);
      return;
    }
    BYTE* dst = nullptr;
    if (FAILED(buffer->Lock(&dst, nullptr, nullptr)) || !dst) {
      fail_audio(st, "locking an audio input buffer", E_FAIL);
      return;
    }
    memcpy(dst, chunk.data(), bytes);
    buffer->Unlock();
    buffer->SetCurrentLength(bytes);
    if (FAILED(sample->AddBuffer(buffer.get()))) {
      fail_audio(st, "adding an audio input buffer", E_FAIL);
      return;
    }
    sample->SetSampleTime(static_cast<LONGLONG>(ts));
    sample->SetSampleDuration(static_cast<LONGLONG>(frames * kOneSecond100ns /
                                                    kAudioRate));
    hr = st.aac_mft->ProcessInput(0, sample.get(), 0);
    if (hr == MF_E_NOTACCEPTING) {
      drain_aac_output(st);
      if (st.audio_failed) return;
      hr = st.aac_mft->ProcessInput(0, sample.get(), 0);
    }
    if (FAILED(hr)) {
      fail_audio(st, "ProcessInput(AAC)", hr);
      return;
    }
  }
}

// Recorder stop: drain the pipeline and close the last fragment so a recording
// made from the stream ends on a complete sample.
void finish_stream(encoder_state& st) {
  if (st.mft) {
    st.mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    drain_output(st, st.pending_ts);
  }
  // Audio drains after the video so the base (first_ts) already exists when
  // the last AAC frames arrive; they join the muxer directly instead of the
  // pre-base hold. The final muxer flush takes every audio sample left.
  if (st.aac_mft && !st.audio_failed) {
    feed_audio(st);
    st.aac_mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    drain_aac_output(st);
  }
  if (st.failed) return;
  if (st.have_pending) hand_sample_to_muxer(st, static_cast<uint32_t>(st.last_duration));
  std::string fragment;
  if (st.muxer.flush(&fragment)) record_shared().broadcast(fragment);
}

void worker_main() {
  encoder_state* st = g_state.get();
  if (!st) return;
  for (;;) {
    int slot = -1;
    uint64_t ts = 0;
    bool done = false;
    bool have_audio = false;
    {
      std::unique_lock<std::mutex> lock(st->q_mu);
      st->q_cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
        return !st->ready.empty() || !st->audio_in.empty() || st->stopping;
      });
      if (!st->ready.empty()) {
        slot = st->ready.front();
        st->ready.pop_front();
        ts = st->ready_ts.front();
        st->ready_ts.pop_front();
      } else if (st->stopping) {
        done = true;
      }
      have_audio = !st->audio_in.empty();
    }
    if (slot >= 0) {
      encode_frame(*st, slot, ts);
      record_shared().release_slot(slot);
    }
    if (have_audio && !st->audio_failed) {
      feed_audio(*st);
      drain_aac_output(*st);
    }
    const uint64_t now = now_100ns();
    if (now - st->last_stats_100ns >= kOneSecond100ns) {
      st->last_stats_100ns = now;
      // A drop burst is worth one line per second, never one per frame.
      if (record_shared().dropped_frames() > 0 && throttle_log(&g_drop_log_ms, 1000)) {
        char buf[128];
        snprintf(buf, sizeof(buf), "dropped %d frame(s): encoder behind Present",
                 record_shared().dropped_frames());
        log_msg(buf);
      }
      publish_stats();
    }
    if (done || st->failed) break;
  }
  if (!st->failed) finish_stream(*st);
}

// The H.264 encoder. Returns false with *error filled when the MFT, the device
// manager or the media types cannot be set up on this system.
bool create_encoder(encoder_state& st, std::string* error) {
  HRESULT hr = CoCreateInstance(CLSID_MSH264EncoderMFT, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(st.mft.put()));
  if (FAILED(hr) || !st.mft) {
    log_hr("CoCreateInstance(CLSID_MSH264EncoderMFT)", hr);
    if (error) *error = "the H.264 encoder is not available";
    return false;
  }

  winrt::com_ptr<IMFAttributes> attrs;
  if (SUCCEEDED(st.mft->GetAttributes(attrs.put()))) {
    // The MS H.264 encoder is an async MFT; the device manager can only be set
    // after unlocking it.
    attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
  }

  hr = MFCreateDXGIDeviceManager(&st.dev_mgr_token, st.dev_mgr.put());
  if (FAILED(hr)) {
    log_hr("MFCreateDXGIDeviceManager", hr);
    if (error) *error = "could not create the DXGI device manager";
    return false;
  }
  hr = st.dev_mgr->ResetDevice(st.device.get(), st.dev_mgr_token);
  if (FAILED(hr)) {
    log_hr("IMFDXGIDeviceManager::ResetDevice", hr);
    if (error) *error = "could not attach the app's D3D11 device to the encoder";
    return false;
  }
  hr = st.mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER,
                              reinterpret_cast<ULONG_PTR>(st.dev_mgr.get()));
  if (FAILED(hr)) {
    log_hr("MFT_MESSAGE_SET_D3D_MANAGER", hr);
    if (error) *error = "the H.264 encoder refused the D3D11 device manager";
    return false;
  }

  winrt::com_ptr<IMFMediaType> in_type;
  hr = MFCreateMediaType(in_type.put());
  if (SUCCEEDED(hr)) {
    in_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    in_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(in_type.get(), MF_MT_FRAME_SIZE, st.enc_w, st.enc_h);
    MFSetAttributeRatio(in_type.get(), MF_MT_FRAME_RATE, st.fps, 1);
    MFSetAttributeRatio(in_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = st.mft->SetInputType(0, in_type.get(), 0);
  }
  const bool nv12_ok = SUCCEEDED(hr);
  if (!nv12_ok) {
    log_hr("SetInputType(NV12)", hr);
    // Documented fallback: some H.264 MFTs take RGB32 and convert internally.
    winrt::com_ptr<IMFMediaType> rgb_type;
    st.nv12_input = false;
    release_targets(st);
    hr = MFCreateMediaType(rgb_type.put());
    if (SUCCEEDED(hr)) {
      rgb_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      rgb_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
      rgb_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
      MFSetAttributeSize(rgb_type.get(), MF_MT_FRAME_SIZE, st.enc_w, st.enc_h);
      MFSetAttributeRatio(rgb_type.get(), MF_MT_FRAME_RATE, st.fps, 1);
      MFSetAttributeRatio(rgb_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
      hr = st.mft->SetInputType(0, rgb_type.get(), 0);
    }
    if (FAILED(hr)) {
      log_hr("SetInputType(RGB32)", hr);
      if (error) *error = "the H.264 encoder took neither NV12 nor RGB32 input";
      return false;
    }
    log_msg("encoder takes RGB32 input; converting on the MFT");
  }

  winrt::com_ptr<IMFMediaType> out_type;
  hr = MFCreateMediaType(out_type.put());
  if (SUCCEEDED(hr)) {
    out_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out_type->SetUINT32(MF_MT_AVG_BITRATE, st.bitrate_bps);
    out_type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out_type->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
    MFSetAttributeSize(out_type.get(), MF_MT_FRAME_SIZE, st.enc_w, st.enc_h);
    MFSetAttributeRatio(out_type.get(), MF_MT_FRAME_RATE, st.fps, 1);
    MFSetAttributeRatio(out_type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    hr = st.mft->SetOutputType(0, out_type.get(), 0);
  }
  if (FAILED(hr)) {
    log_hr("SetOutputType(H.264)", hr);
    if (error) *error = "the H.264 encoder rejected the output type";
    return false;
  }

  winrt::com_ptr<ICodecAPI> codec;
  if (SUCCEEDED(st.mft->QueryInterface(IID_PPV_ARGS(codec.put())))) {
    auto set_u32 = [&](const GUID& id, uint32_t value, const char* what) {
      VARIANT v{};
      VariantInit(&v);
      v.vt = VT_UI4;
      v.ulVal = value;
      if (FAILED(codec->SetValue(&id, &v))) {
        char buf[128];
        snprintf(buf, sizeof(buf), "encoder ignored %s", what);
        log_msg(buf);
      }
      VariantClear(&v);
    };
    set_u32(CODECAPI_AVEncCommonRateControlMode,
            static_cast<uint32_t>(eAVEncCommonRateControlMode_CBR), "rate control");
    set_u32(CODECAPI_AVEncCommonMeanBitRate, st.bitrate_bps, "mean bitrate");
    set_u32(CODECAPI_AVEncCommonMaxBitRate, st.bitrate_bps, "max bitrate");
    set_u32(CODECAPI_AVEncMPVGOPSize, kGopFrames, "GOP size");
    set_u32(CODECAPI_AVLowLatencyMode, 1, "low-latency mode");
    // One slice per frame is the encoder's default; nothing to force.
  }

  st.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
  st.mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
  return true;
}


// g_start_mu held.
void teardown_locked() {
  g_live.store(false, std::memory_order_release);
  // Let an in-flight capture finish before the textures go away.
  {
    std::lock_guard<std::mutex> lock(g_capture_mu);
  }
  if (g_state) {
    {
      std::lock_guard<std::mutex> lock(g_state->q_mu);
      g_state->stopping = true;
    }
    g_state->q_cv.notify_all();
    if (g_state->worker.joinable()) g_state->worker.join();
    g_state->mft = nullptr;
    g_state->aac_mft = nullptr;
    g_state->dev_mgr = nullptr;
    release_targets(*g_state);
    const bool mf_started = g_state->mf_started;
    g_state.reset();
    // MFStartup is refcounted: every successful start needs its shutdown or
    // the next start would leak a Media Foundation reference.
    if (mf_started) MFShutdown();
  }
  record_shared().stop();
  publish_stats();
}

}  // namespace

bool record_start(std::string* error) {
  std::lock_guard<std::mutex> start_lock(g_start_mu);
  if (g_live.load(std::memory_order_acquire)) return true;
  if (g_state) teardown_locked();  // a previous run failed and left its state

  record_core& core = record_shared();
  auto fail = [&](const std::string& why) {
    log_msg(why);
    core.fail(why);
    if (error) *error = why;
    publish_stats();
    return false;
  };

  const host_settings cfg = settings_get();
  if (!cfg.record_enabled) return fail("streaming is disabled in settings");

  auto* host_device = static_cast<ID3D11Device1*>(swapchain_d3d());
  auto* host_swap = static_cast<IDXGISwapChain1*>(swapchain_dxgi());
  if (!host_device || !host_swap) return fail("no host D3D11 device/swapchain yet");

  auto st = std::make_unique<encoder_state>();
  st->device.copy_from(host_device);
  st->swap.copy_from(host_swap);
  st->device->GetImmediateContext(st->ctx.put());
  if (!st->ctx) return fail("the host D3D11 device has no immediate context");

  const HRESULT mf_hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
  if (FAILED(mf_hr)) {
    log_hr("MFStartup", mf_hr);
    return fail("Media Foundation could not start");
  }
  st->mf_started = true;

  // The MFT configuration needs the frame size, which the capture ring learns
  // from the first backbuffer. Resolve it here so a failure is reported to the
  // stream client instead of on the first frame.
  DXGI_SWAP_CHAIN_DESC desc{};
  if (FAILED(st->swap->GetDesc(&desc))) {
    st.reset();  // release the device refs before MFShutdown
    MFShutdown();
    return fail("could not read the swapchain description");
  }
  DXGI_SWAP_CHAIN_DESC1 desc1{};
  D3D11_TEXTURE2D_DESC back{};
  back.Width = desc.BufferDesc.Width;
  back.Height = desc.BufferDesc.Height;
  back.Format = desc.BufferDesc.Format;
  back.SampleDesc.Count = 1;
  if ((!back.Width || !back.Height) &&
      SUCCEEDED(static_cast<IDXGISwapChain1*>(st->swap.get())->GetDesc1(&desc1))) {
    back.Width = desc1.Width;
    back.Height = desc1.Height;
    back.Format = desc1.Format;
  }
  if (!back.Width || !back.Height) {
    st.reset();
    MFShutdown();
    return fail("the swapchain has no backbuffer size yet");
  }

  std::string err;
  if (!ensure_targets(*st, back)) {
    st.reset();
    MFShutdown();
    return fail("could not prepare the capture ring (see the log for the HRESULT)");
  }
  if (!create_encoder(*st, &err)) {
    st.reset();  // drop the MFT and the device manager before MFShutdown
    MFShutdown();
    return fail(err.empty() ? std::string("the H.264 encoder is unavailable") : err);
  }

  core.start();
  g_state = std::move(st);
  // Audio (slice 2): the AAC encoder is an enhancement to a working video
  // stream, never a reason to refuse the stream. If it cannot be created,
  // log it, report it in record_audio_error, and keep the video going.
  if (settings_get().record_audio) {
    std::string aac_err;
    if (create_aac_encoder(*g_state, &aac_err)) {
      g_state->audio_enabled = true;
      core.set_audio_active(true);
    } else {
      g_state->audio_enabled = false;
      g_state->audio_failed = true;
      core.set_audio_error(aac_err.empty()
                               ? std::string("the AAC encoder is unavailable")
                               : aac_err);
    }
  }
  g_state->last_stats_100ns = now_100ns();
  g_live.store(true, std::memory_order_release);
  g_state->worker = std::thread(worker_main);
  publish_stats();
  log_msg(g_state->audio_enabled ? "recorder started (video + audio)"
                                 : "recorder started (video only)");
  return true;
}

void record_stop() {
  std::lock_guard<std::mutex> start_lock(g_start_mu);
  if (!g_state && !record_shared().active()) return;
  const bool was_active = g_live.load();
  teardown_locked();
  if (was_active) log_msg("recorder stopped");
}

bool record_running() { return g_live.load(std::memory_order_acquire); }

std::string record_codec_string() {
  std::lock_guard<std::mutex> lock(g_capture_mu);
  if (!g_state) return std::string();
  return g_state->muxer.codec_string();
}

std::string record_audio_codec_string() {
  std::lock_guard<std::mutex> lock(g_capture_mu);
  if (!g_state) return std::string();
  return g_state->muxer.audio_codec_string();
}

void record_audio_pcm(const uint8_t* pcm, size_t bytes, uint64_t ts_100ns) {
  // Hot path when the recorder is off: one atomic load, nothing else.
  if (!g_live.load(std::memory_order_acquire)) return;
  if (!pcm || !bytes) return;
  std::lock_guard<std::mutex> lock(g_capture_mu);
  if (!g_live.load(std::memory_order_relaxed) || !g_state) return;
  encoder_state& st = *g_state;
  if (!st.audio_enabled || st.audio_failed || !st.aac_mft) return;
  {
    std::lock_guard<std::mutex> q_lock(st.q_mu);
    if (st.audio_in.size() >= kMaxAudioChunks) {
      // The encoder is behind the mixer: drop the oldest chunk, never wait.
      st.audio_in.pop_front();
      st.audio_in_ts.pop_front();
      if (throttle_log(&g_drop_log_ms, 1000))
        log_msg("dropping mixed audio: the AAC encoder is behind the mixer");
    }
    const size_t frames = bytes / (kAudioChannels * sizeof(int16_t));
    if (!frames) return;
    std::vector<int16_t> chunk(frames * kAudioChannels);
    memcpy(chunk.data(), pcm, frames * kAudioChannels * sizeof(int16_t));
    st.audio_in.push_back(std::move(chunk));
    st.audio_in_ts.push_back(ts_100ns);
  }
  st.q_cv.notify_one();
}

void record_capture_present() {
  // Hot path when the recorder is off: one atomic load, nothing else.
  if (!g_live.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lock(g_capture_mu);
  if (!g_live.load(std::memory_order_relaxed) || !g_state) return;
  encoder_state& st = *g_state;
  record_core& core = record_shared();
  if (!core.active()) return;

  const uint64_t ts = now_100ns();
  // record_fps > 0 paces capture (drop, never duplicate or interpolate).
  if (st.capture_ts && st.fps) {
    const uint64_t min_gap = kOneSecond100ns / st.fps;
    if (ts > st.capture_ts && ts - st.capture_ts < min_gap) return;
  }

  const int slot = core.acquire_slot();
  if (slot < 0) return;  // every staging slot is with the encoder: drop

  winrt::com_ptr<ID3D11Texture2D> back;
  const HRESULT hr = st.swap->GetBuffer(
      0, __uuidof(ID3D11Texture2D), back.put_void());
  if (FAILED(hr) || !back) {
    core.release_slot(slot);
    return;
  }
  D3D11_TEXTURE2D_DESC bd{};
  back->GetDesc(&bd);
  // The capture ring is built once for one backbuffer shape (record_start).
  // Rebuilding it mid-stream would free textures the encoder thread may still
  // be reading, so a resize fails the stream loudly; reconnecting /api/stream
  // starts a fresh recorder at the new size. Never a stale or torn frame.
  if (bd.Width != st.src_w || bd.Height != st.src_h || bd.Format != st.src_fmt) {
    core.release_slot(slot);
    fail_state(st, "the backbuffer size or format changed; reconnect the stream",
               E_FAIL);
    return;
  }
  if (!ensure_targets(st, bd)) {
    core.release_slot(slot);
    fail_state(st, "the capture ring could not follow the backbuffer", E_FAIL);
    return;
  }
  st.ctx->CopyResource(st.slots[slot].rgb.get(), back.get());
  if (st.nv12_input) {
    const HRESULT blt = blt_to_nv12(st, slot);
    if (FAILED(blt)) {
      core.release_slot(slot);
      fail_state(st, "NV12 conversion", blt);
      return;
    }
  }
  st.capture_ts = ts;
  {
    std::lock_guard<std::mutex> q_lock(st.q_mu);
    st.ready.push_back(slot);
    st.ready_ts.push_back(ts);
  }
  st.q_cv.notify_one();
}

}  // namespace longan
