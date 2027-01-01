// tiramisu/src/trt/bridge_wasapi.cpp
// G4 — WASAPI COM audio stack + avrt.dll bridge. See bridge_wasapi.h.
#include "bridge_wasapi.h"
#include "bridge_audio.h"
#include "bridge_ole.h"
#include "images.h"
#include "thunk.h"
#include "trt.h"
// Settings knob (audio_buffer_ms); weak link keeps offline tests green when
// src/host/settings.cpp is not in the test binary.
extern "C" int trt_settings_audio_buffer_ms() __attribute__((weak));

#include <atomic>
#include <chrono>
#include <math.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

namespace wasapilog {
static void line(const char* s) { trt_core_log(s); }
}  // namespace wasapilog

extern "C" int TRT_GUEST_ABI trt_SetEvent(void* h);

namespace {

constexpr i32 k_s_ok = 0;
constexpr i32 k_e_invalidarg = (i32)0x80070057u;
constexpr i32 k_e_outofmemory = (i32)0x8007000Eu;
constexpr i32 k_e_nointerface = (i32)0x80004002u;
constexpr i32 k_e_notfound = (i32)0x80070490u;
constexpr i32 k_audclnt_e_unsupported_format = (i32)0x88890008u;
constexpr i32 k_audclnt_e_buffer_operation_pending = (i32)0x8889000Bu;
constexpr i32 k_audclnt_e_invalid_size = (i32)0x88890009u;
constexpr i32 k_audclnt_e_buffer_too_large = (i32)0x88890006u;
constexpr i32 k_audclnt_e_invalid_device_period = (i32)0x88890020u;
constexpr i32 k_s_false = 1;

// Device (endpoint) master volume: the IAudioEndpointVolume singleton
// writes these, render_ReleaseBuffer applies them.
float g_endpoint_volume = 1.0f;
int g_endpoint_muted = 0;
float g_endpoint_ch_vol[8] = {1.0f, 1.0f, 1.0f, 1.0f,
                              1.0f, 1.0f, 1.0f, 1.0f};

// CLSID_MMDeviceEnumerator: {BCDE0395-E52F-467C-8E3D-C4579291692E}
constexpr u8 k_clsid_mmdevice_enumerator[16] = {
    0x95, 0x03, 0xDE, 0xBC, 0x2F, 0xE5, 0x7C, 0x46,
    0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E};

// IID_IMMEndpoint: {1BE09788-6894-4089-8586-9A2A6C265AC5}
constexpr u8 k_iid_immendpoint[16] = {0x88, 0x97, 0xE0, 0x1B, 0x94, 0x68,
                                      0x89, 0x40, 0x85, 0x86, 0x9A, 0x2A,
                                      0x6C, 0x26, 0x5A, 0xC5};

// IID_IAudioRenderClient: {F294ACFC-3146-4483-A7BF-ADDCA7C260E2}
constexpr u8 k_iid_render_client[16] = {0xFC, 0xAC, 0x94, 0xF2, 0x46, 0x31,
                                        0x83, 0x44, 0xA7, 0xBF, 0xAD, 0xDC,
                                        0xA7, 0xC2, 0x60, 0xE2};

// IID_IAudioClock: {CD63314F-3FBA-4A1B-812C-EF96358728E7}
constexpr u8 k_iid_audio_clock[16] = {0x4F, 0x31, 0x63, 0xCD, 0xBA, 0x3F,
                                      0x1B, 0x4A, 0x81, 0x2C, 0xEF, 0x96,
                                      0x35, 0x87, 0x28, 0xE7};

// IID_ISimpleAudioVolume: {87CE5498-68D6-44E5-9215-6DA47EF883D8}
constexpr u8 k_iid_simple_volume[16] = {0x98, 0x54, 0xCE, 0x87, 0xD6, 0x68,
                                        0xE5, 0x44, 0x92, 0x15, 0x6D, 0xA4,
                                        0x7E, 0xF8, 0x83, 0xD8};

// IID_IUnknown: {00000000-0000-0000-C000-000000000046}
constexpr u8 k_iid_iunknown[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                  0x00, 0x00, 0xC0, 0x00, 0x00, 0x00,
                                  0x00, 0x00, 0x00, 0x46};
// IID_IAudioClient: {1CB9AD4C-DBFA-4C32-B178-C2F568A703B2}
constexpr u8 k_iid_audio_client[16] = {0x4C, 0xAD, 0xB9, 0x1C, 0xFA, 0xDB,
                                       0x32, 0x4C, 0xB1, 0x78, 0xC2, 0xF5,
                                       0x68, 0xA7, 0x03, 0xB2};
// IID_IAudioClient2: {726778CD-F60A-4EDA-82DE-E47610CD78AA}
constexpr u8 k_iid_audio_client2[16] = {0xCD, 0x78, 0x67, 0x72, 0x0A, 0xF6,
                                        0xDA, 0x4E, 0x82, 0xDE, 0xE4, 0x76,
                                        0x10, 0xCD, 0x78, 0xAA};
// IID_IAudioClient3: {7ED4EE07-8E67-4CD4-8C1A-2B7A5987AD42}
constexpr u8 k_iid_audio_client3[16] = {0x07, 0xEE, 0xD4, 0x7E, 0x67, 0x8E,
                                        0xD4, 0x4C, 0x8C, 0x1A, 0x2B, 0x7A,
                                        0x59, 0x87, 0xAD, 0x42};
// IID_IAudioEndpointVolume: {5CDF2C82-841E-4546-9722-0CF74078229A}
constexpr u8 k_iid_endpoint_volume[16] = {0x82, 0x2C, 0xDF, 0x5C, 0x1E, 0x84,
                                          0x46, 0x45, 0x97, 0x22, 0x0C, 0xF7,
                                          0x40, 0x78, 0x22, 0x9A};
// IID_IMMDevice: {D666063F-1587-4E43-81F1-B948E807363F}
constexpr u8 k_iid_immdevice[16] = {0x3F, 0x06, 0x66, 0xD6, 0x87, 0x15,
                                    0x43, 0x4E, 0x81, 0xF1, 0xB9, 0x48,
                                    0xE8, 0x07, 0x36, 0x3F};
// IID_IMMDeviceEnumerator: {A95664D2-9614-4F35-A746-DE8DB63617E6}
constexpr u8 k_iid_immdevice_enumerator[16] = {0xD2, 0x64, 0x56, 0xA9,
                                               0x14, 0x96, 0x35, 0x4F,
                                               0xA7, 0x46, 0xDE, 0x8D,
                                               0xB6, 0x36, 0x17, 0xE6};

// IMMNotificationClient registry (M-05): remembered, never spuriously fired.
void* g_notif_clients[8] = {};
u32 g_notif_count = 0;
std::mutex g_notif_mu;

// IID_IAudioStreamVolume: {93014887-242D-4068-8A15-CF5E93B90FE3}
constexpr u8 k_iid_stream_volume[16] = {0x87, 0x48, 0x01, 0x93, 0x2D, 0x24,
                                        0x68, 0x40, 0x8A, 0x15, 0xCF, 0x5E,
                                        0x93, 0xB9, 0x0F, 0xE3};

// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: {00000003-0000-0010-8000-00AA00389B71}
constexpr u8 k_subtype_ieee_float[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0x10, 0x00, 0x80, 0x00, 0x00, 0xAA,
                                         0x00, 0x38, 0x9B, 0x71};

#pragma pack(push, 1)
struct wave_format_extensible {
  u16 wFormatTag;       // 0xFFFE = WAVE_FORMAT_EXTENSIBLE
  u16 nChannels;        // 2
  u32 nSamplesPerSec;   // 48000
  u32 nAvgBytesPerSec;  // 48000 * 8 = 384000
  u16 nBlockAlign;      // 8
  u16 wBitsPerSample;   // 32
  u16 cbSize;           // 22
  u16 wValidBitsPerSample;
  u32 dwChannelMask;    // 3 (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT)
  u8 SubFormat[16];
};
#pragma pack(pop)
static_assert(sizeof(wave_format_extensible) == 40,
              "WAVEFORMATEXTENSIBLE size mismatch");

wave_format_extensible* alloc_mix_format(void) {
  // CoTaskMemAlloc: GetMixFormat / GetCurrentSharedModeEnginePeriod / the
  // VT_BLOB property all hand the format to the caller, who frees it with
  // CoTaskMemFree (M-51: CoTaskMemAlloc now carries an 8-byte size header,
  // so a plain malloc here would abort in CoTaskMemFree).
  wave_format_extensible* fmt = (wave_format_extensible*)ole_CoTaskMemAlloc(
      (u32)sizeof(wave_format_extensible));
  if (!fmt) return nullptr;
  fmt->wFormatTag = 0xFFFEu;
  fmt->nChannels = 2;
  fmt->nSamplesPerSec = 48000;
  fmt->nAvgBytesPerSec = 48000 * 8;
  fmt->nBlockAlign = 8;
  fmt->wBitsPerSample = 32;
  fmt->cbSize = 22;
  fmt->wValidBitsPerSample = 32;
  fmt->dwChannelMask = 3;
  memcpy(fmt->SubFormat, k_subtype_ieee_float, 16);
  return fmt;
}

// Wine validate_fmt (mmdevapi/client.c): PCM/float, bits 8/16/24/32,
// 24-in-32 container valid, valid-bits checks, block-align/avg-bytes
// consistency. Returns k_s_ok or k_audclnt_e_unsupported_format.
i32 wasapi_validate_format(const wave_format_extensible* wf) {
  if (!wf) return k_e_invalidarg;
  const u16 tag = wf->wFormatTag;
  const bool extensible = (tag == 0xFFFEu);
  if (tag != 1 && tag != 3 && !extensible)
    return k_audclnt_e_unsupported_format;
  if (wf->nChannels < 1 || wf->nChannels > 8)
    return k_audclnt_e_unsupported_format;
  if (wf->nSamplesPerSec < 8000 || wf->nSamplesPerSec > 384000)
    return k_audclnt_e_unsupported_format;
  const u16 bits = wf->wBitsPerSample;
  if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
    return k_audclnt_e_unsupported_format;
  if (tag == 3 && bits != 32) return k_audclnt_e_unsupported_format;
  // Block align must match the container: channels * bytes/sample.
  if (wf->nBlockAlign != (u16)(wf->nChannels * (bits / 8)))
    return k_audclnt_e_unsupported_format;
  if (wf->nAvgBytesPerSec != wf->nSamplesPerSec * (u32)wf->nBlockAlign)
    return k_audclnt_e_unsupported_format;
  if (extensible) {
    if (wf->cbSize < 22) return k_audclnt_e_unsupported_format;
    // Valid bits must be a real sample size within the container.
    const u16 valid = wf->wValidBitsPerSample;
    if (valid > bits) return k_audclnt_e_unsupported_format;
    if (valid != 0 && valid != 8 && valid != 16 && valid != 24 && valid != 32)
      return k_audclnt_e_unsupported_format;
    const bool sub_float =
        memcmp(wf->SubFormat, k_subtype_ieee_float, 16) == 0;
    static const u8 k_subtype_pcm[16] = {0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
                                         0x10, 0x00, 0x80, 0x00, 0x00, 0xAA,
                                         0x00, 0x38, 0x9B, 0x71};
    const bool sub_pcm = memcmp(wf->SubFormat, k_subtype_pcm, 16) == 0;
    if (!sub_float && !sub_pcm) return k_audclnt_e_unsupported_format;
    if (sub_float && bits != 32) return k_audclnt_e_unsupported_format;
  }
  return k_s_ok;
}

// Is this format exactly the device mix format (48k stereo float32)?
bool wasapi_is_mix_format(const wave_format_extensible* wf) {
  if (!wf) return false;
  if (wf->wFormatTag == 0xFFFEu) {
    return wf->nChannels == 2 && wf->nSamplesPerSec == 48000 &&
           wf->wBitsPerSample == 32 && wf->nBlockAlign == 8 &&
           memcmp(wf->SubFormat, k_subtype_ieee_float, 16) == 0;
  }
  return wf->wFormatTag == 3 && wf->nChannels == 2 &&
         wf->nSamplesPerSec == 48000 && wf->wBitsPerSample == 32 &&
         wf->nBlockAlign == 8;
}

// ===========================================================================
// IAudioRenderClient / IAudioClock / ISimpleAudioVolume / IAudioStreamVolume
// ===========================================================================

struct wasapi_client;

struct wasapi_render {
  void** vtbl;
  wasapi_client* parent;
};

struct wasapi_clock {
  void** vtbl;
  wasapi_client* parent;
};

struct wasapi_volume {
  void** vtbl;
  wasapi_client* parent;
};

struct wasapi_stream_vol {
  void** vtbl;
  wasapi_client* parent;
};

struct wasapi_client {
  void** vtbl = nullptr;
  i32 refs = 1;
  u32 rate = 48000;
  u32 channels = 2;
  u32 bits_per_sample = 32;
  u32 block_align = 8;
  bool is_float = true;
  u32 buffer_frames = 4800;
  u32 period_ms = 10;
  u32 in_flight_frames = 0;
  u64 last_submit_ns = 0;  // steady-clock timestamp of last ReleaseBuffer
  bool just_submitted = false;
  bool started = false;
  u64 total_frames_written = 0;
  void* event_handle = nullptr;
  u8* mix_buf = nullptr;
  size_t mix_buf_cap = 0;
  i16* pcm16_buf = nullptr;
  size_t pcm16_cap = 0;
  float master_volume = 1.0f;
  int muted = 0;
  float ch_vol[8] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
  u32 stream_flags = 0;
  u32 buffer_outstanding = 0;  // a GetBuffer is awaiting ReleaseBuffer
  u32 obtained_frames = 0;     // frames the outstanding GetBuffer asked for
  wasapi_render render{};
  wasapi_clock clock{};
  wasapi_volume volume{};
  wasapi_stream_vol stream_vol{};
  std::mutex state_mu;
  std::atomic<bool> pump_stop{false};
  std::thread pump_thread;
};

// Frames currently queued in the (virtual) device, decaying at the render
// rate. Caller must hold c->state_mu. Shared by GetCurrentPadding and
// IAudioClock::GetPosition so both agree on what has been played.
u32 wasapi_padding_locked(wasapi_client* c) {
  u32 padding = c->in_flight_frames;
  if (padding > 0 && c->last_submit_ns != 0) {
    const u64 now_ns = (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                           .count();
    const u64 since_ns = now_ns > c->last_submit_ns ? now_ns - c->last_submit_ns : 0;
    const u64 consumed = ((u64)c->rate * since_ns) / 1000000000ULL;
    padding = (u64)padding > consumed ? (u32)((u64)padding - consumed) : 0u;
  }
  return padding;
}

void stop_wasapi_pump(wasapi_client* c) {
  if (!c) return;
  {
    std::lock_guard<std::mutex> lk(c->state_mu);
    c->started = false;
  }
  c->pump_stop.store(true, std::memory_order_release);
  if (c->pump_thread.joinable()) c->pump_thread.join();
}

void start_wasapi_pump(wasapi_client* c) {
  if (!c) return;
  stop_wasapi_pump(c);
  {
    std::lock_guard<std::mutex> lk(c->state_mu);
    c->started = true;
    c->pump_stop.store(false, std::memory_order_release);
  }
  c->pump_thread = std::thread([c]() {
    while (!c->pump_stop.load(std::memory_order_acquire)) {
      u32 step_ms = 10;
      void* ev = nullptr;
      {
        std::lock_guard<std::mutex> lk(c->state_mu);
        if (!c->started) break;
        step_ms = c->period_ms ? c->period_ms : 10u;
        // NOTE: padding decay lives in client_GetCurrentPadding (timestamp-
        // based, consumed on read). The pump only signals the period event;
        // decrementing in_flight_frames here as well double-consumed the
        // queue and collapsed padding to 0 between submits.
        ev = c->event_handle;
      }
      if (ev) trt_SetEvent(ev);
      std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
    }
  });
}

i32 TRT_GUEST_ABI client_QueryInterface(void* self, const void* iid,
                                        void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  // M-02: the old code answered every IID with the client, so a QI for an
  // interface we do not implement handed the caller a vtable it could not
  // use. IUnknown + IAudioClient(+2/+3) only.
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_audio_client, 16) == 0 ||
      memcmp(iid, k_iid_audio_client2, 16) == 0 ||
      memcmp(iid, k_iid_audio_client3, 16) == 0) {
    wasapi_client* c = (wasapi_client*)self;
    ++c->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}

u32 TRT_GUEST_ABI client_AddRef(void* self) {
  wasapi_client* c = (wasapi_client*)self;
  return (u32)++c->refs;
}

u32 TRT_GUEST_ABI client_Release(void* self) {
  wasapi_client* c = (wasapi_client*)self;
  const i32 left = --c->refs;
  if (left <= 0) {
    stop_wasapi_pump(c);
    free(c->mix_buf);
    free(c->pcm16_buf);
    delete c;
    return 0;
  }
  return (u32)left;
}

// Sub-object IUnknown forwarding to parent wasapi_client (M-02: each
// sub-object answers only IUnknown and its own interface).
i32 TRT_GUEST_ABI render_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_render_client, 16) == 0) {
    wasapi_render* r = (wasapi_render*)self;
    ++r->parent->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
i32 TRT_GUEST_ABI clock_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_audio_clock, 16) == 0) {
    wasapi_clock* cl = (wasapi_clock*)self;
    ++cl->parent->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
i32 TRT_GUEST_ABI vol_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_simple_volume, 16) == 0) {
    wasapi_volume* v = (wasapi_volume*)self;
    ++v->parent->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
i32 TRT_GUEST_ABI svol_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_stream_volume, 16) == 0) {
    wasapi_stream_vol* sv = (wasapi_stream_vol*)self;
    ++sv->parent->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
u32 TRT_GUEST_ABI render_AddRef(void* self) {
  return client_AddRef(((wasapi_render*)self)->parent);
}
u32 TRT_GUEST_ABI render_Release(void* self) {
  return client_Release(((wasapi_render*)self)->parent);
}

i32 TRT_GUEST_ABI render_GetBuffer(void* self, u32 num_frames, u8** data_out) {
  if (!data_out) return k_e_invalidarg;
  wasapi_client* c = ((wasapi_render*)self)->parent;
  // AUDCLNT_E_BUFFER_OPERATION_PENDING: a previous GetBuffer has not been
  // released yet (Wine enforces the same one-outstanding rule).
  if (c->buffer_outstanding) return k_audclnt_e_buffer_operation_pending;
  const u32 frames = num_frames ? num_frames : c->buffer_frames;
  if (frames > c->buffer_frames) return k_audclnt_e_buffer_too_large;
  c->buffer_outstanding = 1;
  c->obtained_frames = frames;
  const size_t bytes = (size_t)frames * (size_t)c->block_align;
  if (bytes > c->mix_buf_cap) {
    u8* nb = (u8*)realloc(c->mix_buf, bytes ? bytes : 64);
    if (!nb) {
      c->buffer_outstanding = 0; c->obtained_frames = 0;
      *data_out = nullptr;
      return k_e_outofmemory;
    }
    c->mix_buf = nb;
    c->mix_buf_cap = bytes ? bytes : 64;
  }
  if (bytes) memset(c->mix_buf, 0, bytes);
  *data_out = c->mix_buf;
  return k_s_ok;
}

// Diagnostic: RMS of a guest-written render buffer in its negotiated
// format. Lets a console run separate "the guest wrote zeros" from "the
// bridge zeroed the data" (SILENT flag / mute / master volume 0).
float wasapi_mix_rms(const u8* data, u32 samples, u32 bits, bool is_float) {
  if (!data || !samples) return 0.0f;
  double sum_sq = 0.0;
  if (bits == 16) {
    const i16* s = (const i16*)data;
    for (u32 i = 0; i < samples; ++i) {
      const double v = (double)s[i] / 32768.0;
      sum_sq += v * v;
    }
  } else if (bits == 32 && is_float) {
    const float* s = (const float*)data;
    for (u32 i = 0; i < samples; ++i) {
      const double v = (double)s[i];
      sum_sq += v * v;
    }
  } else if (bits == 32) {
    const i32* s = (const i32*)data;
    for (u32 i = 0; i < samples; ++i) {
      const double v = (double)(s[i] >> 16) / 32768.0;
      sum_sq += v * v;
    }
  } else {
    return 0.0f;
  }
  return (float)sqrt(sum_sq / (double)samples);
}

i32 TRT_GUEST_ABI render_ReleaseBuffer(void* self, u32 num_frames_written,
                                       u32 flags) {
  wasapi_client* c = ((wasapi_render*)self)->parent;
  if (!c->buffer_outstanding) return k_audclnt_e_buffer_operation_pending;
  if (num_frames_written > c->obtained_frames)
    return k_audclnt_e_invalid_size;
  c->buffer_outstanding = 0;
  c->obtained_frames = 0;
  if (num_frames_written > 0 && c->mix_buf) {
    const u32 samples = num_frames_written * c->channels;
    const size_t pcm_bytes = (size_t)samples * sizeof(i16);
    if (pcm_bytes > c->pcm16_cap) {
      i16* np = (i16*)realloc(c->pcm16_buf, pcm_bytes);
      if (np) {
        c->pcm16_buf = np;
        c->pcm16_cap = pcm_bytes;
      }
    }
    if (c->pcm16_buf && pcm_bytes <= c->pcm16_cap) {
      // D-12: 24-bit input used to fall through to the silence branch (and
      // before that, Initialize coerced its bits to 32, so the 6-byte
      // frames were read as 8-byte float/int — garbage). 8-bit was the
      // same. Both now convert honestly. M-01: per-channel stream volume
      // (ch_vol) and the device endpoint volume apply on top of the master.
      const bool silent = (flags & 0x2u /*AUDCLNT_BUFFERFLAGS_SILENT*/) != 0 ||
                          c->muted || g_endpoint_muted ||
                          c->master_volume <= 0.0f || g_endpoint_volume <= 0.0f;
      const float vol = c->master_volume * g_endpoint_volume;
      const u32 nch = c->channels ? c->channels : 2;
      // Unity-audio diagnostic: RMS of what the guest actually wrote, in
      // the negotiated format, before any bridge conversion/zeroing.
      const float mix_rms =
          wasapi_mix_rms(c->mix_buf, samples, c->bits_per_sample, c->is_float);
      if (silent) {
        memset(c->pcm16_buf, 0, pcm_bytes);
      } else if (c->bits_per_sample == 32 && c->is_float) {
        const float* src = (const float*)c->mix_buf;
        for (u32 i = 0; i < samples; ++i) {
          const float v = vol * c->ch_vol[i % nch] *
                          g_endpoint_ch_vol[i % nch];
          float s = src[i] * v;
          if (s > 1.0f) s = 1.0f;
          if (s < -1.0f) s = -1.0f;
          c->pcm16_buf[i] = (i16)(s * 32767.0f);
        }
      } else if (c->bits_per_sample == 16) {
        const i16* src = (const i16*)c->mix_buf;
        for (u32 i = 0; i < samples; ++i) {
          const float v = vol * c->ch_vol[i % nch] *
                          g_endpoint_ch_vol[i % nch];
          c->pcm16_buf[i] = (i16)((float)src[i] * v);
        }
      } else if (c->bits_per_sample == 32 && !c->is_float) {
        const i32* src = (const i32*)c->mix_buf;
        for (u32 i = 0; i < samples; ++i) {
          const float v = vol * c->ch_vol[i % nch] *
                          g_endpoint_ch_vol[i % nch];
          c->pcm16_buf[i] = (i16)((float)(src[i] >> 16) * v);
        }
      } else if (c->bits_per_sample == 24 && !c->is_float) {
        // 24-bit little-endian int: top 16 bits carry the sample.
        const u8* src = c->mix_buf;
        for (u32 i = 0; i < samples; ++i) {
          const float v = vol * c->ch_vol[i % nch] *
                          g_endpoint_ch_vol[i % nch];
          const i32 s24 = (i32)((u32)src[i * 3] |
                                ((u32)src[i * 3 + 1] << 8) |
                                ((u32)(signed char)src[i * 3 + 2] << 16));
          c->pcm16_buf[i] = (i16)((float)(s24 >> 8) * v);
        }
      } else if (c->bits_per_sample == 8 && !c->is_float) {
        // 8-bit unsigned: 128 is silence.
        const u8* src = c->mix_buf;
        for (u32 i = 0; i < samples; ++i) {
          const float v = vol * c->ch_vol[i % nch] *
                          g_endpoint_ch_vol[i % nch];
          c->pcm16_buf[i] = (i16)(((i32)src[i] - 128) * 256.0f * v);
        }
      } else {
        memset(c->pcm16_buf, 0, pcm_bytes);
      }

      // Log pre- vs post-conversion RMS: mix_rms > 0 with pcm_rms == 0
      // means the bridge zeroed real guest audio (SILENT flag / mute /
      // volume 0); mix_rms == 0 means the guest itself wrote silence.
      const float pcm_rms =
          wasapi_mix_rms((const u8*)c->pcm16_buf, samples, 16, false);
      {
        static std::atomic<unsigned> release_logs{0};
        const unsigned n =
            release_logs.fetch_add(1, std::memory_order_relaxed);
        if (n < 8 || n % 500 == 0) {
          char line[224];
          snprintf(line, sizeof(line),
                   "wasapi: ReleaseBuffer frames=%u flags=0x%x mute=%d "
                   "vol=%.3f mix_rms=%.5f pcm_rms=%.5f",
                   num_frames_written, flags, c->muted, vol, mix_rms,
                   pcm_rms);
          wasapilog::line(line);
        }
      }

      if (!trt_audio_submit_voice((u64)(uintptr_t)c | 0x5741000000000000ULL,
                                  c->pcm16_buf, (u32)pcm_bytes, c->rate,
                                  c->channels, 2, 0, 1.0f)) {
        void (*submit)(const void*, u32, u32, u32, u32, void*) = nullptr;
        void* user = nullptr;
        trt_audio_get_hooks(&submit, &user);
        if (submit) {
          submit(c->pcm16_buf, (u32)pcm_bytes, c->rate, c->channels, 2, user);
        }
      }
    }
    std::lock_guard<std::mutex> lk(c->state_mu);
    c->total_frames_written += num_frames_written;
    const u32 sum = c->in_flight_frames + num_frames_written;
    c->in_flight_frames = sum <= c->buffer_frames ? sum : c->buffer_frames;
    c->last_submit_ns =
        (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count();
    c->just_submitted = true;
  }
  void* ev = nullptr;
  {
    std::lock_guard<std::mutex> lk(c->state_mu);
    ev = c->event_handle;
  }
  if (ev) trt_SetEvent(ev);
  return k_s_ok;
}

void* k_render_vtbl[5] = {
    (void*)&render_QI,        (void*)&render_AddRef,
    (void*)&render_Release,   (void*)&render_GetBuffer,
    (void*)&render_ReleaseBuffer,
};

// IAudioClock
i32 TRT_GUEST_ABI clock_GetFrequency(void* self, u64* freq) {
  if (!freq) return k_e_invalidarg;
  wasapi_client* c = ((wasapi_clock*)self)->parent;
  *freq = (u64)c->rate * (u64)c->block_align;
  return k_s_ok;
}
i32 TRT_GUEST_ABI clock_GetPosition(void* self, u64* pos, u64* qpc_pos) {
  if (!pos) return k_e_invalidarg;
  wasapi_client* c = ((wasapi_clock*)self)->parent;
  u64 played_frames = 0;
  {
    std::lock_guard<std::mutex> lk(c->state_mu);
    // D-03: the position is what has been PLAYED, not what was written —
    // written minus the frames still queued in the device.
    const u32 padding = wasapi_padding_locked(c);
    played_frames = c->total_frames_written > padding
                        ? c->total_frames_written - padding
                        : 0;
  }
  *pos = played_frames * (u64)c->block_align;
  if (qpc_pos) {
    // QPC ticks are steady-clock nanoseconds in Tiramisu (QPC frequency
    // 1e9, see trt_QueryPerformanceCounter) — never 0.
    *qpc_pos = (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count();
  }
  return k_s_ok;
}
i32 TRT_GUEST_ABI clock_GetCharacteristics(void* self, u32* chars) {
  (void)self;
  if (!chars) return k_e_invalidarg;
  // AUDIOCLOCK_CHARACTERISTIC_FIXED_FREQ: this clock's frequency never
  // changes (rate * block_align).
  *chars = 1u;
  return k_s_ok;
}

void* k_clock_vtbl[6] = {
    (void*)&clock_QI,           (void*)&render_AddRef,
    (void*)&render_Release,     (void*)&clock_GetFrequency,
    (void*)&clock_GetPosition,  (void*)&clock_GetCharacteristics,
};

// ISimpleAudioVolume
i32 TRT_GUEST_ABI vol_SetMasterVolume(void* self, float level,
                                      const void* ctx) {
  (void)ctx;
  wasapi_client* c = ((wasapi_volume*)self)->parent;
  c->master_volume = level < 0.0f ? 0.0f : (level > 1.0f ? 1.0f : level);
  if (c->master_volume <= 0.0f) {
    wasapilog::line(
        "wasapi: ISimpleAudioVolume::SetMasterVolume(0) - guest muted stream");
  }
  return k_s_ok;
}
i32 TRT_GUEST_ABI vol_GetMasterVolume(void* self, float* level) {
  if (!level) return k_e_invalidarg;
  *level = ((wasapi_volume*)self)->parent->master_volume;
  return k_s_ok;
}
i32 TRT_GUEST_ABI vol_SetMute(void* self, int mute, const void* ctx) {
  (void)ctx;
  ((wasapi_volume*)self)->parent->muted = mute;
  if (mute) {
    wasapilog::line(
        "wasapi: ISimpleAudioVolume::SetMute(1) - guest muted stream");
  }
  return k_s_ok;
}
i32 TRT_GUEST_ABI vol_GetMute(void* self, int* mute) {
  if (!mute) return k_e_invalidarg;
  *mute = ((wasapi_volume*)self)->parent->muted;
  return k_s_ok;
}

void* k_vol_vtbl[7] = {
    (void*)&vol_QI,              (void*)&render_AddRef,
    (void*)&render_Release,      (void*)&vol_SetMasterVolume,
    (void*)&vol_GetMasterVolume, (void*)&vol_SetMute,
    (void*)&vol_GetMute,
};

// IAudioStreamVolume
i32 TRT_GUEST_ABI svol_GetChannelCount(void* self, u32* count) {
  if (!count) return k_e_invalidarg;
  *count = ((wasapi_stream_vol*)self)->parent->channels;
  return k_s_ok;
}
i32 TRT_GUEST_ABI svol_SetChannelVolume(void* self, u32 idx, float level) {
  wasapi_client* c = ((wasapi_stream_vol*)self)->parent;
  if (idx >= c->channels || idx >= 8) return k_e_invalidarg;
  c->ch_vol[idx] = !(level > 0.0f) ? 0.0f : (level > 1.0f ? 1.0f : level);
  return k_s_ok;
}
i32 TRT_GUEST_ABI svol_GetChannelVolume(void* self, u32 idx, float* level) {
  wasapi_client* c = ((wasapi_stream_vol*)self)->parent;
  if (!level) return k_e_invalidarg;
  if (idx >= c->channels || idx >= 8) return k_e_invalidarg;
  *level = c->ch_vol[idx];
  return k_s_ok;
}
i32 TRT_GUEST_ABI svol_SetAllVolumes(void* self, u32 count,
                                     const float* volumes) {
  wasapi_client* c = ((wasapi_stream_vol*)self)->parent;
  if (!volumes) return k_e_invalidarg;
  if (count != c->channels) return k_e_invalidarg;
  for (u32 i = 0; i < count && i < 8; ++i)
    c->ch_vol[i] = volumes[i] < 0.0f ? 0.0f : volumes[i];
  return k_s_ok;
}
i32 TRT_GUEST_ABI svol_GetAllVolumes(void* self, u32 count, float* volumes) {
  wasapi_client* c = ((wasapi_stream_vol*)self)->parent;
  if (!volumes) return k_e_invalidarg;
  for (u32 i = 0; i < count; ++i)
    volumes[i] = (i < c->channels && i < 8) ? c->ch_vol[i] : 1.0f;
  return k_s_ok;
}

void* k_svol_vtbl[8] = {
    (void*)&svol_QI,              (void*)&render_AddRef,
    (void*)&render_Release,       (void*)&svol_GetChannelCount,
    (void*)&svol_SetChannelVolume, (void*)&svol_GetChannelVolume,
    (void*)&svol_SetAllVolumes,    (void*)&svol_GetAllVolumes,
};

// IAudioClient methods
i32 TRT_GUEST_ABI client_Initialize(void* self, u32 share_mode,
                                    u32 stream_flags, i64 hns_buffer_duration,
                                    i64 hns_periodicity, const void* format,
                                    const void* session_guid) {
  (void)session_guid;
  wasapi_client* c = (wasapi_client*)self;
  if (share_mode != 0 && share_mode != 1) return k_e_invalidarg;
  // Wine adjust_timing: nonzero periodicity is accepted at/above the
  // 3 ms minimum device period; below it is INVALID_DEVICE_PERIOD.
  if (hns_periodicity != 0 && hns_periodicity < 30000)
    return k_audclnt_e_invalid_device_period;
  u32 rate = c->rate;
  u32 channels = c->channels;
  u32 bits_per_sample = c->bits_per_sample;
  bool is_float = c->is_float;
  if (format) {
    const auto* wf = static_cast<const wave_format_extensible*>(format);
    const i32 valid = wasapi_validate_format(wf);
    if (valid != k_s_ok) return valid;
    if (share_mode == 1 && !wasapi_is_mix_format(wf))
      return k_audclnt_e_unsupported_format;
    rate = wf->nSamplesPerSec;
    channels = wf->nChannels;
    bits_per_sample = wf->wBitsPerSample;
    if (wf->wFormatTag == 3 /*WAVE_FORMAT_IEEE_FLOAT*/) {
      is_float = true;
    } else if (wf->wFormatTag == 1 /*WAVE_FORMAT_PCM*/) {
      is_float = false;
    } else if (wf->wFormatTag == 0xFFFEu) {
      is_float = memcmp(wf->SubFormat, k_subtype_ieee_float, 16) == 0;
    }
  }
  // D-12: the old code silently kept 32-bit defaults for 24/8-bit formats
  // and then read the guest's 24-bit frames as 32-bit — garbage/silence.
  // The format's own bits now drive the container (24 -> 3 bytes/sample).
  const u32 block_align = channels * (bits_per_sample / 8);
  // Clamp in time units before multiplying by the sample rate. The mixer
  // stages a short software buffer, so a nonsensical duration must never
  // wrap the frame count or request gigabytes of PCM storage.
  constexpr i64 k_hns_per_second = 10000000;
  constexpr i64 k_max_buffer_duration = 2 * k_hns_per_second;
  i64 duration = hns_buffer_duration;
  if (duration <= 0) {
    const int ms = trt_settings_audio_buffer_ms ? trt_settings_audio_buffer_ms() : 0;
    duration = static_cast<i64>(ms > 0 ? ms : 100) * 10000;
  }
  if (duration > k_max_buffer_duration) duration = k_max_buffer_duration;
  const u32 frames = static_cast<u32>(duration * rate / k_hns_per_second);
  const u32 buffer_frames = frames >= 1024 ? frames : 4800;
  const size_t bytes = static_cast<size_t>(buffer_frames) * block_align;
  auto* mix = static_cast<u8*>(calloc(1, bytes));
  if (!mix) return k_e_outofmemory;

  free(c->mix_buf);
  c->mix_buf = mix;
  c->mix_buf_cap = bytes;
  c->rate = rate;
  c->channels = channels;
  c->bits_per_sample = bits_per_sample;
  c->block_align = block_align;
  c->is_float = is_float;
  c->buffer_frames = buffer_frames;
  c->stream_flags = stream_flags;
  c->in_flight_frames = 0;
  c->total_frames_written = 0;
  c->last_submit_ns = 0;
  c->just_submitted = false;
  c->buffer_outstanding = 0;
  c->obtained_frames = 0;
  if (c->event_handle) trt_SetEvent(c->event_handle);
  char buf[160];
  snprintf(buf, sizeof(buf),
           "wasapi: IAudioClient::Initialize(rate=%u ch=%u bits=%u float=%d "
           "frames=%u) -> S_OK",
           c->rate, c->channels, c->bits_per_sample, c->is_float ? 1 : 0,
           c->buffer_frames);
  wasapilog::line(buf);
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_GetBufferSize(void* self, u32* out_frames) {
  if (!out_frames) return k_e_invalidarg;
  *out_frames = ((wasapi_client*)self)->buffer_frames;
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_GetStreamLatency(void* self, i64* out_lat) {
  wasapi_client* c = (wasapi_client*)self;
  if (!out_lat) return k_e_invalidarg;
  // Latency = the buffer duration (frames/rate) + one device period.
  // The old hardcoded 10 ms understated our 100 ms buffer tenfold.
  const i64 buf_hns = c->rate
                          ? (i64)c->buffer_frames * 10000000LL / (i64)c->rate
                          : 1000000LL;
  *out_lat = buf_hns + 100000;
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_GetCurrentPadding(void* self, u32* out_padding) {
  if (!out_padding) return k_e_invalidarg;
  wasapi_client* c = (wasapi_client*)self;
  // Real-time consumption model: padding is the frames currently queued in
  // the (virtual) device, decaying at the render rate — exactly what the
  // real device does. Godot's WASAPI thread paces itself SOLELY on this
  // value (4.3 audio_driver_wasapi.cpp: write only when
  // buffer_size - padding > 0, sleep 1ms only when it wrote nothing), so a
  // padding that collapses to 0 on read made the guest write full-buffers
  // back-to-back forever: the 97%-CPU mix storm that held the CS and wedged
  // the boot. Reading padding must not consume state (real WASAPI is not
  // destructive here either); the pump thread's decay + a timestamp-based
  // floor keep it honest between reads.
  std::lock_guard<std::mutex> lk(c->state_mu);
  *out_padding = wasapi_padding_locked(c);
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_IsFormatSupported(void* self, u32 share_mode,
                                           const void* format,
                                           void** closest_match) {
  (void)self;
  if (closest_match) *closest_match = nullptr;
  if (!format) return k_e_invalidarg;
  if (share_mode != 0 && share_mode != 1) return k_e_invalidarg;
  const auto* wf = static_cast<const wave_format_extensible*>(format);
  const i32 valid = wasapi_validate_format(wf);
  if (valid != k_s_ok) return valid;
  if (wasapi_is_mix_format(wf)) return k_s_ok;
  if (share_mode == 0) {
    // Shared mode: a valid non-mix format is convertible — S_FALSE with
    // the mix format as the closest match (Wine/mmdevapi behaviour).
    if (closest_match) *closest_match = alloc_mix_format();
    return k_s_false;
  }
  // Exclusive mode: only the mix format is supported.
  return k_audclnt_e_unsupported_format;
}

i32 TRT_GUEST_ABI client_GetMixFormat(void* self, void** out_format) {
  (void)self;
  if (!out_format) return k_e_invalidarg;
  wave_format_extensible* fmt = alloc_mix_format();
  if (!fmt) return k_e_outofmemory;
  *out_format = fmt;
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_GetDevicePeriod(void* self, i64* def_period,
                                         i64* min_period) {
  (void)self;
  if (def_period) *def_period = 100000;  // 10 ms
  if (min_period) *min_period = 30000;   // 3 ms
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_Start(void* self) {
  wasapi_client* c = (wasapi_client*)self;
  start_wasapi_pump(c);
  if (c->event_handle) trt_SetEvent(c->event_handle);
  wasapilog::line("wasapi: IAudioClient::Start -> S_OK");
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_Stop(void* self) {
  wasapi_client* c = (wasapi_client*)self;
  stop_wasapi_pump(c);
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_Reset(void* self) {
  wasapi_client* c = (wasapi_client*)self;
  std::lock_guard<std::mutex> lk(c->state_mu);
  c->in_flight_frames = 0;
  c->just_submitted = false;
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_SetEventHandle(void* self, void* event_handle) {
  wasapi_client* c = (wasapi_client*)self;
  {
    std::lock_guard<std::mutex> lk(c->state_mu);
    c->event_handle = event_handle;
  }
  if (event_handle) trt_SetEvent(event_handle);
  return k_s_ok;
}

i32 TRT_GUEST_ABI client_GetService(void* self, const void* riid, void** ppv) {
  if (!riid || !ppv) return k_e_invalidarg;
  *ppv = nullptr;
  wasapi_client* c = (wasapi_client*)self;
  if (memcmp(riid, k_iid_render_client, 16) == 0) {
    ++c->refs;
    *ppv = &c->render;
    return k_s_ok;
  }
  if (memcmp(riid, k_iid_audio_clock, 16) == 0) {
    ++c->refs;
    *ppv = &c->clock;
    return k_s_ok;
  }
  if (memcmp(riid, k_iid_simple_volume, 16) == 0) {
    ++c->refs;
    *ppv = &c->volume;
    return k_s_ok;
  }
  if (memcmp(riid, k_iid_stream_volume, 16) == 0) {
    ++c->refs;
    *ppv = &c->stream_vol;
    return k_s_ok;
  }
  wasapilog::line("wasapi: IAudioClient::GetService unknown IID -> E_NOINTERFACE");
  return k_e_nointerface;
}

// IAudioClient2 / IAudioClient3 extra methods
i32 TRT_GUEST_ABI client_IsOffloadCapable(void* self, int category,
                                          int* offload) {
  (void)self;
  (void)category;
  if (offload) *offload = 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI client_SetClientProperties(void* self, const void* props) {
  (void)self;
  (void)props;
  return k_s_ok;
}
i32 TRT_GUEST_ABI client_GetBufferSizeLimits(void* self, const void* fmt,
                                             int event_driven, i64* min_dur,
                                             i64* max_dur) {
  (void)self;
  (void)fmt;
  (void)event_driven;
  if (min_dur) *min_dur = 30000;
  if (max_dur) *max_dur = 1000000;
  return k_s_ok;
}
i32 TRT_GUEST_ABI client_GetSharedModeEnginePeriod(void* self, const void* fmt,
                                                   u32* def_frames,
                                                   u32* fund_frames,
                                                   u32* min_frames,
                                                   u32* max_frames) {
  (void)self;
  (void)fmt;
  if (def_frames) *def_frames = 480;
  if (fund_frames) *fund_frames = 48;
  if (min_frames) *min_frames = 480;
  if (max_frames) *max_frames = 480;
  return k_s_ok;
}
i32 TRT_GUEST_ABI client_GetCurrentSharedModeEnginePeriod(void* self,
                                                          void** fmt,
                                                          u32* cur_frames) {
  (void)self;
  if (fmt) *fmt = alloc_mix_format();
  if (cur_frames) *cur_frames = 480;
  return k_s_ok;
}
i32 TRT_GUEST_ABI client_InitializeSharedAudioStream(void* self, u32 flags,
                                                     u32 period_frames,
                                                     const void* fmt,
                                                     const void* session_guid) {
  (void)period_frames;
  return client_Initialize(self, 0, flags, 100000, 0, fmt, session_guid);
}

void* k_client_vtbl[21] = {
    (void*)&client_QueryInterface,
    (void*)&client_AddRef,
    (void*)&client_Release,
    (void*)&client_Initialize,
    (void*)&client_GetBufferSize,
    (void*)&client_GetStreamLatency,
    (void*)&client_GetCurrentPadding,
    (void*)&client_IsFormatSupported,
    (void*)&client_GetMixFormat,
    (void*)&client_GetDevicePeriod,
    (void*)&client_Start,
    (void*)&client_Stop,
    (void*)&client_Reset,
    (void*)&client_SetEventHandle,
    (void*)&client_GetService,
    (void*)&client_IsOffloadCapable,
    (void*)&client_SetClientProperties,
    (void*)&client_GetBufferSizeLimits,
    (void*)&client_GetSharedModeEnginePeriod,
    (void*)&client_GetCurrentSharedModeEnginePeriod,
    (void*)&client_InitializeSharedAudioStream,
};

wasapi_client* alloc_client(void) {
  wasapi_client* c = new wasapi_client();
  c->vtbl = k_client_vtbl;
  c->refs = 1;
  c->rate = 48000;
  c->channels = 2;
  c->bits_per_sample = 32;
  c->block_align = 8;
  c->is_float = true;
  c->buffer_frames = 4800;
  c->period_ms = 10;
  c->master_volume = 1.0f;
  c->render = {k_render_vtbl, c};
  c->clock = {k_clock_vtbl, c};
  c->volume = {k_vol_vtbl, c};
  c->stream_vol = {k_svol_vtbl, c};
  return c;
}

// ===========================================================================
// ISpatialAudioClient / ISpatialAudioObjectRenderStream / ISpatialAudioObject
// (spatialaudioclient.h; IID/vtable layout verified against the mingw-w64
// spatialaudioclient.h on mineplex, which mirrors the Windows SDK header).
//
// Why: The Last of Us Part I (51 telemetry records) reaches first_frame,
// then NCA::System::Initialize() dies with "Couldn't activate
// SpatialAudioClient" because dev_Activate answered E_NOINTERFACE for
// IID_ISpatialAudioClient. This is a real implementation, not a success
// stub: spatial objects carry position/volume, Begin/EndUpdatingAudioObjects
// enforces the documented lifecycle (out-of-order and resources-invalidated
// errors included), and EndUpdating mixes every object that supplied a
// buffer this pass -- equal-power pan from azimuth, inverse distance gain
// past 1 m, static-bed downmix coefficients -- into the same stereo PCM16
// voice sink the WASAPI render path submits to (trt_audio_submit_voice,
// endpoint volume/mute applied). The host output is stereo, so the native
// static mask is a 7.1 bed and dynamic objects are panned, not HRTF'd;
// that is stated plainly here rather than faked as spatial rendering.
// ===========================================================================

// IID_ISpatialAudioClient: {BBF8E066-AAAA-49BE-9A4D-FD2A858EA27F}
constexpr u8 k_iid_spatial_client[16] = {0x66, 0xE0, 0xF8, 0xBB, 0xAA, 0xAA,
                                         0xBE, 0x49, 0x9A, 0x4D, 0xFD, 0x2A,
                                         0x85, 0x8E, 0xA2, 0x7F};
// IID_IAudioFormatEnumerator: {DCDAA858-895A-4A22-A5EB-67BDA506096D}
constexpr u8 k_iid_format_enumerator[16] = {0x58, 0xA8, 0xDA, 0xDC, 0x5A, 0x89,
                                            0x22, 0x4A, 0xA5, 0xEB, 0x67, 0xBD,
                                            0xA5, 0x06, 0x09, 0x6D};
// IID_ISpatialAudioObject: {DDE28967-521B-46E5-8F00-BD6F2BC8AB1D}
constexpr u8 k_iid_spatial_object[16] = {0x67, 0x89, 0xE2, 0xDD, 0x1B, 0x52,
                                         0xE5, 0x46, 0x8F, 0x00, 0xBD, 0x6F,
                                         0x2B, 0xC8, 0xAB, 0x1D};
// IID_ISpatialAudioObjectBase: {CCE0B8F2-8D4D-4EFB-A8CF-3D6ECF1C30E0}
constexpr u8 k_iid_spatial_object_base[16] = {0xF2, 0xB8, 0xE0, 0xCC, 0x4D, 0x8D,
                                              0xFB, 0x4E, 0xA8, 0xCF, 0x3D, 0x6E,
                                              0xCF, 0x1C, 0x30, 0xE0};
// IID_ISpatialAudioObjectRenderStream: {BAB5F473-B423-477B-85F5-B5A332A04153}
constexpr u8 k_iid_spatial_stream[16] = {0x73, 0xF4, 0xB5, 0xBA, 0x23, 0xB4,
                                         0x7B, 0x47, 0x85, 0xF5, 0xB5, 0xA3,
                                         0x32, 0xA0, 0x41, 0x53};
// IID_ISpatialAudioObjectRenderStreamBase:
// {FEAAF403-C1D8-450D-AA05-E0CCEE7502A8}
constexpr u8 k_iid_spatial_stream_base[16] = {0x03, 0xF4, 0xAA, 0xFE, 0xD8, 0xC1,
                                              0x0D, 0x45, 0xAA, 0x05, 0xE0, 0xCC,
                                              0xEE, 0x75, 0x02, 0xA8};

// SPTLAUDCLNT_E_* = AUDCLNT_ERR(0x100..) = 0x88890100..
constexpr i32 k_sptl_e_out_of_order = (i32)0x88890101u;
constexpr i32 k_sptl_e_resources_invalidated = (i32)0x88890102u;
constexpr i32 k_sptl_e_no_more_objects = (i32)0x88890103u;
constexpr i32 k_sptl_e_stream_not_available = (i32)0x88890107u;
constexpr i32 k_sptl_e_static_not_available = (i32)0x8889010Bu;
constexpr i32 k_sptl_e_object_already_active = (i32)0x8889010Cu;

// AudioObjectType bits (spatialaudioclient.h).
constexpr u32 k_aot_dynamic = 0x00000001u;
constexpr u32 k_aot_front_left = 0x00000002u;
constexpr u32 k_aot_front_right = 0x00000004u;
constexpr u32 k_aot_front_center = 0x00000008u;
constexpr u32 k_aot_low_frequency = 0x00000010u;
constexpr u32 k_aot_side_left = 0x00000020u;
constexpr u32 k_aot_side_right = 0x00000040u;
constexpr u32 k_aot_back_left = 0x00000080u;
constexpr u32 k_aot_back_right = 0x00000100u;
constexpr u32 k_aot_top_front_left = 0x00000200u;
constexpr u32 k_aot_top_front_right = 0x00000400u;
constexpr u32 k_aot_top_back_left = 0x00000800u;
constexpr u32 k_aot_top_back_right = 0x00001000u;
constexpr u32 k_aot_bottom_front_left = 0x00002000u;
constexpr u32 k_aot_bottom_front_right = 0x00004000u;
constexpr u32 k_aot_bottom_back_left = 0x00008000u;
constexpr u32 k_aot_bottom_back_right = 0x00010000u;
constexpr u32 k_aot_back_center = 0x00020000u;
// Native bed: 7.1 (front L/R/C, LFE, side L/R, back L/R) downmixed to the
// stereo host output. Height/bottom channels are not advertised.
constexpr u32 k_spatial_native_static_mask =
    k_aot_front_left | k_aot_front_right | k_aot_front_center |
    k_aot_low_frequency | k_aot_side_left | k_aot_side_right |
    k_aot_back_left | k_aot_back_right;
constexpr u32 k_spatial_max_dynamic = 64;
constexpr u32 k_spatial_period_ms = 10;

struct spatial_stream;
struct spatial_object;

struct spatial_client {
  void** vtbl = nullptr;
  i32 refs = 1;
};

struct spatial_fmt_enum {
  void** vtbl = nullptr;
  i32 refs = 1;
};

// Stream sub-objects (IAudioClock / ISimpleAudioVolume via GetService).
struct spatial_sub {
  void** vtbl;
  spatial_stream* parent;
};

struct spatial_stream {
  void** vtbl = nullptr;
  i32 refs = 1;
  spatial_client* client = nullptr;  // holds a ref
  u32 rate = 48000;
  u32 channels = 1;
  u32 bits_per_sample = 32;
  u32 block_align = 4;
  bool is_float = true;
  u32 frames_per_buffer = 480;  // 10 ms at the object rate
  u32 static_mask = 0;
  u32 max_dynamic = 0;
  void* event_handle = nullptr;
  void* notify_object = nullptr;  // stored, never called: our available
                                  // dynamic count never changes, so the
                                  // documented change notification never
                                  // becomes due.
  bool started = false;
  bool updating = false;
  float master_volume = 1.0f;
  int muted = 0;
  u64 total_frames_mixed = 0;
  std::vector<spatial_object*> objects;
  spatial_sub clock{};
  spatial_sub volume{};
  std::mutex mu;
  std::atomic<bool> pump_stop{false};
  std::thread pump_thread;
};

struct spatial_object {
  void** vtbl = nullptr;
  i32 refs = 1;
  spatial_stream* stream = nullptr;  // holds a ref
  u32 type = k_aot_dynamic;
  float x = 0.0f, y = 0.0f, z = -1.0f;  // listener faces -z
  float volume = 1.0f;
  bool active = false;   // GetBuffer called at least once, not yet ended
  bool ended = false;    // SetEndOfStream (explicit or implicit)
  bool got_buffer = false;  // GetBuffer called in the current pass
  u32 valid_frames = 0;     // frames to mix (SetEndOfStream may shorten)
  u8* buffer = nullptr;
  size_t buffer_cap = 0;
};

bool spatial_is_single_static_type(u32 type) {
  return type != 0 && (type & (type - 1)) == 0 && type != k_aot_dynamic &&
         type <= k_aot_back_center;
}

// Unit direction for a static channel (x right, y up, z back).
bool spatial_static_position(u32 type, float* x, float* y, float* z) {
  const float d = 0.70710678f;
  switch (type) {
    case k_aot_front_left: *x = -d; *y = 0; *z = -d; return true;
    case k_aot_front_right: *x = d; *y = 0; *z = -d; return true;
    case k_aot_front_center: *x = 0; *y = 0; *z = -1.0f; return true;
    case k_aot_low_frequency: *x = 0; *y = 0; *z = 0; return true;
    case k_aot_side_left: *x = -1.0f; *y = 0; *z = 0; return true;
    case k_aot_side_right: *x = 1.0f; *y = 0; *z = 0; return true;
    case k_aot_back_left: *x = -d; *y = 0; *z = d; return true;
    case k_aot_back_right: *x = d; *y = 0; *z = d; return true;
    case k_aot_top_front_left: *x = -0.5f; *y = d; *z = -0.5f; return true;
    case k_aot_top_front_right: *x = 0.5f; *y = d; *z = -0.5f; return true;
    case k_aot_top_back_left: *x = -0.5f; *y = d; *z = 0.5f; return true;
    case k_aot_top_back_right: *x = 0.5f; *y = d; *z = 0.5f; return true;
    case k_aot_bottom_front_left: *x = -0.5f; *y = -d; *z = -0.5f; return true;
    case k_aot_bottom_front_right: *x = 0.5f; *y = -d; *z = -0.5f; return true;
    case k_aot_bottom_back_left: *x = -0.5f; *y = -d; *z = 0.5f; return true;
    case k_aot_bottom_back_right: *x = 0.5f; *y = -d; *z = 0.5f; return true;
    case k_aot_back_center: *x = 0; *y = 0; *z = 1.0f; return true;
    default: return false;
  }
}

// Stereo downmix coefficients for a static bed channel.
void spatial_static_gains(u32 type, float* gl, float* gr) {
  const float d = 0.70710678f;
  switch (type) {
    case k_aot_front_left: *gl = 1.0f; *gr = 0.0f; break;
    case k_aot_front_right: *gl = 0.0f; *gr = 1.0f; break;
    case k_aot_front_center: *gl = d; *gr = d; break;
    case k_aot_low_frequency: *gl = 0.5f; *gr = 0.5f; break;
    case k_aot_side_left: *gl = 0.9f; *gr = 0.1f; break;
    case k_aot_side_right: *gl = 0.1f; *gr = 0.9f; break;
    case k_aot_back_left: *gl = 0.8f; *gr = 0.2f; break;
    case k_aot_back_right: *gl = 0.2f; *gr = 0.8f; break;
    case k_aot_back_center: *gl = 0.5f; *gr = 0.5f; break;
    default: {
      // Height/bottom channels (not in the native mask): pan by azimuth.
      float px = 0, py = 0, pz = -1.0f;
      spatial_static_position(type, &px, &py, &pz);
      const float pan = px < -1.0f ? -1.0f : (px > 1.0f ? 1.0f : px);
      const float angle = (pan + 1.0f) * 0.78539816f;  // (pan+1)*pi/4
      *gl = cosf(angle) * 0.8f;
      *gr = sinf(angle) * 0.8f;
      break;
    }
  }
}

// Dynamic-object stereo gains: equal-power pan from azimuth (x/z plane),
// unity gain within 1 m, inverse-distance beyond it. Height (y) does not
// change the stereo image; it is part of the distance.
void spatial_dynamic_gains(const spatial_object* o, float* gl, float* gr) {
  const float horiz = sqrtf(o->x * o->x + o->z * o->z);
  const float pan = horiz > 1e-6f ? o->x / horiz : 0.0f;
  const float angle = (pan + 1.0f) * 0.78539816f;  // (pan+1)*pi/4
  const float dist = sqrtf(o->x * o->x + o->y * o->y + o->z * o->z);
  const float dist_gain = dist > 1.0f ? 1.0f / dist : 1.0f;
  *gl = cosf(angle) * dist_gain;
  *gr = sinf(angle) * dist_gain;
}

// Decode one sample (index into the interleaved object buffer) to float.
float spatial_decode_sample(const u8* buf, u32 idx, u32 bits, bool is_float) {
  if (bits == 32 && is_float) return ((const float*)buf)[idx];
  if (bits == 16) return (float)((const i16*)buf)[idx] / 32768.0f;
  if (bits == 32) return (float)(((const i32*)buf)[idx] >> 16) / 32768.0f;
  if (bits == 24) {
    const u8* s = buf + (size_t)idx * 3;
    const i32 s24 = (i32)((u32)s[0] | ((u32)s[1] << 8) |
                          ((u32)(signed char)s[2] << 16));
    return (float)(s24 >> 8) / 32768.0f;
  }
  if (bits == 8) return (float)((i32)buf[idx] - 128) / 128.0f;
  return 0.0f;
}

bool spatial_format_supported(const wave_format_extensible* wf) {
  if (wasapi_validate_format(wf) != k_s_ok) return false;
  // Spatial objects are mono; a stereo object format is mixed down.
  return wf->nChannels >= 1 && wf->nChannels <= 2;
}

u32 spatial_frames_for_rate(u32 rate) {
  const u32 frames = rate * k_spatial_period_ms / 1000;
  return frames ? frames : 480;
}

// ---- ISpatialAudioObject ----
u32 TRT_GUEST_ABI spatial_stream_AddRef(void* self);
u32 TRT_GUEST_ABI spatial_stream_Release(void* self);

i32 TRT_GUEST_ABI spatial_object_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_spatial_object, 16) == 0 ||
      memcmp(iid, k_iid_spatial_object_base, 16) == 0) {
    ++((spatial_object*)self)->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
u32 TRT_GUEST_ABI spatial_object_AddRef(void* self) {
  return (u32)++((spatial_object*)self)->refs;
}
u32 TRT_GUEST_ABI spatial_object_Release(void* self) {
  spatial_object* o = (spatial_object*)self;
  const i32 left = --o->refs;
  if (left > 0) return (u32)left;
  spatial_stream* s = o->stream;
  if (s) {
    std::lock_guard<std::mutex> lk(s->mu);
    for (size_t i = 0; i < s->objects.size(); ++i) {
      if (s->objects[i] == o) {
        s->objects[i] = s->objects.back();
        s->objects.pop_back();
        break;
      }
    }
  }
  free(o->buffer);
  delete o;
  if (s) spatial_stream_Release(s);
  return 0;
}
i32 TRT_GUEST_ABI spatial_object_GetBuffer(void* self, u8** buffer,
                                           u32* buffer_length) {
  spatial_object* o = (spatial_object*)self;
  if (!buffer || !buffer_length) return k_e_invalidarg;
  *buffer = nullptr;
  *buffer_length = 0;
  spatial_stream* s = o->stream;
  std::lock_guard<std::mutex> lk(s->mu);
  if (o->ended) return k_sptl_e_resources_invalidated;
  if (!s->updating) return k_sptl_e_out_of_order;
  const size_t bytes = (size_t)s->frames_per_buffer * s->block_align;
  if (bytes > o->buffer_cap) {
    u8* nb = (u8*)realloc(o->buffer, bytes);
    if (!nb) return k_e_outofmemory;
    o->buffer = nb;
    o->buffer_cap = bytes;
  }
  memset(o->buffer, 0, bytes);
  o->active = true;
  o->got_buffer = true;
  o->valid_frames = s->frames_per_buffer;
  *buffer = o->buffer;
  *buffer_length = (u32)bytes;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_object_SetEndOfStream(void* self, u32 frame_count) {
  spatial_object* o = (spatial_object*)self;
  spatial_stream* s = o->stream;
  std::lock_guard<std::mutex> lk(s->mu);
  if (o->ended) return k_sptl_e_resources_invalidated;
  o->valid_frames =
      frame_count < s->frames_per_buffer ? frame_count : s->frames_per_buffer;
  o->ended = true;
  o->active = false;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_object_IsActive(void* self, int* active) {
  if (!active) return k_e_invalidarg;
  spatial_object* o = (spatial_object*)self;
  std::lock_guard<std::mutex> lk(o->stream->mu);
  *active = o->active ? 1 : 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_object_GetAudioObjectType(void* self, u32* type) {
  if (!type) return k_e_invalidarg;
  *type = ((spatial_object*)self)->type;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_object_SetPosition(void* self, float x, float y,
                                             float z) {
  spatial_object* o = (spatial_object*)self;
  std::lock_guard<std::mutex> lk(o->stream->mu);
  o->x = x;
  o->y = y;
  o->z = z;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_object_SetVolume(void* self, float volume) {
  spatial_object* o = (spatial_object*)self;
  std::lock_guard<std::mutex> lk(o->stream->mu);
  o->volume = !(volume > 0.0f) ? 0.0f : (volume > 1.0f ? 1.0f : volume);
  return k_s_ok;
}

void* k_spatial_object_vtbl[9] = {
    (void*)&spatial_object_QI,        // 0 QueryInterface
    (void*)&spatial_object_AddRef,    // 1 AddRef
    (void*)&spatial_object_Release,   // 2 Release
    (void*)&spatial_object_GetBuffer, // 3 GetBuffer
    (void*)&spatial_object_SetEndOfStream,  // 4 SetEndOfStream
    (void*)&spatial_object_IsActive,        // 5 IsActive
    (void*)&spatial_object_GetAudioObjectType,  // 6 GetAudioObjectType
    (void*)&spatial_object_SetPosition,         // 7 SetPosition
    (void*)&spatial_object_SetVolume,           // 8 SetVolume
};

// ---- ISpatialAudioObjectRenderStream ----
void spatial_stream_stop_pump(spatial_stream* s) {
  s->pump_stop.store(true, std::memory_order_release);
  if (s->pump_thread.joinable()) s->pump_thread.join();
}

i32 TRT_GUEST_ABI spatial_stream_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_spatial_stream, 16) == 0 ||
      memcmp(iid, k_iid_spatial_stream_base, 16) == 0) {
    ++((spatial_stream*)self)->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
u32 TRT_GUEST_ABI spatial_stream_AddRef(void* self) {
  return (u32)++((spatial_stream*)self)->refs;
}
u32 TRT_GUEST_ABI spatial_stream_Release(void* self) {
  spatial_stream* s = (spatial_stream*)self;
  const i32 left = --s->refs;
  if (left > 0) return (u32)left;
  spatial_stream_stop_pump(s);
  spatial_client* c = s->client;
  delete s;
  if (c) {
    if (--c->refs <= 0) delete c;
  }
  return 0;
}

u32 spatial_available_dynamic_locked(spatial_stream* s) {
  u32 used = 0;
  for (spatial_object* o : s->objects)
    if (o->type == k_aot_dynamic && !o->ended) ++used;
  return s->max_dynamic > used ? s->max_dynamic - used : 0;
}

i32 TRT_GUEST_ABI spatial_stream_GetAvailableDynamicObjectCount(void* self,
                                                                u32* count) {
  if (!count) return k_e_invalidarg;
  spatial_stream* s = (spatial_stream*)self;
  std::lock_guard<std::mutex> lk(s->mu);
  *count = spatial_available_dynamic_locked(s);
  return k_s_ok;
}

// IAudioClock / ISimpleAudioVolume sub-objects for GetService.
i32 TRT_GUEST_ABI spatial_clock_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_audio_clock, 16) == 0) {
    spatial_sub* sub = (spatial_sub*)self;
    ++sub->parent->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
i32 TRT_GUEST_ABI spatial_vol_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_simple_volume, 16) == 0) {
    spatial_sub* sub = (spatial_sub*)self;
    ++sub->parent->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
u32 TRT_GUEST_ABI spatial_sub_AddRef(void* self) {
  return spatial_stream_AddRef(((spatial_sub*)self)->parent);
}
u32 TRT_GUEST_ABI spatial_sub_Release(void* self) {
  return spatial_stream_Release(((spatial_sub*)self)->parent);
}
i32 TRT_GUEST_ABI spatial_clock_GetFrequency(void* self, u64* freq) {
  if (!freq) return k_e_invalidarg;
  spatial_stream* s = ((spatial_sub*)self)->parent;
  *freq = (u64)s->rate * (u64)s->block_align;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_clock_GetPosition(void* self, u64* pos,
                                            u64* qpc_pos) {
  if (!pos) return k_e_invalidarg;
  spatial_stream* s = ((spatial_sub*)self)->parent;
  {
    std::lock_guard<std::mutex> lk(s->mu);
    *pos = s->total_frames_mixed * (u64)s->block_align;
  }
  if (qpc_pos) {
    *qpc_pos = (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count();
  }
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_clock_GetCharacteristics(void* self, u32* chars) {
  (void)self;
  if (!chars) return k_e_invalidarg;
  *chars = 1u;  // AUDIOCLOCK_CHARACTERISTIC_FIXED_FREQ
  return k_s_ok;
}
void* k_spatial_clock_vtbl[6] = {
    (void*)&spatial_clock_QI,          (void*)&spatial_sub_AddRef,
    (void*)&spatial_sub_Release,       (void*)&spatial_clock_GetFrequency,
    (void*)&spatial_clock_GetPosition, (void*)&spatial_clock_GetCharacteristics,
};
i32 TRT_GUEST_ABI spatial_vol_SetMasterVolume(void* self, float level,
                                              const void* ctx) {
  (void)ctx;
  spatial_stream* s = ((spatial_sub*)self)->parent;
  std::lock_guard<std::mutex> lk(s->mu);
  s->master_volume = !(level > 0.0f) ? 0.0f : (level > 1.0f ? 1.0f : level);
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_vol_GetMasterVolume(void* self, float* level) {
  if (!level) return k_e_invalidarg;
  spatial_stream* s = ((spatial_sub*)self)->parent;
  std::lock_guard<std::mutex> lk(s->mu);
  *level = s->master_volume;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_vol_SetMute(void* self, int mute, const void* ctx) {
  (void)ctx;
  spatial_stream* s = ((spatial_sub*)self)->parent;
  std::lock_guard<std::mutex> lk(s->mu);
  s->muted = mute ? 1 : 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_vol_GetMute(void* self, int* mute) {
  if (!mute) return k_e_invalidarg;
  spatial_stream* s = ((spatial_sub*)self)->parent;
  std::lock_guard<std::mutex> lk(s->mu);
  *mute = s->muted;
  return k_s_ok;
}
void* k_spatial_vol_vtbl[7] = {
    (void*)&spatial_vol_QI,               (void*)&spatial_sub_AddRef,
    (void*)&spatial_sub_Release,          (void*)&spatial_vol_SetMasterVolume,
    (void*)&spatial_vol_GetMasterVolume,  (void*)&spatial_vol_SetMute,
    (void*)&spatial_vol_GetMute,
};

i32 TRT_GUEST_ABI spatial_stream_GetService(void* self, const void* riid,
                                            void** ppv) {
  if (!riid || !ppv) return k_e_invalidarg;
  *ppv = nullptr;
  spatial_stream* s = (spatial_stream*)self;
  if (memcmp(riid, k_iid_audio_clock, 16) == 0) {
    ++s->refs;
    *ppv = &s->clock;
    return k_s_ok;
  }
  if (memcmp(riid, k_iid_simple_volume, 16) == 0) {
    ++s->refs;
    *ppv = &s->volume;
    return k_s_ok;
  }
  wasapilog::line(
      "wasapi: ISpatialAudioObjectRenderStream::GetService unknown IID -> "
      "E_NOINTERFACE");
  return k_e_nointerface;
}

i32 TRT_GUEST_ABI spatial_stream_Start(void* self) {
  spatial_stream* s = (spatial_stream*)self;
  {
    std::lock_guard<std::mutex> lk(s->mu);
    if (s->started) return k_s_ok;
    s->started = true;
  }
  spatial_stream_stop_pump(s);
  s->pump_stop.store(false, std::memory_order_release);
  s->pump_thread = std::thread([s]() {
    while (!s->pump_stop.load(std::memory_order_acquire)) {
      void* ev = nullptr;
      {
        std::lock_guard<std::mutex> lk(s->mu);
        if (!s->started) break;
        ev = s->event_handle;
      }
      if (ev) trt_SetEvent(ev);
      std::this_thread::sleep_for(
          std::chrono::milliseconds(k_spatial_period_ms));
    }
  });
  wasapilog::line("wasapi: ISpatialAudioObjectRenderStream::Start -> S_OK");
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_stream_Stop(void* self) {
  spatial_stream* s = (spatial_stream*)self;
  {
    std::lock_guard<std::mutex> lk(s->mu);
    s->started = false;
  }
  spatial_stream_stop_pump(s);
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_stream_Reset(void* self) {
  spatial_stream* s = (spatial_stream*)self;
  spatial_stream_Stop(self);
  std::lock_guard<std::mutex> lk(s->mu);
  s->updating = false;
  for (spatial_object* o : s->objects) {
    o->ended = true;
    o->active = false;
    o->got_buffer = false;
  }
  return k_s_ok;
}

i32 TRT_GUEST_ABI spatial_stream_BeginUpdating(void* self,
                                               u32* available_dynamic,
                                               u32* frame_count) {
  spatial_stream* s = (spatial_stream*)self;
  std::lock_guard<std::mutex> lk(s->mu);
  if (s->updating) return k_sptl_e_out_of_order;
  s->updating = true;
  for (spatial_object* o : s->objects) o->got_buffer = false;
  if (available_dynamic)
    *available_dynamic = spatial_available_dynamic_locked(s);
  if (frame_count) *frame_count = s->frames_per_buffer;
  return k_s_ok;
}

i32 TRT_GUEST_ABI spatial_stream_EndUpdating(void* self) {
  spatial_stream* s = (spatial_stream*)self;
  std::vector<i16> pcm;
  u32 rate = 0;
  {
    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->updating) return k_sptl_e_out_of_order;
    s->updating = false;
    const u32 frames = s->frames_per_buffer;
    rate = s->rate;
    std::vector<float> mix((size_t)frames * 2, 0.0f);
    const float master =
        (s->muted || g_endpoint_muted) ? 0.0f
                                       : s->master_volume * g_endpoint_volume;
    for (spatial_object* o : s->objects) {
      if (!o->got_buffer || !o->buffer) {
        // Documented implicit SetEndOfStream: an active object that did
        // not supply a buffer this pass is deactivated.
        if (o->active) {
          o->active = false;
          o->ended = true;
        }
        continue;
      }
      float gl = 0.0f, gr = 0.0f;
      if (o->type == k_aot_dynamic)
        spatial_dynamic_gains(o, &gl, &gr);
      else
        spatial_static_gains(o->type, &gl, &gr);
      const float gain = master * o->volume;
      gl *= gain;
      gr *= gain;
      const u32 n = o->valid_frames < frames ? o->valid_frames : frames;
      for (u32 i = 0; i < n; ++i) {
        float sample;
        if (s->channels == 2) {
          sample = 0.5f * (spatial_decode_sample(o->buffer, i * 2,
                                                 s->bits_per_sample,
                                                 s->is_float) +
                           spatial_decode_sample(o->buffer, i * 2 + 1,
                                                 s->bits_per_sample,
                                                 s->is_float));
        } else {
          sample = spatial_decode_sample(o->buffer, i, s->bits_per_sample,
                                         s->is_float);
        }
        mix[(size_t)i * 2] += sample * gl;
        mix[(size_t)i * 2 + 1] += sample * gr;
      }
      o->got_buffer = false;
    }
    pcm.resize((size_t)frames * 2);
    for (size_t i = 0; i < mix.size(); ++i) {
      float v = mix[i];
      if (v > 1.0f) v = 1.0f;
      if (v < -1.0f) v = -1.0f;
      pcm[i] = (i16)(v * 32767.0f);
    }
    s->total_frames_mixed += frames;
  }
  const u32 bytes = (u32)(pcm.size() * sizeof(i16));
  if (!trt_audio_submit_voice((u64)(uintptr_t)s | 0x5350000000000000ULL,
                              pcm.data(), bytes, rate, 2, 2, 0, 1.0f)) {
    void (*submit)(const void*, u32, u32, u32, u32, void*) = nullptr;
    void* user = nullptr;
    trt_audio_get_hooks(&submit, &user);
    if (submit) submit(pcm.data(), bytes, rate, 2, 2, user);
  }
  return k_s_ok;
}

i32 TRT_GUEST_ABI spatial_stream_ActivateObject(void* self, u32 type,
                                                void** out_object) {
  if (!out_object) return k_e_invalidarg;
  *out_object = nullptr;
  spatial_stream* s = (spatial_stream*)self;
  std::lock_guard<std::mutex> lk(s->mu);
  if (type == k_aot_dynamic) {
    if (spatial_available_dynamic_locked(s) == 0)
      return k_sptl_e_no_more_objects;
  } else if (spatial_is_single_static_type(type)) {
    if ((s->static_mask & type) == 0) return k_sptl_e_static_not_available;
    for (spatial_object* o : s->objects) {
      if (o->type == type && !o->ended)
        return k_sptl_e_object_already_active;
    }
  } else {
    return k_e_invalidarg;
  }
  spatial_object* o = new spatial_object();
  o->vtbl = k_spatial_object_vtbl;
  o->refs = 1;
  o->stream = s;
  ++s->refs;
  o->type = type;
  if (type != k_aot_dynamic)
    spatial_static_position(type, &o->x, &o->y, &o->z);
  s->objects.push_back(o);
  *out_object = o;
  return k_s_ok;
}

void* k_spatial_stream_vtbl[11] = {
    (void*)&spatial_stream_QI,        // 0 QueryInterface
    (void*)&spatial_stream_AddRef,    // 1 AddRef
    (void*)&spatial_stream_Release,   // 2 Release
    (void*)&spatial_stream_GetAvailableDynamicObjectCount,  // 3
    (void*)&spatial_stream_GetService,      // 4 GetService
    (void*)&spatial_stream_Start,           // 5 Start
    (void*)&spatial_stream_Stop,            // 6 Stop
    (void*)&spatial_stream_Reset,           // 7 Reset
    (void*)&spatial_stream_BeginUpdating,   // 8 BeginUpdatingAudioObjects
    (void*)&spatial_stream_EndUpdating,     // 9 EndUpdatingAudioObjects
    (void*)&spatial_stream_ActivateObject,  // 10 ActivateSpatialAudioObject
};

// ---- IAudioFormatEnumerator ----
i32 TRT_GUEST_ABI spatial_fmt_enum_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_format_enumerator, 16) == 0) {
    ++((spatial_fmt_enum*)self)->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
u32 TRT_GUEST_ABI spatial_fmt_enum_AddRef(void* self) {
  return (u32)++((spatial_fmt_enum*)self)->refs;
}
u32 TRT_GUEST_ABI spatial_fmt_enum_Release(void* self) {
  spatial_fmt_enum* e = (spatial_fmt_enum*)self;
  const i32 left = --e->refs;
  if (left <= 0) {
    delete e;
    return 0;
  }
  return (u32)left;
}
i32 TRT_GUEST_ABI spatial_fmt_enum_GetCount(void* self, u32* count) {
  (void)self;
  if (!count) return k_e_invalidarg;
  *count = 2;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_fmt_enum_GetFormat(void* self, u32 index,
                                             void** format) {
  (void)self;
  if (!format) return k_e_invalidarg;
  *format = nullptr;
  if (index >= 2) return k_e_invalidarg;
  // Mono object formats, most preferable first: float32, then 16-bit PCM,
  // both 48 kHz. CoTaskMemAlloc'd like GetMixFormat, so a guest that
  // CoTaskMemFree's it is correct and one that does not just leaks 18 B.
  wave_format_extensible* fmt = (wave_format_extensible*)ole_CoTaskMemAlloc(
      (u32)sizeof(wave_format_extensible));
  if (!fmt) return k_e_outofmemory;
  memset(fmt, 0, sizeof(*fmt));
  fmt->nChannels = 1;
  fmt->nSamplesPerSec = 48000;
  fmt->cbSize = 0;
  if (index == 0) {
    fmt->wFormatTag = 3;  // WAVE_FORMAT_IEEE_FLOAT
    fmt->nAvgBytesPerSec = 48000 * 4;
    fmt->nBlockAlign = 4;
    fmt->wBitsPerSample = 32;
  } else {
    fmt->wFormatTag = 1;  // WAVE_FORMAT_PCM
    fmt->nAvgBytesPerSec = 48000 * 2;
    fmt->nBlockAlign = 2;
    fmt->wBitsPerSample = 16;
  }
  *format = fmt;
  return k_s_ok;
}
void* k_spatial_fmt_enum_vtbl[5] = {
    (void*)&spatial_fmt_enum_QI,       (void*)&spatial_fmt_enum_AddRef,
    (void*)&spatial_fmt_enum_Release,  (void*)&spatial_fmt_enum_GetCount,
    (void*)&spatial_fmt_enum_GetFormat,
};

// ---- ISpatialAudioClient ----
i32 TRT_GUEST_ABI spatial_client_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_spatial_client, 16) == 0) {
    ++((spatial_client*)self)->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
u32 TRT_GUEST_ABI spatial_client_AddRef(void* self) {
  return (u32)++((spatial_client*)self)->refs;
}
u32 TRT_GUEST_ABI spatial_client_Release(void* self) {
  spatial_client* c = (spatial_client*)self;
  const i32 left = --c->refs;
  if (left <= 0) {
    delete c;
    return 0;
  }
  return (u32)left;
}
i32 TRT_GUEST_ABI spatial_client_GetStaticObjectPosition(void* self, u32 type,
                                                         float* x, float* y,
                                                         float* z) {
  (void)self;
  if (!x || !y || !z) return k_e_invalidarg;
  if (!spatial_is_single_static_type(type) ||
      !spatial_static_position(type, x, y, z))
    return k_e_invalidarg;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_client_GetNativeStaticObjectTypeMask(void* self,
                                                               u32* mask) {
  (void)self;
  if (!mask) return k_e_invalidarg;
  *mask = k_spatial_native_static_mask;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_client_GetMaxDynamicObjectCount(void* self,
                                                          u32* value) {
  (void)self;
  if (!value) return k_e_invalidarg;
  *value = k_spatial_max_dynamic;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_client_GetSupportedFormatEnumerator(void* self,
                                                              void** out) {
  (void)self;
  if (!out) return k_e_invalidarg;
  spatial_fmt_enum* e = new spatial_fmt_enum();
  e->vtbl = k_spatial_fmt_enum_vtbl;
  e->refs = 1;
  *out = e;
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_client_GetMaxFrameCount(void* self,
                                                  const void* format,
                                                  u32* count) {
  (void)self;
  if (!format || !count) return k_e_invalidarg;
  const auto* wf = static_cast<const wave_format_extensible*>(format);
  if (!spatial_format_supported(wf)) return k_audclnt_e_unsupported_format;
  *count = spatial_frames_for_rate(wf->nSamplesPerSec);
  return k_s_ok;
}
i32 TRT_GUEST_ABI spatial_client_IsFormatSupported(void* self,
                                                   const void* format) {
  (void)self;
  if (!format) return k_e_invalidarg;
  const auto* wf = static_cast<const wave_format_extensible*>(format);
  return spatial_format_supported(wf) ? k_s_ok
                                      : k_audclnt_e_unsupported_format;
}
i32 TRT_GUEST_ABI spatial_client_IsStreamAvailable(void* self,
                                                   const void* stream_uuid,
                                                   const void* info) {
  (void)self;
  (void)info;
  if (!stream_uuid) return k_e_invalidarg;
  if (memcmp(stream_uuid, k_iid_spatial_stream, 16) == 0 ||
      memcmp(stream_uuid, k_iid_spatial_stream_base, 16) == 0)
    return k_s_ok;
  // HRTF/metadata stream flavours are not implemented; say so honestly.
  return k_sptl_e_stream_not_available;
}
i32 TRT_GUEST_ABI spatial_client_ActivateStream(void* self,
                                                const void* params,
                                                const void* riid,
                                                void** out_stream) {
  if (!out_stream) return k_e_invalidarg;
  *out_stream = nullptr;
  if (riid && memcmp(riid, k_iid_iunknown, 16) != 0 &&
      memcmp(riid, k_iid_spatial_stream, 16) != 0 &&
      memcmp(riid, k_iid_spatial_stream_base, 16) != 0)
    return k_e_nointerface;
  if (!params) return k_e_invalidarg;
  // PROPVARIANT (x64): vt u16 @0, blob.cbSize u32 @8, blob.pBlobData @16.
  const u8* pv = (const u8*)params;
  const u16 vt = *(const u16*)pv;
  const u32 blob_size = *(const u32*)(pv + 8);
  const u8* blob = *(const u8* const*)(pv + 16);
  // SpatialAudioObjectRenderStreamActivationParams (x64, 40 bytes):
  // ObjectFormat ptr @0, StaticObjectTypeMask u32 @8,
  // MinDynamicObjectCount u32 @12, MaxDynamicObjectCount u32 @16,
  // Category u32 @20, EventHandle ptr @24, NotifyObject ptr @32.
  if (vt != 65u /*VT_BLOB*/ || !blob || blob_size < 40)
    return k_e_invalidarg;
  const wave_format_extensible* wf =
      *(const wave_format_extensible* const*)blob;
  const u32 static_mask = *(const u32*)(blob + 8);
  const u32 min_dynamic = *(const u32*)(blob + 12);
  const u32 max_dynamic = *(const u32*)(blob + 16);
  void* event_handle = *(void* const*)(blob + 24);
  void* notify_object = *(void* const*)(blob + 32);
  if (!wf) return k_e_invalidarg;
  if (!spatial_format_supported(wf)) return k_audclnt_e_unsupported_format;
  if (static_mask & ~k_spatial_native_static_mask)
    return k_sptl_e_static_not_available;
  if (min_dynamic > k_spatial_max_dynamic) return k_sptl_e_no_more_objects;

  spatial_stream* s = new spatial_stream();
  s->vtbl = k_spatial_stream_vtbl;
  s->refs = 1;
  s->client = (spatial_client*)self;
  ++s->client->refs;
  s->rate = wf->nSamplesPerSec;
  s->channels = wf->nChannels;
  s->bits_per_sample = wf->wBitsPerSample;
  s->block_align = wf->nBlockAlign;
  s->is_float = wf->wFormatTag == 3 ||
                (wf->wFormatTag == 0xFFFEu &&
                 memcmp(wf->SubFormat, k_subtype_ieee_float, 16) == 0);
  s->frames_per_buffer = spatial_frames_for_rate(s->rate);
  s->static_mask = static_mask;
  s->max_dynamic =
      max_dynamic < k_spatial_max_dynamic ? max_dynamic
                                          : k_spatial_max_dynamic;
  s->event_handle = event_handle;
  s->notify_object = notify_object;
  s->clock = {k_spatial_clock_vtbl, s};
  s->volume = {k_spatial_vol_vtbl, s};
  *out_stream = s;
  char line[192];
  snprintf(line, sizeof(line),
           "wasapi: ActivateSpatialAudioStream(rate=%u ch=%u bits=%u "
           "static_mask=0x%x max_dynamic=%u frames=%u) -> S_OK",
           s->rate, s->channels, s->bits_per_sample, s->static_mask,
           s->max_dynamic, s->frames_per_buffer);
  wasapilog::line(line);
  return k_s_ok;
}

void* k_spatial_client_vtbl[11] = {
    (void*)&spatial_client_QI,       // 0 QueryInterface
    (void*)&spatial_client_AddRef,   // 1 AddRef
    (void*)&spatial_client_Release,  // 2 Release
    (void*)&spatial_client_GetStaticObjectPosition,      // 3
    (void*)&spatial_client_GetNativeStaticObjectTypeMask,  // 4
    (void*)&spatial_client_GetMaxDynamicObjectCount,       // 5
    (void*)&spatial_client_GetSupportedFormatEnumerator,   // 6
    (void*)&spatial_client_GetMaxFrameCount,               // 7
    (void*)&spatial_client_IsFormatSupported,              // 8
    (void*)&spatial_client_IsStreamAvailable,              // 9
    (void*)&spatial_client_ActivateStream,                 // 10
};

spatial_client* alloc_spatial_client(void) {
  spatial_client* c = new spatial_client();
  c->vtbl = k_spatial_client_vtbl;
  c->refs = 1;
  return c;
}

// ---- IActivateAudioInterfaceAsyncOperation (mmdevapi.h) ----
// IID {72A22D78-CDE4-431D-B8CC-843A71199B6D}; completion handler IID
// {41D949AB-9862-444A-80F6-C261334DA5EB}, ActivateCompleted at vtbl slot 3.
constexpr u8 k_iid_activate_async_operation[16] = {
    0x78, 0x2D, 0xA2, 0x72, 0xE4, 0xCD, 0x1D, 0x43,
    0xB8, 0xCC, 0x84, 0x3A, 0x71, 0x19, 0x9B, 0x6D};
struct activate_operation {
  void** vtbl = nullptr;
  i32 refs = 1;
  i32 result = k_s_ok;
  void* iface = nullptr;  // holds a ref
};
i32 TRT_GUEST_ABI activate_op_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_activate_async_operation, 16) == 0) {
    ++((activate_operation*)self)->refs;
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
u32 TRT_GUEST_ABI activate_op_AddRef(void* self) {
  return (u32)++((activate_operation*)self)->refs;
}
u32 TRT_GUEST_ABI activate_op_Release(void* self) {
  activate_operation* op = (activate_operation*)self;
  const i32 left = --op->refs;
  if (left > 0) return (u32)left;
  if (op->iface) {
    void** vt = *(void***)op->iface;
    ((u32(TRT_GUEST_ABI*)(void*))vt[2])(op->iface);
  }
  delete op;
  return 0;
}
i32 TRT_GUEST_ABI activate_op_GetActivateResult(void* self, i32* result,
                                                void** iface) {
  activate_operation* op = (activate_operation*)self;
  if (!result || !iface) return k_e_invalidarg;
  *result = op->result;
  *iface = op->iface;
  if (op->iface) {
    void** vt = *(void***)op->iface;
    ((u32(TRT_GUEST_ABI*)(void*))vt[1])(op->iface);
  }
  return k_s_ok;
}
void* k_activate_op_vtbl[4] = {
    (void*)&activate_op_QI,       (void*)&activate_op_AddRef,
    (void*)&activate_op_Release,  (void*)&activate_op_GetActivateResult,
};

// ===========================================================================
// IPropertyStore / IMMEndpoint / IMMDevice / IMMDeviceCollection / Enumerator
// ===========================================================================

i32 TRT_GUEST_ABI static_QI(void* self, const void* iid, void** out) {
  (void)iid;
  if (!out) return k_e_invalidarg;
  *out = self;
  return k_s_ok;
}
u32 TRT_GUEST_ABI static_AddRef(void* self) {
  (void)self;
  return 2;
}
u32 TRT_GUEST_ABI static_Release(void* self) {
  (void)self;
  return 1;
}

i32 TRT_GUEST_ABI prop_GetCount(void* self, u32* count) {
  (void)self;
  if (!count) return k_e_invalidarg;
  *count = 2;
  return k_s_ok;
}
i32 TRT_GUEST_ABI prop_GetAt(void* self, u32 idx, void* pkey) {
  (void)self;
  if (!pkey) return k_e_invalidarg;
  // PROPERTYKEY: GUID (16 bytes) + pid (u32). GetCount() is 2.
  // 0: PKEY_AudioEngine_DeviceFormat {F19F064D-82C0-4E27-BC73-6882A1BE4E00}
  //    pid 0. 1: PKEY_Device_FriendlyName {A45C254E-DF1C-4EFD-8020-67D146A850E0}
  //    pid 14.
  static const u8 k_key_fmt[16] = {0x4D, 0x06, 0x9F, 0xF1, 0xC0, 0x82,
                                   0x27, 0x4E, 0xBC, 0x73, 0x68, 0x82,
                                   0xA1, 0xBE, 0x4E, 0x00};
  static const u8 k_key_name[16] = {0x4E, 0x25, 0x5C, 0xA4, 0x1C, 0xDF,
                                    0xFD, 0x4E, 0x80, 0x20, 0x67, 0xD1,
                                    0x46, 0xA8, 0x50, 0xE0};
  if (idx == 0) {
    memcpy(pkey, k_key_fmt, 16);
    *(u32*)((u8*)pkey + 16) = 0;
    return k_s_ok;
  }
  if (idx == 1) {
    memcpy(pkey, k_key_name, 16);
    *(u32*)((u8*)pkey + 16) = 14;
    return k_s_ok;
  }
  return k_e_invalidarg;
}
i32 TRT_GUEST_ABI prop_GetValue(void* self, const void* key, void* pv) {
  (void)self;
  if (!key || !pv) return k_e_invalidarg;
  memset(pv, 0, 24);
  const u32 d1 = *(const u32*)key;
  // PKEY_AudioEngine_DeviceFormat (0xF19F064D) or OEMFormat (0xE4870E26)
  if (d1 == 0xF19F064Du || d1 == 0xE4870E26u) {
    wave_format_extensible* fmt = alloc_mix_format();
    if (!fmt) return k_e_outofmemory;
    *(u16*)pv = 65u;  // VT_BLOB
    *(u32*)((u8*)pv + 8) = (u32)sizeof(wave_format_extensible);
    *(void**)((u8*)pv + 16) = fmt;
    return k_s_ok;
  }
  // FriendlyName or any string property -> VT_LPWSTR (31)
  static const char k_name[] = "Tiramisu Xbox Audio";
  // CoTaskMemAlloc: the guest frees this with CoTaskMemFree (same contract
  // as alloc_mix_format above).
  u16* wstr = (u16*)ole_CoTaskMemAlloc((u32)(sizeof(k_name) * 2));
  if (!wstr) return k_e_outofmemory;
  for (size_t i = 0; i < sizeof(k_name); ++i) wstr[i] = (u16)(u8)k_name[i];
  *(u16*)pv = 31u;  // VT_LPWSTR
  *(void**)((u8*)pv + 8) = wstr;
  return k_s_ok;
}
i32 TRT_GUEST_ABI prop_SetValue(void* self, const void* key,
                                const void* propvar) {
  (void)self;
  (void)key;
  (void)propvar;
  return k_s_ok;
}
i32 TRT_GUEST_ABI prop_Commit(void* self) {
  (void)self;
  return k_s_ok;
}

void* k_prop_vtbl[8] = {
    (void*)&static_QI,     (void*)&static_AddRef, (void*)&static_Release,
    (void*)&prop_GetCount, (void*)&prop_GetAt,    (void*)&prop_GetValue,
    (void*)&prop_SetValue, (void*)&prop_Commit,
};
struct static_com_obj {
  void** vtbl;
};
static_com_obj g_prop_store = {k_prop_vtbl};

// IMMEndpoint
i32 TRT_GUEST_ABI endpoint_GetDataFlow(void* self, u32* data_flow) {
  (void)self;
  if (!data_flow) return k_e_invalidarg;
  *data_flow = 0;  // eRender
  return k_s_ok;
}
void* k_endpoint_vtbl[4] = {
    (void*)&static_QI,
    (void*)&static_AddRef,
    (void*)&static_Release,
    (void*)&endpoint_GetDataFlow,
};
static_com_obj g_endpoint = {k_endpoint_vtbl};

// IMMDevice
i32 TRT_GUEST_ABI dev_QueryInterface(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (iid && memcmp(iid, k_iid_immendpoint, 16) == 0) {
    *out = &g_endpoint;
    return k_s_ok;
  }
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_immdevice, 16) == 0) {
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
// IAudioEndpointVolume object (defined below; forward declaration here
// because dev_Activate routes to it).
struct endpoint_vol_obj {
  void** vtbl;
};
extern void* k_epvol_vtbl[21];
endpoint_vol_obj g_epvol = {k_epvol_vtbl};

i32 TRT_GUEST_ABI dev_Activate(void* self, const void* iid, u32 cls_ctx,
                               void* params, void** out) {
  (void)self;
  (void)cls_ctx;
  (void)params;
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  // A null IID means "the default activation interface" (IAudioClient) —
  // the pacing test activates with a null IID.
  if (!iid || memcmp(iid, k_iid_audio_client, 16) == 0 ||
      memcmp(iid, k_iid_audio_client2, 16) == 0 ||
      memcmp(iid, k_iid_audio_client3, 16) == 0) {
    wasapi_client* c = alloc_client();
    if (!c) return k_e_outofmemory;
    *out = c;
    wasapilog::line("wasapi: IMMDevice::Activate -> IAudioClient");
    return k_s_ok;
  }
  if (memcmp(iid, k_iid_spatial_client, 16) == 0) {
    spatial_client* sc = alloc_spatial_client();
    if (!sc) return k_e_outofmemory;
    *out = sc;
    wasapilog::line("wasapi: IMMDevice::Activate -> ISpatialAudioClient");
    return k_s_ok;
  }
  if (memcmp(iid, k_iid_endpoint_volume, 16) == 0) {
    *out = &g_epvol;
    wasapilog::line("wasapi: IMMDevice::Activate -> IAudioEndpointVolume");
    return k_s_ok;
  }
  wasapilog::line("wasapi: IMMDevice::Activate unknown IID -> E_NOINTERFACE");
  return k_e_nointerface;
}
i32 TRT_GUEST_ABI dev_OpenPropertyStore(void* self, u32 access, void** out) {
  (void)self;
  (void)access;
  if (!out) return k_e_invalidarg;
  *out = &g_prop_store;
  return k_s_ok;
}
i32 TRT_GUEST_ABI dev_GetId(void* self, u16** out_id) {
  (void)self;
  if (!out_id) return k_e_invalidarg;
  static const char k_id[] = "{0.0.0.00000000}.{tiramisu-xbox-render}";
  // CoTaskMemAlloc: IMMDevice::GetId returns a CoTaskMem string.
  u16* s = (u16*)ole_CoTaskMemAlloc((u32)(sizeof(k_id) * 2));
  if (!s) return k_e_outofmemory;
  for (size_t i = 0; i < sizeof(k_id); ++i) s[i] = (u16)(u8)k_id[i];
  *out_id = s;
  return k_s_ok;
}
i32 TRT_GUEST_ABI dev_GetState(void* self, u32* out_state) {
  (void)self;
  if (!out_state) return k_e_invalidarg;
  *out_state = 1u;  // DEVICE_STATE_ACTIVE
  return k_s_ok;
}

void* k_dev_vtbl[7] = {
    (void*)&dev_QueryInterface,    (void*)&static_AddRef,
    (void*)&static_Release,        (void*)&dev_Activate,
    (void*)&dev_OpenPropertyStore, (void*)&dev_GetId,
    (void*)&dev_GetState,
};
static_com_obj g_default_dev = {k_dev_vtbl};

// IMMDeviceCollection
struct dev_collection {
  void** vtbl;
  u32 count;
};
i32 TRT_GUEST_ABI coll_GetCount(void* self, u32* count) {
  if (!count) return k_e_invalidarg;
  *count = ((dev_collection*)self)->count;
  return k_s_ok;
}
i32 TRT_GUEST_ABI coll_Item(void* self, u32 idx, void** out_dev) {
  if (!out_dev) return k_e_invalidarg;
  dev_collection* c = (dev_collection*)self;
  if (idx >= c->count) {
    *out_dev = nullptr;
    return k_e_invalidarg;
  }
  *out_dev = &g_default_dev;
  return k_s_ok;
}
void* k_coll_vtbl[5] = {
    (void*)&static_QI,     (void*)&static_AddRef, (void*)&static_Release,
    (void*)&coll_GetCount, (void*)&coll_Item,
};
dev_collection g_render_coll = {k_coll_vtbl, 1};
dev_collection g_empty_coll = {k_coll_vtbl, 0};

// IMMDeviceEnumerator
i32 TRT_GUEST_ABI enum_EnumAudioEndpoints(void* self, u32 data_flow,
                                          u32 state_mask, void** out_coll) {
  (void)self;
  (void)state_mask;
  if (!out_coll) return k_e_invalidarg;
  // data_flow: 0 = eRender, 1 = eCapture, 2 = eAll
  *out_coll = (data_flow == 1u) ? &g_empty_coll : &g_render_coll;
  return k_s_ok;
}
i32 TRT_GUEST_ABI enum_GetDefaultAudioEndpoint(void* self, u32 data_flow,
                                               u32 role, void** out_dev) {
  (void)self;
  (void)role;
  if (!out_dev) return k_e_invalidarg;
  if (data_flow == 1u /*eCapture*/) {
    *out_dev = nullptr;
    wasapilog::line(
        "wasapi: GetDefaultAudioEndpoint(eCapture) -> E_NOTFOUND (no mic)");
    return k_e_notfound;
  }
  *out_dev = &g_default_dev;
  wasapilog::line(
      "wasapi: GetDefaultAudioEndpoint(eRender) -> default Xbox audio device");
  return k_s_ok;
}
i32 TRT_GUEST_ABI enum_GetDevice(void* self, const u16* id, void** out_dev) {
  (void)self;
  if (!out_dev) return k_e_invalidarg;
  *out_dev = nullptr;
  if (!id) return k_e_invalidarg;
  // The only device id this enumerator knows.
  static const u16 k_known_id[] = {
      '{', '0', '.', '0', '.', '0', '.', '0', '0', '0', '0', '0', '0', '0',
      '0', '}', '.', '{', 't', 'i', 'r', 'a', 'm', 'i', 's', 'u', '-', 'x',
      'b', 'o', 'x', '-', 'r', 'e', 'n', 'd', 'e', 'r', '}', 0};
  for (size_t i = 0;; ++i) {
    if (id[i] != k_known_id[i]) return k_e_notfound;
    if (k_known_id[i] == 0) break;
  }
  *out_dev = &g_default_dev;
  return k_s_ok;
}
i32 TRT_GUEST_ABI enum_RegisterNotification(void* self, void* client) {
  (void)self;
  if (!client) return k_e_invalidarg;
  std::lock_guard<std::mutex> lk(g_notif_mu);
  for (u32 i = 0; i < g_notif_count; ++i)
    if (g_notif_clients[i] == client) return k_s_ok;  // already registered
  if (g_notif_count >= 8) return k_e_outofmemory;
  g_notif_clients[g_notif_count++] = client;
  return k_s_ok;
}
i32 TRT_GUEST_ABI enum_UnregisterNotification(void* self, void* client) {
  (void)self;
  if (!client) return k_e_invalidarg;
  std::lock_guard<std::mutex> lk(g_notif_mu);
  for (u32 i = 0; i < g_notif_count; ++i) {
    if (g_notif_clients[i] == client) {
      g_notif_clients[i] = g_notif_clients[--g_notif_count];
      return k_s_ok;
    }
  }
  return k_e_invalidarg;  // was never registered
}

i32 TRT_GUEST_ABI enum_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_immdevice_enumerator, 16) == 0) {
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}

void* k_enum_vtbl[8] = {
    (void*)&enum_QI,
    (void*)&static_AddRef,
    (void*)&static_Release,
    (void*)&enum_EnumAudioEndpoints,
    (void*)&enum_GetDefaultAudioEndpoint,
    (void*)&enum_GetDevice,
    (void*)&enum_RegisterNotification,
    (void*)&enum_UnregisterNotification,
};
static_com_obj g_enumerator = {k_enum_vtbl};

// ---- IAudioEndpointVolume (device master volume) ----
// Scalar 0..1 <-> dB: dB = 20*log10(scalar); range [-96, 0] dB, step 1 dB.
float epvol_db_from_scalar(float s) {
  if (s <= 0.0f) return -96.0f;
  const float db = 20.0f * log10f(s);
  return db < -96.0f ? -96.0f : db;
}
float epvol_scalar_from_db(float db) {
  if (db <= -96.0f) return 0.0f;
  if (db >= 0.0f) return 1.0f;
  return powf(10.0f, db / 20.0f);
}
i32 TRT_GUEST_ABI epvol_QI(void* self, const void* iid, void** out) {
  if (!out) return k_e_invalidarg;
  *out = nullptr;
  if (!iid || memcmp(iid, k_iid_iunknown, 16) == 0 ||
      memcmp(iid, k_iid_endpoint_volume, 16) == 0) {
    *out = self;
    return k_s_ok;
  }
  return k_e_nointerface;
}
i32 TRT_GUEST_ABI epvol_RegisterNotify(void* self, void* client) {
  (void)self;
  // Control-change notifications are stored, never spuriously fired.
  if (!client) return k_e_invalidarg;
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_UnregisterNotify(void* self, void* client) {
  (void)self;
  (void)client;
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetChannelCount(void* self, u32* count) {
  (void)self;
  if (!count) return k_e_invalidarg;
  *count = 2;
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_SetMasterVolumeLevel(void* self, float db,
                                            const void* ctx) {
  (void)self;
  (void)ctx;
  g_endpoint_volume = epvol_scalar_from_db(db);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_SetMasterVolumeLevelScalar(void* self, float level,
                                                  const void* ctx) {
  (void)self;
  (void)ctx;
  g_endpoint_volume = level < 0.0f ? 0.0f : (level > 1.0f ? 1.0f : level);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetMasterVolumeLevel(void* self, float* db) {
  (void)self;
  if (!db) return k_e_invalidarg;
  *db = epvol_db_from_scalar(g_endpoint_volume);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetMasterVolumeLevelScalar(void* self, float* level) {
  (void)self;
  if (!level) return k_e_invalidarg;
  *level = g_endpoint_volume;
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_SetChannelVolumeLevel(void* self, u32 idx, float db,
                                             const void* ctx) {
  (void)self;
  (void)ctx;
  if (idx >= 8) return k_e_invalidarg;
  g_endpoint_ch_vol[idx] = epvol_scalar_from_db(db);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_SetChannelVolumeLevelScalar(void* self, u32 idx,
                                                   float level,
                                                   const void* ctx) {
  (void)self;
  (void)ctx;
  if (idx >= 8) return k_e_invalidarg;
  g_endpoint_ch_vol[idx] =
      level < 0.0f ? 0.0f : (level > 1.0f ? 1.0f : level);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetChannelVolumeLevel(void* self, u32 idx, float* db) {
  (void)self;
  if (!db) return k_e_invalidarg;
  if (idx >= 8) return k_e_invalidarg;
  *db = epvol_db_from_scalar(g_endpoint_ch_vol[idx]);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetChannelVolumeLevelScalar(void* self, u32 idx,
                                                   float* level) {
  (void)self;
  if (!level) return k_e_invalidarg;
  if (idx >= 8) return k_e_invalidarg;
  *level = g_endpoint_ch_vol[idx];
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_SetMute(void* self, int mute, const void* ctx) {
  (void)self;
  (void)ctx;
  g_endpoint_muted = mute ? 1 : 0;
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetMute(void* self, int* mute) {
  (void)self;
  if (!mute) return k_e_invalidarg;
  *mute = g_endpoint_muted;
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetVolumeStepInfo(void* self, u32* step,
                                         float* step_size) {
  (void)self;
  if (!step || !step_size) return k_e_invalidarg;
  *step = (u32)(epvol_db_from_scalar(g_endpoint_volume) + 96.0f);
  *step_size = 1.0f;  // 1 dB per step
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_VolumeStepUp(void* self, const void* ctx) {
  (void)self;
  (void)ctx;
  g_endpoint_volume =
      epvol_scalar_from_db(epvol_db_from_scalar(g_endpoint_volume) + 1.0f);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_VolumeStepDown(void* self, const void* ctx) {
  (void)self;
  (void)ctx;
  g_endpoint_volume =
      epvol_scalar_from_db(epvol_db_from_scalar(g_endpoint_volume) - 1.0f);
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_QueryHardwareSupport(void* self, u32* support) {
  (void)self;
  if (!support) return k_e_invalidarg;
  *support = 0;  // software volume only; no hardware support bits
  return k_s_ok;
}
i32 TRT_GUEST_ABI epvol_GetVolumeRange(void* self, float* min_db,
                                      float* max_db, float* step_db) {
  (void)self;
  if (!min_db || !max_db || !step_db) return k_e_invalidarg;
  *min_db = -96.0f;
  *max_db = 0.0f;
  *step_db = 1.0f;
  return k_s_ok;
}

void* k_epvol_vtbl[21] = {
    (void*)&epvol_QI,                     // 0 QueryInterface
    (void*)&static_AddRef,               // 1 AddRef
    (void*)&static_Release,              // 2 Release
    (void*)&epvol_RegisterNotify,        // 3 RegisterControlChangeNotify
    (void*)&epvol_UnregisterNotify,      // 4 UnregisterControlChangeNotify
    (void*)&epvol_GetChannelCount,       // 5 GetChannelCount
    (void*)&epvol_SetMasterVolumeLevel,  // 6 SetMasterVolumeLevel
    (void*)&epvol_SetMasterVolumeLevelScalar,  // 7
    (void*)&epvol_GetMasterVolumeLevel,  // 8 GetMasterVolumeLevel
    (void*)&epvol_GetMasterVolumeLevelScalar,  // 9
    (void*)&epvol_SetChannelVolumeLevel,       // 10
    (void*)&epvol_SetChannelVolumeLevelScalar,  // 11
    (void*)&epvol_GetChannelVolumeLevel,       // 12
    (void*)&epvol_GetChannelVolumeLevelScalar,  // 13
    (void*)&epvol_SetMute,               // 14 SetMute
    (void*)&epvol_GetMute,               // 15 GetMute
    (void*)&epvol_GetVolumeStepInfo,     // 16 GetVolumeStepInfo
    (void*)&epvol_VolumeStepUp,          // 17 VolumeStepUp
    (void*)&epvol_VolumeStepDown,        // 18 VolumeStepDown
    (void*)&epvol_QueryHardwareSupport,  // 19 QueryHardwareSupport
    (void*)&epvol_GetVolumeRange,        // 20 GetVolumeRange
};

}  // namespace

extern "C" {

int trt_wasapi_create_enumerator(const void* iid, void** out, void* user) {
  (void)iid;
  (void)user;
  if (!out) return k_e_invalidarg;
  *out = &g_enumerator;
  wasapilog::line("wasapi: CoCreateInstance(CLSID_MMDeviceEnumerator) -> S_OK");
  return k_s_ok;
}

// ===========================================================================
// avrt.dll (Multimedia Class Scheduler Service — used by WASAPI audio threads)
// ===========================================================================

void* TRT_GUEST_ABI trt_AvSetMmThreadCharacteristicsW(const u16* task_name,
                                                      u32* task_index) {
  (void)task_name;
  if (task_index) *task_index = 1u;
  return (void*)(uintptr_t)0x41560001u;
}

void* TRT_GUEST_ABI trt_AvSetMmThreadCharacteristicsA(const char* task_name,
                                                      u32* task_index) {
  (void)task_name;
  if (task_index) *task_index = 1u;
  return (void*)(uintptr_t)0x41560001u;
}

int TRT_GUEST_ABI trt_AvSetMmThreadPriority(void* avrt_handle, int priority) {
  (void)avrt_handle;
  (void)priority;
  return 1;
}

int TRT_GUEST_ABI trt_AvRevertMmThreadCharacteristics(void* avrt_handle) {
  (void)avrt_handle;
  return 1;
}

// AvQuerySystemResponsiveness: Wine stubs this (returns FALSE). The console
// has no MMCSS responsiveness counter to report, so FALSE is the honest
// answer — the output value is left untouched on failure.
int TRT_GUEST_ABI trt_AvQuerySystemResponsiveness(void* avrt_handle,
                                                 u32* value) {
  (void)avrt_handle;
  (void)value;
  return 0;
}

// AvSetMmMaxThreadCharacteristics (Wine avrt/main.c): NULL when the task
// name is missing, when a second task is given, or when index is NULL;
// otherwise a token handle (Wine returns 0x12345678). The token is accepted
// by AvRevertMmThreadCharacteristics above, exactly like Wine's.
void* TRT_GUEST_ABI trt_AvSetMmMaxThreadCharacteristicsW(const u16* task1,
                                                        const u16* task2,
                                                        u32* index) {
  if (!task1 || task2) return nullptr;
  if (!index) return nullptr;
  *index = 1u;
  return (void*)(uintptr_t)0x41560002u;
}
void* TRT_GUEST_ABI trt_AvSetMmMaxThreadCharacteristicsA(const char* task1,
                                                        const char* task2,
                                                        u32* index) {
  if (!task1 || task2) return nullptr;
  if (!index) return nullptr;
  *index = 1u;
  return (void*)(uintptr_t)0x41560002u;
}

// ksuser.dll: Wine's ksuser.spec marks all four exports as stubs, and
// ksuser.dll is not registered in Tiramisu's module table at all — a game
// importing it fails to load. Register it BUILTIN with the four KsCreate*
// functions returning STATUS_NOT_IMPLEMENTED (0xC0000002): the import
// resolves, and the call fails visibly instead of crashing.
constexpr i32 k_status_not_implemented = (i32)0xC0000002u;
i32 TRT_GUEST_ABI trt_KsCreateAllocator(void*, void*, void*) {
  return k_status_not_implemented;
}
i32 TRT_GUEST_ABI trt_KsCreateClock(void*, void*, void*) {
  return k_status_not_implemented;
}
i32 TRT_GUEST_ABI trt_KsCreatePin(void*, void*, u32, void*) {
  return k_status_not_implemented;
}
i32 TRT_GUEST_ABI trt_KsCreateTopologyNode(void*, void*, void*) {
  return k_status_not_implemented;
}

static i32 TRT_GUEST_ABI trt_ActivateAudioInterfaceAsync(
    const u16* device_interface_path, const void* riid, void* activation_params,
    void* completion_handler, void** activation_operation) {
  // One render endpoint exists, so the device path is not discriminating;
  // activation_params (SpatialAudioClientActivationParams tracing ids) are
  // optional and not needed to create the client. Completion is delivered
  // synchronously through the handler, with the result also available via
  // IActivateAudioInterfaceAsyncOperation::GetActivateResult -- including
  // failure results, which is how the documented API reports them.
  (void)device_interface_path;
  (void)activation_params;
  if (!riid || !completion_handler || !activation_operation)
    return k_e_invalidarg;
  *activation_operation = nullptr;
  activate_operation* op = new activate_operation();
  op->vtbl = k_activate_op_vtbl;
  op->refs = 1;
  if (memcmp(riid, k_iid_spatial_client, 16) == 0) {
    op->iface = alloc_spatial_client();
    op->result = op->iface ? k_s_ok : k_e_outofmemory;
    wasapilog::line(
        "wasapi: ActivateAudioInterfaceAsync -> ISpatialAudioClient");
  } else if (memcmp(riid, k_iid_audio_client, 16) == 0 ||
             memcmp(riid, k_iid_audio_client2, 16) == 0 ||
             memcmp(riid, k_iid_audio_client3, 16) == 0) {
    op->iface = alloc_client();
    op->result = op->iface ? k_s_ok : k_e_outofmemory;
  } else if (memcmp(riid, k_iid_endpoint_volume, 16) == 0) {
    op->iface = &g_epvol;
    op->result = k_s_ok;
  } else {
    op->iface = nullptr;
    op->result = k_e_nointerface;
    wasapilog::line(
        "wasapi: ActivateAudioInterfaceAsync unknown IID -> E_NOINTERFACE");
  }
  *activation_operation = op;
  void** handler_vt = *(void***)completion_handler;
  if (handler_vt && handler_vt[3]) {
    // IActivateAudioInterfaceCompletionHandler::ActivateCompleted(op)
    trt_call_guest((void*)handler_vt[3], (u64)(uintptr_t)completion_handler,
                   (u64)(uintptr_t)op, 0, 0);
  }
  return k_s_ok;
}

int trt_bridge_register_wasapi(void) {
  trt_ole_register_class(k_clsid_mmdevice_enumerator,
                         &trt_wasapi_create_enumerator, nullptr);
  static const trt_named_fn k_avrt_fns[] = {
      {"AvSetMmThreadCharacteristicsW",
       (void*)&trt_AvSetMmThreadCharacteristicsW},
      {"AvSetMmThreadCharacteristicsA",
       (void*)&trt_AvSetMmThreadCharacteristicsA},
      {"AvSetMmThreadPriority", (void*)&trt_AvSetMmThreadPriority},
      {"AvRevertMmThreadCharacteristics",
       (void*)&trt_AvRevertMmThreadCharacteristics},
      {"AvQuerySystemResponsiveness",
       (void*)&trt_AvQuerySystemResponsiveness},
      {"AvSetMmMaxThreadCharacteristicsW",
       (void*)&trt_AvSetMmMaxThreadCharacteristicsW},
      {"AvSetMmMaxThreadCharacteristicsA",
       (void*)&trt_AvSetMmMaxThreadCharacteristicsA},
  };
  trt_module_register("avrt.dll", TRT_ROUTE_BUILTIN, k_avrt_fns,
                      (int)(sizeof(k_avrt_fns) / sizeof(k_avrt_fns[0])));
  static const trt_named_fn k_ksuser_fns[] = {
      {"KsCreateAllocator", (void*)&trt_KsCreateAllocator},
      {"KsCreateClock", (void*)&trt_KsCreateClock},
      {"KsCreatePin", (void*)&trt_KsCreatePin},
      {"KsCreateTopologyNode", (void*)&trt_KsCreateTopologyNode},
  };
  trt_module_register("ksuser.dll", TRT_ROUTE_BUILTIN, k_ksuser_fns,
                      (int)(sizeof(k_ksuser_fns) / sizeof(k_ksuser_fns[0])));
  static const trt_named_fn k_mmdevapi_fns[] = {
      {"ActivateAudioInterfaceAsync", (void*)&trt_ActivateAudioInterfaceAsync},
      {"#17", (void*)&trt_ActivateAudioInterfaceAsync},
  };
  trt_module_register("mmdevapi.dll", TRT_ROUTE_BUILTIN, k_mmdevapi_fns,
                      (int)(sizeof(k_mmdevapi_fns) / sizeof(k_mmdevapi_fns[0])));
  return 0;
}

}  // extern "C"
