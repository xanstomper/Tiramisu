// tiramisu/src/trt/bridge_openal.cpp
// OpenAL 1.1 bridge. See bridge_openal.h.
//
// The subset games actually use (verified against OpenAL 1.1 SDK + the
// Minecraft-class call pattern):
//   device:   alcOpenDevice / alcCloseDevice / alcGetError / alcGetString /
//             alcCreateContext / alcMakeContextCurrent / alcDestroyContext /
//             alcGetIntegerv / alcGetProcAddress
//   buffers:  alGenBuffers / alDeleteBuffers / alIsBuffer / alBufferData /
//             alGetBufferi / alBufferiv / alGetBufferiv
//   sources:  alGenSources / alDeleteSources / alIsSource / alSourcei /
//             alGetSourcei / alSourcef / alGetSourcef / alSource3f /
//             alSource3i / alSourcePlay / alSourceStop / alSourcePause /
//             alSourceQueueBuffers / alSourceUnqueueBuffers
//   state:    alGetError / alIsExtensionPresent / alGetProcAddress /
//             alGetEnumValue / alGetString / alDistanceModel / alListenerf /
//             alListener3f / alListenerfv / alGetListenerfv /
//             alDopplerFactor / alSpeedOfSound
//   EFX:      alGenEffects / alDeleteEffects / alIsEffect / alEffect* /
//             alGenFilters / alDeleteFilters / alIsFilter / alFilter* /
//             alGenAuxiliaryEffectSlots / alDeleteAuxiliaryEffectSlots /
//             alIsAuxiliaryEffectSlot / alAuxiliaryEffectSlot*
//
// Format map (OpenAL 1.1 + AL_EXT_FLOAT32): AL_FORMAT_MONO8=0x1100,
// MONO16=0x1101, STEREO8=0x1102, STEREO16=0x1103,
// MONO_FLOAT32=0x10010, STEREO_FLOAT32=0x10011.
//
// Buffer model: alBufferData copies the PCM (float32 is converted to the
// sink's signed 16-bit mix format). Queued buffers attach to the source in
// queue order; a drain thread (daemon) submits finished PCM to the audio
// sink at the buffer's rate/channels and advances the queue —
// AL_BUFFERS_PROCESSED counts what the sink has consumed.
#include "bridge_openal.h"
#include "bridge_audio.h"
#include "thunk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// unique name, file scope, OUTSIDE extern "C": C linkage demotes even
// namespace-scope symbols to globals on this toolchain (see bridge_d3dx)
namespace allog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) allog::line(s_)

extern "C" {

// ---- OpenAL constants (AL/alc.h 1.1 + extensions) ----
constexpr u32 AL_FALSE = 0, AL_TRUE = 1;
constexpr u32 AL_NO_ERROR = 0;
constexpr u32 AL_INVALID_NAME = 0xA001;
constexpr u32 AL_INVALID_ENUM = 0xA002;
constexpr u32 AL_INVALID_VALUE = 0xA003;
constexpr u32 AL_INVALID_OPERATION = 0xA004;
constexpr u32 AL_OUT_OF_MEMORY = 0xA005;
constexpr u32 AL_FORMAT_MONO8 = 0x1100;
constexpr u32 AL_FORMAT_MONO16 = 0x1101;
constexpr u32 AL_FORMAT_STEREO8 = 0x1102;
constexpr u32 AL_FORMAT_STEREO16 = 0x1103;
constexpr u32 AL_FORMAT_MONO_FLOAT32 = 0x10010;
constexpr u32 AL_FORMAT_STEREO_FLOAT32 = 0x10011;
constexpr u32 AL_SOURCE_STATE = 0x1010;
constexpr u32 AL_INITIAL = 0x1011, AL_PLAYING = 0x1012, AL_PAUSED = 0x1013,
              AL_STOPPED = 0x1014;
constexpr u32 AL_BUFFERS_QUEUED = 0x1015;
constexpr u32 AL_BUFFERS_PROCESSED = 0x1016;
constexpr u32 AL_SEC_OFFSET = 0x1024;
constexpr u32 AL_SAMPLE_OFFSET = 0x1025;
constexpr u32 AL_BYTE_OFFSET = 0x1026;
constexpr u32 AL_SIZE = 0x2004;
constexpr u32 AL_CHANNELS = 0x2007;
constexpr u32 AL_BITS = 0x2002;
constexpr u32 AL_FREQUENCY = 0x2001;
constexpr u32 AL_LOOP_POINTS_SOFT = 0x2015;
constexpr u32 AL_GAIN = 0x1005;
constexpr u32 AL_PITCH = 0x1003;
constexpr u32 AL_POSITION = 0x1004;
constexpr u32 AL_VELOCITY = 0x1006;
constexpr u32 AL_LOOPING = 0x1007;
constexpr u32 AL_BUFFER = 0x1009;
[[maybe_unused]] constexpr u32 AL_DISTANCE_MODEL = 0xD000;
constexpr u32 AL_VENDOR = 0xB001, AL_VERSION = 0xB002,
              AL_RENDERER = 0xB003, AL_EXTENSIONS = 0xB004;
constexpr u32 ALC_NO_ERROR = 0;
[[maybe_unused]] constexpr u32 ALC_INVALID_DEVICE = 0xA001;
constexpr u32 ALC_INVALID_ENUM = 0xA002;
constexpr u32 ALC_INVALID_VALUE = 0xA003;
constexpr u32 ALC_MAJOR_VERSION = 0x1000;
constexpr u32 ALC_MINOR_VERSION = 0x1001;
constexpr u32 ALC_ATTRIBUTES_SIZE = 0x1002;
constexpr u32 ALC_ALL_ATTRIBUTES = 0x1003;
constexpr u32 ALC_DEFAULT_DEVICE_SPECIFIER = 0x1004;
constexpr u32 ALC_DEVICE_SPECIFIER = 0x1005;
constexpr u32 ALC_EXTENSIONS = 0xB004;
constexpr u32 ALC_EFX_MAJOR_VERSION = 0x20001;
constexpr u32 ALC_EFX_MINOR_VERSION = 0x20002;
constexpr u32 ALC_MAX_AUXILIARY_SENDS = 0x20003;

// ALC_EXT_EFX tokens
constexpr u32 AL_EFFECT_TYPE = 0x8001;
constexpr u32 AL_EFFECT_NULL = 0x0000;
constexpr u32 AL_EFFECT_REVERB = 0x0001;
constexpr u32 AL_EFFECT_CHORUS = 0x0002;
constexpr u32 AL_EFFECT_DISTORTION = 0x0003;
constexpr u32 AL_EFFECT_ECHO = 0x0004;
constexpr u32 AL_EFFECT_FLANGER = 0x0005;
constexpr u32 AL_EFFECT_FREQUENCY_SHIFTER = 0x0006;
constexpr u32 AL_EFFECT_VOCAL_MORPHER = 0x0007;
constexpr u32 AL_EFFECT_PITCH_SHIFTER = 0x0008;
constexpr u32 AL_EFFECT_RING_MODULATOR = 0x0009;
constexpr u32 AL_EFFECT_AUTOWAH = 0x000A;
constexpr u32 AL_EFFECT_COMPRESSOR = 0x000B;
constexpr u32 AL_EFFECT_EQUALIZER = 0x000C;
constexpr u32 AL_EFFECT_EAXREVERB = 0x8000;
constexpr u32 AL_EFFECT_DEDICATED_LOW_FREQUENCY_EFFECT = 0x9000;
constexpr u32 AL_EFFECT_DEDICATED_DIALOGUE = 0x9001;
constexpr u32 AL_EAXREVERB_REFLECTIONS_PAN = 0x000B;
constexpr u32 AL_EAXREVERB_LATE_REVERB_PAN = 0x000E;
constexpr u32 AL_EFFECTSLOT_EFFECT = 0x0001;
constexpr u32 AL_EFFECTSLOT_GAIN = 0x0002;
constexpr u32 AL_EFFECTSLOT_AUXILIARY_SEND_AUTO = 0x0003;
constexpr u32 AL_DIRECT_FILTER = 0x20005;
constexpr u32 AL_AUXILIARY_SEND_FILTER = 0x20006;
constexpr u32 AL_FILTER_TYPE = 0x8001;
constexpr u32 AL_FILTER_NULL = 0x0000;
constexpr u32 AL_FILTER_LOWPASS = 0x0001;
constexpr u32 AL_FILTER_HIGHPASS = 0x0002;
constexpr u32 AL_FILTER_BANDPASS = 0x0003;

static const char* k_al_exts = "AL_EXT_FLOAT32 AL_SOFT_loop_points";
static const char* k_alc_exts = "ALC_EXT_EFX";
constexpr u32 k_max_sends = 4;

struct al_filter;
struct al_slot;
al_filter* filter_at(u32 h);
al_slot* slot_at(u32 h);

static void* openal_al_lookup(const char* name);
static void* openal_alc_lookup(const char* name);

static int ascii_ieq(const char* a, const char* b) {
  if (!a || !b) return a == b;
  for (size_t i = 0;; ++i) {
    char ca = a[i], cb = b[i];
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return 0;
    if (!ca) return 1;
  }
}

// ---- error state (per-thread conceptually; single guest thread here) ----
u32 g_al_error = AL_NO_ERROR;
u32 g_alc_error = ALC_NO_ERROR;
void set_al(u32 e) { g_al_error = e; }
void set_alc(u32 e) { g_alc_error = e; }

// ---- buffers: PCM storage ----
constexpr u32 k_max_bufs = 512;
struct al_buf {
  u32 alive;
  u32 fmt;
  u32 rate;
  u32 size;      // original AL_SIZE bytes
  u32 bytes;     // PCM bytes held for the sink
  u32 frames;    // sample frames
  u32 frame_bytes_in;
  u32 loop_start;
  u32 loop_end;
  u8* pcm;       // heap copy, converted to sink format
};
al_buf g_bufs[k_max_bufs];
u32 g_buf_next = 0;

u32 fmt_channels(u32 fmt) {
  switch (fmt) {
    case AL_FORMAT_STEREO8:
    case AL_FORMAT_STEREO16:
    case AL_FORMAT_STEREO_FLOAT32:
      return 2;
    case AL_FORMAT_MONO8:
    case AL_FORMAT_MONO16:
    case AL_FORMAT_MONO_FLOAT32:
      return 1;
    default:
      return 0;
  }
}
u32 fmt_input_bytes(u32 fmt) {
  switch (fmt) {
    case AL_FORMAT_MONO8:
    case AL_FORMAT_STEREO8:
      return 1;
    case AL_FORMAT_MONO16:
    case AL_FORMAT_STEREO16:
      return 2;
    case AL_FORMAT_MONO_FLOAT32:
    case AL_FORMAT_STEREO_FLOAT32:
      return 4;
    default:
      return 0;
  }
}
u32 fmt_input_bits(u32 fmt) { return fmt_input_bytes(fmt) * 8; }
u32 fmt_sink_bytes(u32 fmt) { return fmt_input_bytes(fmt) == 1 ? 1 : 2; }
int fmt_is_float(u32 fmt) {
  return fmt == AL_FORMAT_MONO_FLOAT32 || fmt == AL_FORMAT_STEREO_FLOAT32;
}

// handles are 1-based; 0 = AL invalid name
u32 buf_alloc() {
  if (g_buf_next >= k_max_bufs) return 0;
  // reuse freed slots
  for (u32 i = 0; i < k_max_bufs; ++i) {
    const u32 idx = (g_buf_next + i) % k_max_bufs;
    if (!g_bufs[idx].alive) {
      ++g_buf_next;
      memset(&g_bufs[idx], 0, sizeof(g_bufs[idx]));
      g_bufs[idx].alive = 1;
      return idx + 1;
    }
  }
  return 0;
}
al_buf* buf_at(u32 h) {
  if (!h || h > k_max_bufs) return nullptr;
  return g_bufs[h - 1].alive ? &g_bufs[h - 1] : nullptr;
}
void buf_free(u32 h) {
  al_buf* b = buf_at(h);
  if (!b) return;
  free(b->pcm);
  memset(b, 0, sizeof(*b));
}

// ---- sources: a queue of buffer handles + playback state ----
constexpr u32 k_max_srcs = 128;
constexpr u32 k_queue_max = 64;
struct al_src {
  u32 alive;
  u32 state;             // AL_INITIAL/PLAYING/PAUSED/STOPPED
  u32 queue[k_queue_max];
  u32 queue_head;        // next buffer the sink consumes
  u32 queue_tail;        // next free queue slot
  u32 processed;         // buffers the sink finished (for Unqueue)
  u32 looping;
  u32 direct_filter;
  u64 offset_frames;     // cursor within the current buffer
  float gain, pitch;
  float pos[3], vel[3];
};
al_src g_srcs[k_max_srcs];
u32 g_src_next = 0;

u32 src_alloc() {
  if (g_src_next >= k_max_srcs) return 0;
  for (u32 i = 0; i < k_max_srcs; ++i) {
    const u32 idx = (g_src_next + i) % k_max_srcs;
    if (!g_srcs[idx].alive) {
      ++g_src_next;
      memset(&g_srcs[idx], 0, sizeof(g_srcs[idx]));
      g_srcs[idx].alive = 1;
      g_srcs[idx].state = AL_INITIAL;
      g_srcs[idx].gain = 1.f;
      g_srcs[idx].pitch = 1.f;
      return idx + 1;
    }
  }
  return 0;
}
al_src* src_at(u32 h) {
  if (!h || h > k_max_srcs) return nullptr;
  return g_srcs[h - 1].alive ? &g_srcs[h - 1] : nullptr;
}
void src_free(u32 h) {
  al_src* s = src_at(h);
  if (!s) return;
  memset(s, 0, sizeof(*s));
}

u32 src_channels(const al_buf* b) {
  u32 ch = fmt_channels(b->fmt);
  return ch ? ch : 1;
}
u32 src_sink_bytes_per(const al_buf* b) { return fmt_sink_bytes(b->fmt); }

int buf_attached(u32 h) {
  for (u32 i = 0; i < k_max_srcs; ++i) {
    const al_src* s = &g_srcs[i];
    if (!s->alive || s->queue_head >= s->queue_tail) continue;
    for (u32 k = s->queue_head; k < s->queue_tail; ++k)
      if (s->queue[k % k_queue_max] == h) return 1;
  }
  return 0;
}

al_buf* src_cur_buf(const al_src* s) {
  if (!s || s->queue_head >= s->queue_tail) return nullptr;
  return buf_at(s->queue[s->queue_head % k_queue_max]);
}

// ---- drain: what the sink consumed becomes "processed" ----
// the sink hook is fetched lazily in trt_openal_pump (single guest thread)
void (*g_submit)(const void*, u32, u32, u32, u32, void*) = nullptr;
void* g_submit_user = nullptr;

// defined in bridge_audio.cpp (C linkage, file scope)
extern "C" void trt_audio_get_hooks(void (**submit)(const void*, u32, u32, u32,
                                                    u32, void*),
                                    void** user);

// drain ONE buffer from a playing source: submit its PCM, mark processed.
// Returns 1 when something drained.
int src_drain_one(al_src* s) {
  if (s->queue_head == s->queue_tail) return 0;
  const u32 h = s->queue[s->queue_head % k_queue_max];
  al_buf* b = buf_at(h);
  if (!b) {  // deleted while queued: skip
    ++s->queue_head;
    ++s->processed;
    s->offset_frames = 0;
    return 1;
  }
  if (g_submit && b->bytes)
    g_submit(b->pcm, b->bytes, b->rate, src_channels(b), src_sink_bytes_per(b),
             g_submit_user);
  ++s->queue_head;
  ++s->processed;
  if (s->queue_head < s->queue_tail)
    s->offset_frames = 0;
  else
    s->offset_frames = b->frames;
  return 1;
}

// ---- AL context: this bridge is the context (the guest creates one and
// makes it current; nothing else observes the difference) ----

u32 TRT_GUEST_ABI al_GetError(void) {
  const u32 e = g_al_error;
  g_al_error = AL_NO_ERROR;
  return e;
}
void TRT_GUEST_ABI al_Enable(u32) {}
void TRT_GUEST_ABI al_Disable(u32) {}
u8 TRT_GUEST_ABI al_IsEnabled(u32) { return AL_FALSE; }
const char* TRT_GUEST_ABI al_GetString(u32 param) {
  switch (param) {
    case AL_VENDOR: return "Tiramisu";
    case AL_VERSION: return "1.1";
    case AL_RENDERER: return "OpenAL Soft on XAudio2 (bridge)";
    case AL_EXTENSIONS: return k_al_exts;
    default: set_al(AL_INVALID_ENUM); return "";
  }
}
u8 TRT_GUEST_ABI al_IsExtensionPresent(const char* name) {
  if (!name) return AL_FALSE;
  if (ascii_ieq(name, "AL_EXT_FLOAT32") ||
      ascii_ieq(name, "AL_SOFT_loop_points"))
    return AL_TRUE;
  return AL_FALSE;
}
void* TRT_GUEST_ABI al_GetProcAddress(const char* name) {
  void* p = openal_al_lookup(name);
  if (p) return p;
  char line[128];
  snprintf(line, sizeof(line), "openal: alGetProcAddress(\"%s\") -> null "
                               "(extension unsupported)", name ? name : "?");
  log_line(line);
  return nullptr;
}
u32 TRT_GUEST_ABI al_GetEnumValue(const char* name) {
  if (!name) return 0;
  struct EnumName { const char* name; u32 value; };
  static const EnumName k_enums[] = {
      {"AL_FORMAT_MONO8", AL_FORMAT_MONO8},
      {"AL_FORMAT_MONO16", AL_FORMAT_MONO16},
      {"AL_FORMAT_STEREO8", AL_FORMAT_STEREO8},
      {"AL_FORMAT_STEREO16", AL_FORMAT_STEREO16},
      {"AL_FORMAT_MONO_FLOAT32", AL_FORMAT_MONO_FLOAT32},
      {"AL_FORMAT_STEREO_FLOAT32", AL_FORMAT_STEREO_FLOAT32},
      {"AL_SOURCE_STATE", AL_SOURCE_STATE},
      {"AL_INITIAL", AL_INITIAL},
      {"AL_PLAYING", AL_PLAYING},
      {"AL_PAUSED", AL_PAUSED},
      {"AL_STOPPED", AL_STOPPED},
      {"AL_BUFFERS_QUEUED", AL_BUFFERS_QUEUED},
      {"AL_BUFFERS_PROCESSED", AL_BUFFERS_PROCESSED},
      {"AL_SEC_OFFSET", AL_SEC_OFFSET},
      {"AL_SAMPLE_OFFSET", AL_SAMPLE_OFFSET},
      {"AL_BYTE_OFFSET", AL_BYTE_OFFSET},
      {"AL_SIZE", AL_SIZE},
      {"AL_CHANNELS", AL_CHANNELS},
      {"AL_BITS", AL_BITS},
      {"AL_FREQUENCY", AL_FREQUENCY},
      {"AL_GAIN", AL_GAIN},
      {"AL_PITCH", AL_PITCH},
      {"AL_POSITION", AL_POSITION},
      {"AL_VELOCITY", AL_VELOCITY},
      {"AL_LOOPING", AL_LOOPING},
      {"AL_BUFFER", AL_BUFFER},
      {"AL_LOOP_POINTS_SOFT", AL_LOOP_POINTS_SOFT},
      {"AL_EXTENSIONS", AL_EXTENSIONS},
      {"AL_VENDOR", AL_VENDOR},
      {"AL_VERSION", AL_VERSION},
      {"AL_RENDERER", AL_RENDERER},
      {"AL_EFFECT_TYPE", AL_EFFECT_TYPE},
      {"AL_EFFECT_NULL", AL_EFFECT_NULL},
      {"AL_EFFECT_REVERB", AL_EFFECT_REVERB},
      {"AL_EFFECT_CHORUS", AL_EFFECT_CHORUS},
      {"AL_EFFECT_DISTORTION", AL_EFFECT_DISTORTION},
      {"AL_EFFECT_ECHO", AL_EFFECT_ECHO},
      {"AL_EFFECT_FLANGER", AL_EFFECT_FLANGER},
      {"AL_EFFECT_FREQUENCY_SHIFTER", AL_EFFECT_FREQUENCY_SHIFTER},
      {"AL_EFFECT_VOCAL_MORPHER", AL_EFFECT_VOCAL_MORPHER},
      {"AL_EFFECT_PITCH_SHIFTER", AL_EFFECT_PITCH_SHIFTER},
      {"AL_EFFECT_RING_MODULATOR", AL_EFFECT_RING_MODULATOR},
      {"AL_EFFECT_AUTOWAH", AL_EFFECT_AUTOWAH},
      {"AL_EFFECT_COMPRESSOR", AL_EFFECT_COMPRESSOR},
      {"AL_EFFECT_EQUALIZER", AL_EFFECT_EQUALIZER},
      {"AL_FILTER_TYPE", AL_FILTER_TYPE},
      {"AL_FILTER_NULL", AL_FILTER_NULL},
      {"AL_FILTER_LOWPASS", AL_FILTER_LOWPASS},
      {"AL_FILTER_HIGHPASS", AL_FILTER_HIGHPASS},
      {"AL_FILTER_BANDPASS", AL_FILTER_BANDPASS},
      {"AL_EFFECTSLOT_EFFECT", AL_EFFECTSLOT_EFFECT},
      {"AL_EFFECTSLOT_GAIN", AL_EFFECTSLOT_GAIN},
      {"AL_EFFECTSLOT_AUXILIARY_SEND_AUTO", AL_EFFECTSLOT_AUXILIARY_SEND_AUTO},
      {"AL_DIRECT_FILTER", AL_DIRECT_FILTER},
      {"AL_AUXILIARY_SEND_FILTER", AL_AUXILIARY_SEND_FILTER},
  };
  for (const EnumName& e : k_enums)
    if (strcmp(name, e.name) == 0) return e.value;
  return 0;
}
void TRT_GUEST_ABI al_Listenerf(u32, float) {}
void TRT_GUEST_ABI al_Listener3f(u32, float, float, float) {}
void TRT_GUEST_ABI al_Listenerfv(u32, const float*) {}
void TRT_GUEST_ABI al_GetListenerf(u32, float* out) {
  if (out) *out = 1.f;
}
void TRT_GUEST_ABI al_GetListener3f(u32, float* a, float* b, float* c) {
  if (a) *a = 0.f;
  if (b) *b = 0.f;
  if (c) *c = 0.f;
}
void TRT_GUEST_ABI al_GetListenerfv(u32, float*) {}
void TRT_GUEST_ABI al_DistanceModel(u32) {}
void TRT_GUEST_ABI al_SpeedOfSound(float) {}
void TRT_GUEST_ABI al_DopplerFactor(float) {}

// ---- buffers ----
void TRT_GUEST_ABI al_GenBuffers(u32 n, u32* out) {
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  for (u32 i = 0; i < n; ++i) {
    const u32 h = buf_alloc();
    if (!h) { set_al(AL_OUT_OF_MEMORY); return; }
    out[i] = h;
  }
  char line[80];
  snprintf(line, sizeof(line), "openal: GenBuffers(%u)", n);
  log_line(line);
}
void TRT_GUEST_ABI al_DeleteBuffers(u32 n, const u32* hs) {
  if (!hs) { set_al(AL_INVALID_VALUE); return; }
  for (u32 i = 0; i < n; ++i) buf_free(hs[i]);
}
u8 TRT_GUEST_ABI al_IsBuffer(u32 h) { return buf_at(h) ? AL_TRUE : AL_FALSE; }
void TRT_GUEST_ABI al_BufferData(u32 h, u32 fmt, const void* data,
                                 u32 bytes, u32 rate) {
  al_buf* b = buf_at(h);
  if (!b) { set_al(AL_INVALID_NAME); return; }
  const u32 channels = fmt_channels(fmt);
  const u32 in_bps = fmt_input_bytes(fmt);
  if (!channels || !in_bps) {
    char line[128];
    snprintf(line, sizeof(line),
             "openal: BufferData h%u fmt=%#x unsupported (want mono/stereo 8/16/float32)",
             h, fmt);
    log_line(line);
    set_al(AL_INVALID_ENUM);
    return;
  }
  if (!data || !bytes || !rate) {
    char line[128];
    snprintf(line, sizeof(line),
             "openal: BufferData h%u fmt=%#x bytes=%u rate=%u -> AL_INVALID_VALUE",
             h, fmt, bytes, rate);
    log_line(line);
    set_al(AL_INVALID_VALUE);
    return;
  }
  const u32 frame_bytes_in = channels * in_bps;
  const u32 frames = bytes / frame_bytes_in;
  if (frames == 0) { set_al(AL_INVALID_VALUE); return; }
  if (fmt_is_float(fmt)) {
    const u32 samples = frames * channels;
    const u32 out_bytes = samples * 2;
    i16* copy = (i16*)malloc(out_bytes);
    if (!copy) { set_al(AL_OUT_OF_MEMORY); return; }
    const float* src = (const float*)data;
    for (u32 i = 0; i < samples; ++i) {
      float v = src[i];
      i32 s;
      if (v != v)
        s = 0;
      else if (v >= 1.0f)
        s = 32767;
      else if (v <= -1.0f)
        s = -32768;
      else
        s = (i32)(v * 32767.0f + (v < 0.0f ? -0.5f : 0.5f));
      if (s < -32768) s = -32768;
      if (s > 32767) s = 32767;
      copy[i] = (i16)s;
    }
    free(b->pcm);
    b->pcm = (u8*)copy;
    b->size = bytes;
    b->bytes = out_bytes;
    b->frames = frames;
    b->frame_bytes_in = frame_bytes_in;
    b->fmt = fmt;
    b->rate = rate;
    b->loop_start = 0;
    b->loop_end = frames;
    return;
  }
  u8* copy = (u8*)malloc(bytes);
  if (!copy) { set_al(AL_OUT_OF_MEMORY); return; }
  memcpy(copy, data, bytes);
  free(b->pcm);
  b->pcm = copy;
  b->size = bytes;
  b->bytes = bytes;
  b->frames = frames;
  b->frame_bytes_in = frame_bytes_in;
  b->fmt = fmt;
  b->rate = rate;
  b->loop_start = 0;
  b->loop_end = frames;
}
void TRT_GUEST_ABI al_GetBufferi(u32 h, u32 param, u32* out) {
  const al_buf* b = buf_at(h);
  if (!b || !out) { set_al(AL_INVALID_NAME); return; }
  switch (param) {
    case AL_SIZE: *out = b->size; break;
    case AL_FREQUENCY: *out = b->rate; break;
    case AL_CHANNELS: *out = src_channels(b); break;
    case AL_BITS: *out = fmt_input_bits(b->fmt); break;
    default: set_al(AL_INVALID_ENUM); break;
  }
}
void TRT_GUEST_ABI al_Bufferiv(u32 h, u32 param, const i32* vals) {
  al_buf* b = buf_at(h);
  if (!b) { set_al(AL_INVALID_NAME); return; }
  if (param != AL_LOOP_POINTS_SOFT) { set_al(AL_INVALID_ENUM); return; }
  if (!vals) { set_al(AL_INVALID_VALUE); return; }
  if (vals[0] < 0 || vals[1] < 0) { set_al(AL_INVALID_VALUE); return; }
  if (vals[1] <= vals[0]) { set_al(AL_INVALID_VALUE); return; }
  if ((u32)vals[1] > b->frames) { set_al(AL_INVALID_VALUE); return; }
  if (buf_attached(h)) { set_al(AL_INVALID_OPERATION); return; }
  b->loop_start = (u32)vals[0];
  b->loop_end = (u32)vals[1];
}
void TRT_GUEST_ABI al_GetBufferiv(u32 h, u32 param, i32* out) {
  const al_buf* b = buf_at(h);
  if (!b) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  switch (param) {
    case AL_LOOP_POINTS_SOFT:
      out[0] = (i32)b->loop_start;
      out[1] = (i32)b->loop_end;
      break;
    case AL_SIZE: out[0] = (i32)b->size; break;
    case AL_FREQUENCY: out[0] = (i32)b->rate; break;
    case AL_CHANNELS: out[0] = (i32)src_channels(b); break;
    case AL_BITS: out[0] = (i32)fmt_input_bits(b->fmt); break;
    default: set_al(AL_INVALID_ENUM); break;
  }
}

// ---- sources ----
void TRT_GUEST_ABI al_GenSources(u32 n, u32* out) {
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  for (u32 i = 0; i < n; ++i) {
    const u32 h = src_alloc();
    if (!h) { set_al(AL_OUT_OF_MEMORY); return; }
    out[i] = h;
  }
  char line[80];
  snprintf(line, sizeof(line), "openal: GenSources(%u)", n);
  log_line(line);
}
void TRT_GUEST_ABI al_DeleteSources(u32 n, const u32* hs) {
  if (!hs) { set_al(AL_INVALID_VALUE); return; }
  for (u32 i = 0; i < n; ++i) src_free(hs[i]);
}
u8 TRT_GUEST_ABI al_IsSource(u32 h) { return src_at(h) ? AL_TRUE : AL_FALSE; }

int src_seek_frames(al_src* s, u64 frames) {
  al_buf* b = src_cur_buf(s);
  if (!b) { set_al(AL_INVALID_OPERATION); return 0; }
  if (frames > b->frames) { set_al(AL_INVALID_VALUE); return 0; }
  s->offset_frames = frames;
  return 1;
}

void TRT_GUEST_ABI al_Sourcei(u32 h, u32 param, u32 value) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  switch (param) {
    case AL_LOOPING: s->looping = value ? 1 : 0; break;
    case AL_BUFFER:
      if (value && !buf_at(value)) { set_al(AL_INVALID_NAME); return; }
      s->queue[0] = value;
      s->queue[1] = 0;
      s->queue_head = 0;
      s->queue_tail = value ? 1 : 0;
      s->processed = 0;
      s->offset_frames = 0;
      break;
    case AL_SOURCE_STATE: set_al(AL_INVALID_OPERATION); break;
    case AL_SAMPLE_OFFSET: {
      if ((i32)value < 0) { set_al(AL_INVALID_VALUE); return; }
      src_seek_frames(s, value);
      break;
    }
    case AL_BYTE_OFFSET: {
      if ((i32)value < 0) { set_al(AL_INVALID_VALUE); return; }
      al_buf* b = src_cur_buf(s);
      if (!b) { set_al(AL_INVALID_OPERATION); return; }
      if (!b->frame_bytes_in) {
        if (value) set_al(AL_INVALID_VALUE);
        break;
      }
      if (value > b->size) { set_al(AL_INVALID_VALUE); return; }
      src_seek_frames(s, value / b->frame_bytes_in);
      break;
    }
    case AL_DIRECT_FILTER:
      if (value && !filter_at(value)) { set_al(AL_INVALID_NAME); return; }
      s->direct_filter = value;
      break;
    default: break;  // source-relative etc: accepted, effect-free here
  }
}
void TRT_GUEST_ABI al_Source3i(u32 h, u32 param, u32 a, u32 b, u32 c) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  if (param != AL_AUXILIARY_SEND_FILTER) return;
  if (a && !slot_at(a)) { set_al(AL_INVALID_NAME); return; }
  if (b >= k_max_sends) { set_al(AL_INVALID_VALUE); return; }
  if (c && !filter_at(c)) { set_al(AL_INVALID_NAME); return; }
}
void TRT_GUEST_ABI al_GetSourcei(u32 h, u32 param, u32* out) {
  al_src* s = src_at(h);
  if (!s || !out) { set_al(AL_INVALID_NAME); return; }
  switch (param) {
    case AL_SOURCE_STATE: *out = s->state; break;
    case AL_BUFFERS_QUEUED: *out = s->queue_tail - s->queue_head; break;
    case AL_BUFFERS_PROCESSED: *out = s->processed; break;
    case AL_LOOPING: *out = s->looping; break;
    case AL_SAMPLE_OFFSET: {
      al_buf* b = src_cur_buf(s);
      *out = b ? (u32)s->offset_frames : 0;
      break;
    }
    case AL_BYTE_OFFSET: {
      al_buf* b = src_cur_buf(s);
      if (!b) {
        *out = 0;
      } else {
        u64 off = s->offset_frames * b->frame_bytes_in;
        if (off > b->size) off = b->size;
        *out = (u32)off;
      }
      break;
    }
    case AL_BUFFER: {
      // the queue's next buffer (the one playing)
      *out = s->queue_head < s->queue_tail
                 ? s->queue[s->queue_head % k_queue_max]
                 : 0;
      break;
    }
    default: set_al(AL_INVALID_ENUM); break;
  }
}
void TRT_GUEST_ABI al_Sourcef(u32 h, u32 param, float value) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  switch (param) {
    case AL_GAIN: s->gain = value; break;
    case AL_PITCH: s->pitch = value; break;
    case AL_SEC_OFFSET: {
      al_buf* b = src_cur_buf(s);
      if (!b) { set_al(AL_INVALID_OPERATION); return; }
      if (!(value >= 0.0f) || !b->rate) {
        set_al(AL_INVALID_VALUE);
        return;
      }
      double samples = (double)value * (double)b->rate;
      if (samples > (double)b->frames + 0.5) {
        set_al(AL_INVALID_VALUE);
        return;
      }
      u64 frames = (u64)(samples + 0.5);
      if (frames > b->frames) frames = b->frames;
      s->offset_frames = frames;
      break;
    }
    default: break;
  }
}
void TRT_GUEST_ABI al_GetSourcef(u32 h, u32 param, float* out) {
  al_src* s = src_at(h);
  if (!s || !out) { set_al(AL_INVALID_NAME); return; }
  switch (param) {
    case AL_GAIN: *out = s->gain; break;
    case AL_PITCH: *out = s->pitch; break;
    case AL_SEC_OFFSET: {
      al_buf* b = src_cur_buf(s);
      *out = (b && b->rate) ? (float)(s->offset_frames / (double)b->rate) : 0.f;
      break;
    }
    default: set_al(AL_INVALID_ENUM); break;
  }
}
void TRT_GUEST_ABI al_Source3f(u32 h, u32 param, float a, float b, float c) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  if (param == AL_POSITION) {
    s->pos[0] = a; s->pos[1] = b; s->pos[2] = c;
  } else if (param == AL_VELOCITY) {
    s->vel[0] = a; s->vel[1] = b; s->vel[2] = c;
  }
}
void TRT_GUEST_ABI al_SourcePlay(u32 h) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  s->state = AL_PLAYING;
  char line[80];
  snprintf(line, sizeof(line), "openal: SourcePlay h%u (queued %u)", h,
           s->queue_tail - s->queue_head);
  log_line(line);
}
void TRT_GUEST_ABI al_SourcePlay_v(u32, const u32*) {}
void TRT_GUEST_ABI al_SourceStop(u32 h) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  s->state = AL_STOPPED;
  s->offset_frames = 0;
}
void TRT_GUEST_ABI al_SourceStop_v(u32, const u32*) {}
void TRT_GUEST_ABI al_SourcePause(u32 h) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  s->state = AL_PAUSED;
}
void TRT_GUEST_ABI al_SourcePause_v(u32, const u32*) {}

// the streaming heart: queue/unqueue
void TRT_GUEST_ABI al_SourceQueueBuffers(u32 h, u32 n, const u32* hs) {
  al_src* s = src_at(h);
  if (!s || !hs) { set_al(AL_INVALID_NAME); return; }
  for (u32 i = 0; i < n; ++i) {
    if (!buf_at(hs[i])) { set_al(AL_INVALID_NAME); return; }
    if (s->queue_tail - s->queue_head >= k_queue_max) {
      set_al(AL_INVALID_VALUE);
      return;
    }
    s->queue[s->queue_tail % k_queue_max] = hs[i];
    ++s->queue_tail;
  }
  char line[80];
  snprintf(line, sizeof(line), "openal: QueueBuffers h%u +%u (total %u)", h, n,
           s->queue_tail - s->queue_head);
  log_line(line);
}
void TRT_GUEST_ABI al_SourceUnqueueBuffers(u32 h, u32 n, u32* out) {
  al_src* s = src_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (n > s->processed) {
    // asking for more than finished: OpenAL semantics = error, hand back 0
    set_al(AL_INVALID_VALUE);
    return;
  }
  for (u32 i = 0; i < n; ++i) out[i] = 0;  // handles already retired
  s->processed -= n;
  if (s->processed == 0 && s->queue_head == s->queue_tail)
    s->offset_frames = 0;
}

// ---- EFX effects / filters / auxiliary slots ----
constexpr u32 k_max_effects = 64;
constexpr u32 k_max_filters = 64;
constexpr u32 k_max_slots = 32;
constexpr int k_efx_params = 32;

struct efx_params {
  float f[k_efx_params][3];
  i32 i[k_efx_params][3];
};
struct al_effect {
  u32 alive;
  u32 type;
  efx_params p;
};
struct al_filter {
  u32 alive;
  u32 type;
  efx_params p;
};
struct al_slot {
  u32 alive;
  u32 effect;
  u32 auto_send;
  float gain;
};
al_effect g_effects[k_max_effects];
u32 g_effect_next = 0;
al_filter g_filters[k_max_filters];
u32 g_filter_next = 0;
al_slot g_slots[k_max_slots];
u32 g_slot_next = 0;

int effect_type_valid(u32 t) {
  switch (t) {
    case AL_EFFECT_NULL:
    case AL_EFFECT_REVERB:
    case AL_EFFECT_CHORUS:
    case AL_EFFECT_DISTORTION:
    case AL_EFFECT_ECHO:
    case AL_EFFECT_FLANGER:
    case AL_EFFECT_FREQUENCY_SHIFTER:
    case AL_EFFECT_VOCAL_MORPHER:
    case AL_EFFECT_PITCH_SHIFTER:
    case AL_EFFECT_RING_MODULATOR:
    case AL_EFFECT_AUTOWAH:
    case AL_EFFECT_COMPRESSOR:
    case AL_EFFECT_EQUALIZER:
    case AL_EFFECT_EAXREVERB:
    case AL_EFFECT_DEDICATED_LOW_FREQUENCY_EFFECT:
    case AL_EFFECT_DEDICATED_DIALOGUE:
      return 1;
    default:
      return 0;
  }
}
int effect_param_count(u32 type, u32 param) {
  switch (type) {
    case AL_EFFECT_REVERB:
      return (param >= 0x0001 && param <= 0x000D) ? 1 : 0;
    case AL_EFFECT_EAXREVERB:
      if (param >= 0x0001 && param <= 0x0017)
        return (param == AL_EAXREVERB_REFLECTIONS_PAN ||
                param == AL_EAXREVERB_LATE_REVERB_PAN) ? 3 : 1;
      return 0;
    case AL_EFFECT_CHORUS:
      return (param >= 0x0001 && param <= 0x0006) ? 1 : 0;
    case AL_EFFECT_DISTORTION:
      return (param >= 0x0001 && param <= 0x0005) ? 1 : 0;
    case AL_EFFECT_ECHO:
      return (param >= 0x0001 && param <= 0x0005) ? 1 : 0;
    case AL_EFFECT_FLANGER:
      return (param >= 0x0001 && param <= 0x0006) ? 1 : 0;
    case AL_EFFECT_FREQUENCY_SHIFTER:
      return (param >= 0x0001 && param <= 0x0003) ? 1 : 0;
    case AL_EFFECT_VOCAL_MORPHER:
      return (param >= 0x0001 && param <= 0x0006) ? 1 : 0;
    case AL_EFFECT_PITCH_SHIFTER:
      return (param >= 0x0001 && param <= 0x0002) ? 1 : 0;
    case AL_EFFECT_RING_MODULATOR:
      return (param >= 0x0001 && param <= 0x0003) ? 1 : 0;
    case AL_EFFECT_AUTOWAH:
      return (param >= 0x0001 && param <= 0x0004) ? 1 : 0;
    case AL_EFFECT_COMPRESSOR:
      return param == 0x0001 ? 1 : 0;
    case AL_EFFECT_EQUALIZER:
      return (param >= 0x0001 && param <= 0x000A) ? 1 : 0;
    case AL_EFFECT_DEDICATED_LOW_FREQUENCY_EFFECT:
    case AL_EFFECT_DEDICATED_DIALOGUE:
      return param == 0x0001 ? 1 : 0;
    default:
      return 0;
  }
}
int filter_type_valid(u32 t) {
  return t == AL_FILTER_NULL || t == AL_FILTER_LOWPASS ||
         t == AL_FILTER_HIGHPASS || t == AL_FILTER_BANDPASS;
}
int filter_param_count(u32 type, u32 param) {
  switch (type) {
    case AL_FILTER_LOWPASS:
    case AL_FILTER_HIGHPASS:
      return (param >= 0x0001 && param <= 0x0002) ? 1 : 0;
    case AL_FILTER_BANDPASS:
      return (param >= 0x0001 && param <= 0x0003) ? 1 : 0;
    default:
      return 0;
  }
}

al_effect* effect_at(u32 h) {
  if (!h || h > k_max_effects) return nullptr;
  return g_effects[h - 1].alive ? &g_effects[h - 1] : nullptr;
}
u32 effect_alloc() {
  if (g_effect_next >= k_max_effects) return 0;
  for (u32 i = 0; i < k_max_effects; ++i) {
    const u32 idx = (g_effect_next + i) % k_max_effects;
    if (!g_effects[idx].alive) {
      ++g_effect_next;
      memset(&g_effects[idx], 0, sizeof(g_effects[idx]));
      g_effects[idx].alive = 1;
      return idx + 1;
    }
  }
  return 0;
}
void effect_free(u32 h) {
  al_effect* e = effect_at(h);
  if (!e) return;
  memset(e, 0, sizeof(*e));
  for (u32 i = 0; i < k_max_slots; ++i)
    if (g_slots[i].alive && g_slots[i].effect == h) g_slots[i].effect = 0;
}
al_filter* filter_at(u32 h) {
  if (!h || h > k_max_filters) return nullptr;
  return g_filters[h - 1].alive ? &g_filters[h - 1] : nullptr;
}
u32 filter_alloc() {
  if (g_filter_next >= k_max_filters) return 0;
  for (u32 i = 0; i < k_max_filters; ++i) {
    const u32 idx = (g_filter_next + i) % k_max_filters;
    if (!g_filters[idx].alive) {
      ++g_filter_next;
      memset(&g_filters[idx], 0, sizeof(g_filters[idx]));
      g_filters[idx].alive = 1;
      return idx + 1;
    }
  }
  return 0;
}
void filter_free(u32 h) {
  al_filter* f = filter_at(h);
  if (!f) return;
  memset(f, 0, sizeof(*f));
}
al_slot* slot_at(u32 h) {
  if (!h || h > k_max_slots) return nullptr;
  return g_slots[h - 1].alive ? &g_slots[h - 1] : nullptr;
}
u32 slot_alloc() {
  if (g_slot_next >= k_max_slots) return 0;
  for (u32 i = 0; i < k_max_slots; ++i) {
    const u32 idx = (g_slot_next + i) % k_max_slots;
    if (!g_slots[idx].alive) {
      ++g_slot_next;
      memset(&g_slots[idx], 0, sizeof(g_slots[idx]));
      g_slots[idx].alive = 1;
      g_slots[idx].gain = 1.0f;
      g_slots[idx].auto_send = 1;
      return idx + 1;
    }
  }
  return 0;
}
void slot_free(u32 h) {
  al_slot* s = slot_at(h);
  if (!s) return;
  memset(s, 0, sizeof(*s));
}
int slot_effect_attached(u32 effect, u32 except_slot) {
  if (!effect) return 0;
  for (u32 i = 0; i < k_max_slots; ++i)
    if (g_slots[i].alive && g_slots[i].effect == effect &&
        (i + 1) != except_slot)
      return 1;
  return 0;
}

void efx_set_f(efx_params* p, u32 param, const float* v, int count) {
  for (int i = 0; i < count; ++i) {
    p->f[param][i] = v[i];
    p->i[param][i] = (i32)v[i];
  }
}
void efx_set_i(efx_params* p, u32 param, const i32* v, int count) {
  for (int i = 0; i < count; ++i) {
    p->i[param][i] = v[i];
    p->f[param][i] = (float)v[i];
  }
}
void effect_defaults(al_effect* e) {
  memset(&e->p, 0, sizeof(e->p));
  if (e->type != AL_EFFECT_REVERB) return;
  const float defs[] = {
      0.f,   1.0f,  1.0f,  0.32f, 0.89f, 1.49f, 0.83f,
      0.05f, 0.007f, 1.26f, 0.011f, 0.994f, 0.0f, 1.0f,
  };
  for (u32 param = 1; param <= 0x000D; ++param) {
    const float v = defs[param];
    e->p.f[param][0] = v;
    e->p.i[param][0] = (i32)v;
  }
}
void filter_defaults(al_filter* f) {
  memset(&f->p, 0, sizeof(f->p));
  for (u32 param = 1; param <= 3; ++param) {
    if (!filter_param_count(f->type, param)) continue;
    f->p.f[param][0] = 1.0f;
    f->p.i[param][0] = 1;
  }
}

void TRT_GUEST_ABI al_GenEffects(i32 n, u32* out) {
  if (!out || n < 0) { set_al(AL_INVALID_VALUE); return; }
  for (i32 i = 0; i < n; ++i) {
    u32 h = effect_alloc();
    if (!h) { set_al(AL_OUT_OF_MEMORY); return; }
    out[i] = h;
  }
}
void TRT_GUEST_ABI al_DeleteEffects(i32 n, const u32* hs) {
  if (!hs || n < 0) { set_al(AL_INVALID_VALUE); return; }
  for (i32 i = 0; i < n; ++i) effect_free(hs[i]);
}
u8 TRT_GUEST_ABI al_IsEffect(u32 h) { return effect_at(h) ? AL_TRUE : AL_FALSE; }
void TRT_GUEST_ABI al_Effecti(u32 h, u32 param, i32 value) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (param == AL_EFFECT_TYPE) {
    if (!effect_type_valid((u32)value)) { set_al(AL_INVALID_ENUM); return; }
    e->type = (u32)value;
    effect_defaults(e);
    return;
  }
  if (effect_param_count(e->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  i32 v[1] = {value};
  efx_set_i(&e->p, param, v, 1);
}
void TRT_GUEST_ABI al_Effectiv(u32 h, u32 param, const i32* vals) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (!vals) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_EFFECT_TYPE) {
    al_Effecti(h, param, vals[0]);
    return;
  }
  int count = effect_param_count(e->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  efx_set_i(&e->p, param, vals, count);
}
void TRT_GUEST_ABI al_Effectf(u32 h, u32 param, float value) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (param == AL_EFFECT_TYPE) { set_al(AL_INVALID_ENUM); return; }
  if (effect_param_count(e->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  float v[1] = {value};
  efx_set_f(&e->p, param, v, 1);
}
void TRT_GUEST_ABI al_Effectfv(u32 h, u32 param, const float* vals) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (!vals) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_EFFECT_TYPE) { set_al(AL_INVALID_ENUM); return; }
  int count = effect_param_count(e->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  efx_set_f(&e->p, param, vals, count);
}
void TRT_GUEST_ABI al_GetEffecti(u32 h, u32 param, i32* out) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_EFFECT_TYPE) { *out = (i32)e->type; return; }
  if (effect_param_count(e->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  *out = e->p.i[param][0];
}
void TRT_GUEST_ABI al_GetEffectiv(u32 h, u32 param, i32* out) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_EFFECT_TYPE) { *out = (i32)e->type; return; }
  int count = effect_param_count(e->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  for (int i = 0; i < count; ++i) out[i] = e->p.i[param][i];
}
void TRT_GUEST_ABI al_GetEffectf(u32 h, u32 param, float* out) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_EFFECT_TYPE) { *out = (float)e->type; return; }
  if (effect_param_count(e->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  *out = e->p.f[param][0];
}
void TRT_GUEST_ABI al_GetEffectfv(u32 h, u32 param, float* out) {
  al_effect* e = effect_at(h);
  if (!e) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_EFFECT_TYPE) { *out = (float)e->type; return; }
  int count = effect_param_count(e->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  for (int i = 0; i < count; ++i) out[i] = e->p.f[param][i];
}

void TRT_GUEST_ABI al_GenFilters(i32 n, u32* out) {
  if (!out || n < 0) { set_al(AL_INVALID_VALUE); return; }
  for (i32 i = 0; i < n; ++i) {
    u32 h = filter_alloc();
    if (!h) { set_al(AL_OUT_OF_MEMORY); return; }
    out[i] = h;
  }
}
void TRT_GUEST_ABI al_DeleteFilters(i32 n, const u32* hs) {
  if (!hs || n < 0) { set_al(AL_INVALID_VALUE); return; }
  for (i32 i = 0; i < n; ++i) filter_free(hs[i]);
}
u8 TRT_GUEST_ABI al_IsFilter(u32 h) { return filter_at(h) ? AL_TRUE : AL_FALSE; }
void TRT_GUEST_ABI al_Filteri(u32 h, u32 param, i32 value) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (param == AL_FILTER_TYPE) {
    if (!filter_type_valid((u32)value)) { set_al(AL_INVALID_ENUM); return; }
    f->type = (u32)value;
    filter_defaults(f);
    return;
  }
  if (filter_param_count(f->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  i32 v[1] = {value};
  efx_set_i(&f->p, param, v, 1);
}
void TRT_GUEST_ABI al_Filteriv(u32 h, u32 param, const i32* vals) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (!vals) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_FILTER_TYPE) { al_Filteri(h, param, vals[0]); return; }
  int count = filter_param_count(f->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  efx_set_i(&f->p, param, vals, count);
}
void TRT_GUEST_ABI al_Filterf(u32 h, u32 param, float value) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (param == AL_FILTER_TYPE) { set_al(AL_INVALID_ENUM); return; }
  if (filter_param_count(f->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  float v[1] = {value};
  efx_set_f(&f->p, param, v, 1);
}
void TRT_GUEST_ABI al_Filterfv(u32 h, u32 param, const float* vals) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (!vals) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_FILTER_TYPE) { set_al(AL_INVALID_ENUM); return; }
  int count = filter_param_count(f->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  efx_set_f(&f->p, param, vals, count);
}
void TRT_GUEST_ABI al_GetFilteri(u32 h, u32 param, i32* out) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_FILTER_TYPE) { *out = (i32)f->type; return; }
  if (filter_param_count(f->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  *out = f->p.i[param][0];
}
void TRT_GUEST_ABI al_GetFilteriv(u32 h, u32 param, i32* out) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_FILTER_TYPE) { *out = (i32)f->type; return; }
  int count = filter_param_count(f->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  for (int i = 0; i < count; ++i) out[i] = f->p.i[param][i];
}
void TRT_GUEST_ABI al_GetFilterf(u32 h, u32 param, float* out) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_FILTER_TYPE) { *out = (float)f->type; return; }
  if (filter_param_count(f->type, param) < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  *out = f->p.f[param][0];
}
void TRT_GUEST_ABI al_GetFilterfv(u32 h, u32 param, float* out) {
  al_filter* f = filter_at(h);
  if (!f) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  if (param == AL_FILTER_TYPE) { *out = (float)f->type; return; }
  int count = filter_param_count(f->type, param);
  if (count < 1 || param >= (u32)k_efx_params) {
    set_al(AL_INVALID_ENUM);
    return;
  }
  for (int i = 0; i < count; ++i) out[i] = f->p.f[param][i];
}

void TRT_GUEST_ABI al_GenAuxiliaryEffectSlots(i32 n, u32* out) {
  if (!out || n < 0) { set_al(AL_INVALID_VALUE); return; }
  for (i32 i = 0; i < n; ++i) {
    u32 h = slot_alloc();
    if (!h) { set_al(AL_OUT_OF_MEMORY); return; }
    out[i] = h;
  }
}
void TRT_GUEST_ABI al_DeleteAuxiliaryEffectSlots(i32 n, const u32* hs) {
  if (!hs || n < 0) { set_al(AL_INVALID_VALUE); return; }
  for (i32 i = 0; i < n; ++i) slot_free(hs[i]);
}
u8 TRT_GUEST_ABI al_IsAuxiliaryEffectSlot(u32 h) {
  return slot_at(h) ? AL_TRUE : AL_FALSE;
}
void TRT_GUEST_ABI al_AuxiliaryEffectSloti(u32 h, u32 param, i32 value) {
  al_slot* s = slot_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  switch (param) {
    case AL_EFFECTSLOT_EFFECT:
      if (value && !effect_at((u32)value)) {
        set_al(AL_INVALID_NAME);
        return;
      }
      if (value && slot_effect_attached((u32)value, h)) {
        set_al(AL_INVALID_OPERATION);
        return;
      }
      s->effect = value ? (u32)value : 0;
      break;
    case AL_EFFECTSLOT_AUXILIARY_SEND_AUTO:
      if (value != 0 && value != 1) { set_al(AL_INVALID_VALUE); return; }
      s->auto_send = (u32)value;
      break;
    case AL_EFFECTSLOT_GAIN:
      s->gain = (float)value;
      break;
    default:
      set_al(AL_INVALID_ENUM);
      break;
  }
}
void TRT_GUEST_ABI al_AuxiliaryEffectSlotiv(u32 h, u32 param,
                                            const i32* vals) {
  if (!vals) { set_al(AL_INVALID_VALUE); return; }
  al_AuxiliaryEffectSloti(h, param, vals[0]);
}
void TRT_GUEST_ABI al_AuxiliaryEffectSlotf(u32 h, u32 param, float value) {
  al_slot* s = slot_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  switch (param) {
    case AL_EFFECTSLOT_GAIN: s->gain = value; break;
    default: set_al(AL_INVALID_ENUM); break;
  }
}
void TRT_GUEST_ABI al_AuxiliaryEffectSlotfv(u32 h, u32 param,
                                            const float* vals) {
  if (!vals) { set_al(AL_INVALID_VALUE); return; }
  al_AuxiliaryEffectSlotf(h, param, vals[0]);
}
void TRT_GUEST_ABI al_GetAuxiliaryEffectSloti(u32 h, u32 param, i32* out) {
  al_slot* s = slot_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  switch (param) {
    case AL_EFFECTSLOT_EFFECT: *out = (i32)s->effect; break;
    case AL_EFFECTSLOT_AUXILIARY_SEND_AUTO: *out = (i32)s->auto_send; break;
    case AL_EFFECTSLOT_GAIN: *out = (i32)s->gain; break;
    default: set_al(AL_INVALID_ENUM); break;
  }
}
void TRT_GUEST_ABI al_GetAuxiliaryEffectSlotiv(u32 h, u32 param, i32* out) {
  al_GetAuxiliaryEffectSloti(h, param, out);
}
void TRT_GUEST_ABI al_GetAuxiliaryEffectSlotf(u32 h, u32 param, float* out) {
  al_slot* s = slot_at(h);
  if (!s) { set_al(AL_INVALID_NAME); return; }
  if (!out) { set_al(AL_INVALID_VALUE); return; }
  switch (param) {
    case AL_EFFECTSLOT_GAIN: *out = s->gain; break;
    case AL_EFFECTSLOT_AUXILIARY_SEND_AUTO: *out = (float)s->auto_send; break;
    case AL_EFFECTSLOT_EFFECT: *out = (float)s->effect; break;
    default: set_al(AL_INVALID_ENUM); break;
  }
}
void TRT_GUEST_ABI al_GetAuxiliaryEffectSlotfv(u32 h, u32 param, float* out) {
  al_GetAuxiliaryEffectSlotf(h, param, out);
}

// ---- ALC ----
void* TRT_GUEST_ABI alc_OpenDevice(const char* name) {
  char line[128];
  snprintf(line, sizeof(line), "openal: alcOpenDevice(\"%s\") -> device",
           name ? name : "(null)");
  log_line(line);
  return (void*)0x1A11;  // non-null token
}
u8 TRT_GUEST_ABI alc_CloseDevice(void* dev) {
  (void)dev;
  return AL_TRUE;
}
u32 TRT_GUEST_ABI alc_GetError(void* dev) {
  (void)dev;
  const u32 e = g_alc_error;
  g_alc_error = ALC_NO_ERROR;
  return e;
}
const char* TRT_GUEST_ABI alc_GetString(void* dev, u32 param) {
  (void)dev;
  switch (param) {
    case ALC_DEFAULT_DEVICE_SPECIFIER:
    case ALC_DEVICE_SPECIFIER:
      return "Tiramisu XAudio2";
    case ALC_EXTENSIONS:
      return k_alc_exts;
    default:
      set_alc(ALC_INVALID_ENUM);
      return "";
  }
}
u8 TRT_GUEST_ABI alc_IsExtensionPresent(void* dev, const char* name) {
  (void)dev;
  if (!name) return AL_FALSE;
  return ascii_ieq(name, "ALC_EXT_EFX") ? AL_TRUE : AL_FALSE;
}
void* TRT_GUEST_ABI alc_GetProcAddress(void* dev, const char* name) {
  (void)dev;
  void* p = openal_alc_lookup(name);
  if (p) return p;
  char line[128];
  snprintf(line, sizeof(line), "openal: alcGetProcAddress(\"%s\") -> null",
           name ? name : "?");
  log_line(line);
  return nullptr;
}
u32 TRT_GUEST_ABI alc_GetEnumValue(void* dev, const char* name) {
  (void)dev;
  if (!name) return 0;
  struct EnumName { const char* name; u32 value; };
  static const EnumName k_enums[] = {
      {"ALC_MAJOR_VERSION", ALC_MAJOR_VERSION},
      {"ALC_MINOR_VERSION", ALC_MINOR_VERSION},
      {"ALC_ATTRIBUTES_SIZE", ALC_ATTRIBUTES_SIZE},
      {"ALC_ALL_ATTRIBUTES", ALC_ALL_ATTRIBUTES},
      {"ALC_DEFAULT_DEVICE_SPECIFIER", ALC_DEFAULT_DEVICE_SPECIFIER},
      {"ALC_DEVICE_SPECIFIER", ALC_DEVICE_SPECIFIER},
      {"ALC_EXTENSIONS", ALC_EXTENSIONS},
      {"ALC_EFX_MAJOR_VERSION", ALC_EFX_MAJOR_VERSION},
      {"ALC_EFX_MINOR_VERSION", ALC_EFX_MINOR_VERSION},
      {"ALC_MAX_AUXILIARY_SENDS", ALC_MAX_AUXILIARY_SENDS},
  };
  for (const EnumName& e : k_enums)
    if (strcmp(name, e.name) == 0) return e.value;
  return 0;
}
void* TRT_GUEST_ABI alc_CreateContext(void* dev, const u32* attrs) {
  (void)dev; (void)attrs;
  return (void*)0x1A12;
}
u8 TRT_GUEST_ABI alc_MakeContextCurrent(void* ctx) {
  (void)ctx;
  return AL_TRUE;
}
void TRT_GUEST_ABI alc_DestroyContext(void* ctx) { (void)ctx; }
void TRT_GUEST_ABI alc_ProcessContext(void* ctx) { (void)ctx; }
void TRT_GUEST_ABI alc_SuspendContext(void* ctx) { (void)ctx; }
void TRT_GUEST_ABI alc_GetIntegerv(void* dev, u32 param, u32 size, u32* out) {
  (void)dev;
  if (!out || !size) { set_alc(ALC_INVALID_VALUE); return; }
  switch (param) {
    case ALC_MAJOR_VERSION: out[0] = 1; break;
    case ALC_MINOR_VERSION: out[0] = 1; break;
    case ALC_ATTRIBUTES_SIZE: out[0] = 0; break;
    case ALC_ALL_ATTRIBUTES:
      for (u32 i = 0; i < size; ++i) out[i] = 0;
      break;
    case ALC_EFX_MAJOR_VERSION: out[0] = 1; break;
    case ALC_EFX_MINOR_VERSION: out[0] = 0; break;
    case ALC_MAX_AUXILIARY_SENDS: out[0] = 4; break;
    default: set_alc(ALC_INVALID_ENUM); break;
  }
}

// ---- the pump the guest calls to keep audio flowing ----
// Minecraft's loop: play -> every frame poll AL_BUFFERS_PROCESSED ->
// unqueue -> refill. We give the guest a manual pump: the drain happens
// here instead of a background thread (deterministic, testable offline).
u32 TRT_GUEST_ABI trt_openal_pump(u32 max_per_source) {
  if (!g_submit) trt_audio_get_hooks(&g_submit, &g_submit_user);
  u32 drained = 0;
  for (u32 i = 0; i < k_max_srcs; ++i) {
    al_src* s = &g_srcs[i];
    if (!s->alive || s->state != AL_PLAYING) continue;
    for (u32 k = 0; k < max_per_source; ++k) {
      if (!src_drain_one(s)) break;
      ++drained;
      if (s->queue_head == s->queue_tail) {
        // queue exhausted
        if (s->looping && s->queue_tail) {
          s->queue_head = 0;  // loop to the start
          al_buf* lb = buf_at(s->queue[0]);
          s->offset_frames =
              (lb && lb->loop_end > lb->loop_start) ? lb->loop_start : 0;
        } else {
          s->state = AL_STOPPED;
          s->offset_frames = 0;
        }
        break;
      }
    }
  }
  return drained;
}

static const trt_named_fn k_al_fns[] = {
    {"alGetError", (void*)&al_GetError},
    {"alEnable", (void*)&al_Enable},
    {"alDisable", (void*)&al_Disable},
    {"alIsEnabled", (void*)&al_IsEnabled},
    {"alGetString", (void*)&al_GetString},
    {"alIsExtensionPresent", (void*)&al_IsExtensionPresent},
    {"alGetProcAddress", (void*)&al_GetProcAddress},
    {"alGetEnumValue", (void*)&al_GetEnumValue},
    {"alListenerf", (void*)&al_Listenerf},
    {"alListener3f", (void*)&al_Listener3f},
    {"alListenerfv", (void*)&al_Listenerfv},
    {"alGetListenerf", (void*)&al_GetListenerf},
    {"alGetListener3f", (void*)&al_GetListener3f},
    {"alGetListenerfv", (void*)&al_GetListenerfv},
    {"alDistanceModel", (void*)&al_DistanceModel},
    {"alSpeedOfSound", (void*)&al_SpeedOfSound},
    {"alDopplerFactor", (void*)&al_DopplerFactor},
    {"alGenBuffers", (void*)&al_GenBuffers},
    {"alDeleteBuffers", (void*)&al_DeleteBuffers},
    {"alIsBuffer", (void*)&al_IsBuffer},
    {"alBufferData", (void*)&al_BufferData},
    {"alGetBufferi", (void*)&al_GetBufferi},
    {"alBufferiv", (void*)&al_Bufferiv},
    {"alGetBufferiv", (void*)&al_GetBufferiv},
    {"alGenSources", (void*)&al_GenSources},
    {"alDeleteSources", (void*)&al_DeleteSources},
    {"alIsSource", (void*)&al_IsSource},
    {"alSourcei", (void*)&al_Sourcei},
    {"alSource3i", (void*)&al_Source3i},
    {"alGetSourcei", (void*)&al_GetSourcei},
    {"alSourcef", (void*)&al_Sourcef},
    {"alGetSourcef", (void*)&al_GetSourcef},
    {"alSource3f", (void*)&al_Source3f},
    {"alSourcePlay", (void*)&al_SourcePlay},
    {"alSourcePlayv", (void*)&al_SourcePlay_v},
    {"alSourceStop", (void*)&al_SourceStop},
    {"alSourceStopv", (void*)&al_SourceStop_v},
    {"alSourcePause", (void*)&al_SourcePause},
    {"alSourcePausev", (void*)&al_SourcePause_v},
    {"alSourceQueueBuffers", (void*)&al_SourceQueueBuffers},
    {"alSourceUnqueueBuffers", (void*)&al_SourceUnqueueBuffers},
    {"alGenEffects", (void*)&al_GenEffects},
    {"alDeleteEffects", (void*)&al_DeleteEffects},
    {"alIsEffect", (void*)&al_IsEffect},
    {"alEffecti", (void*)&al_Effecti},
    {"alEffectiv", (void*)&al_Effectiv},
    {"alEffectf", (void*)&al_Effectf},
    {"alEffectfv", (void*)&al_Effectfv},
    {"alGetEffecti", (void*)&al_GetEffecti},
    {"alGetEffectiv", (void*)&al_GetEffectiv},
    {"alGetEffectf", (void*)&al_GetEffectf},
    {"alGetEffectfv", (void*)&al_GetEffectfv},
    {"alGenFilters", (void*)&al_GenFilters},
    {"alDeleteFilters", (void*)&al_DeleteFilters},
    {"alIsFilter", (void*)&al_IsFilter},
    {"alFilteri", (void*)&al_Filteri},
    {"alFilteriv", (void*)&al_Filteriv},
    {"alFilterf", (void*)&al_Filterf},
    {"alFilterfv", (void*)&al_Filterfv},
    {"alGetFilteri", (void*)&al_GetFilteri},
    {"alGetFilteriv", (void*)&al_GetFilteriv},
    {"alGetFilterf", (void*)&al_GetFilterf},
    {"alGetFilterfv", (void*)&al_GetFilterfv},
    {"alGenAuxiliaryEffectSlots", (void*)&al_GenAuxiliaryEffectSlots},
    {"alDeleteAuxiliaryEffectSlots", (void*)&al_DeleteAuxiliaryEffectSlots},
    {"alIsAuxiliaryEffectSlot", (void*)&al_IsAuxiliaryEffectSlot},
    {"alAuxiliaryEffectSloti", (void*)&al_AuxiliaryEffectSloti},
    {"alAuxiliaryEffectSlotiv", (void*)&al_AuxiliaryEffectSlotiv},
    {"alAuxiliaryEffectSlotf", (void*)&al_AuxiliaryEffectSlotf},
    {"alAuxiliaryEffectSlotfv", (void*)&al_AuxiliaryEffectSlotfv},
    {"alGetAuxiliaryEffectSloti", (void*)&al_GetAuxiliaryEffectSloti},
    {"alGetAuxiliaryEffectSlotiv", (void*)&al_GetAuxiliaryEffectSlotiv},
    {"alGetAuxiliaryEffectSlotf", (void*)&al_GetAuxiliaryEffectSlotf},
    {"alGetAuxiliaryEffectSlotfv", (void*)&al_GetAuxiliaryEffectSlotfv},
    {"trt_openal_pump", (void*)&trt_openal_pump},
};
static const trt_named_fn k_alc_fns[] = {
    {"alcOpenDevice", (void*)&alc_OpenDevice},
    {"alcCloseDevice", (void*)&alc_CloseDevice},
    {"alcGetError", (void*)&alc_GetError},
    {"alcGetString", (void*)&alc_GetString},
    {"alcIsExtensionPresent", (void*)&alc_IsExtensionPresent},
    {"alcGetProcAddress", (void*)&alc_GetProcAddress},
    {"alcGetEnumValue", (void*)&alc_GetEnumValue},
    {"alcCreateContext", (void*)&alc_CreateContext},
    {"alcMakeContextCurrent", (void*)&alc_MakeContextCurrent},
    {"alcDestroyContext", (void*)&alc_DestroyContext},
    {"alcProcessContext", (void*)&alc_ProcessContext},
    {"alcSuspendContext", (void*)&alc_SuspendContext},
    {"alcGetIntegerv", (void*)&alc_GetIntegerv},
};
static const u32 k_al_fn_count = (u32)(sizeof(k_al_fns) / sizeof(k_al_fns[0]));
static const u32 k_alc_fn_count =
    (u32)(sizeof(k_alc_fns) / sizeof(k_alc_fns[0]));

static void* openal_lookup_table(const trt_named_fn* fns, u32 count,
                                 const char* name) {
  if (!name) return nullptr;
  for (u32 i = 0; i < count; ++i)
    if (strcmp(name, fns[i].name) == 0) return fns[i].fn;
  return nullptr;
}
static void* openal_al_lookup(const char* name) {
  return openal_lookup_table(k_al_fns, k_al_fn_count, name);
}
static void* openal_alc_lookup(const char* name) {
  void* p = openal_lookup_table(k_alc_fns, k_alc_fn_count, name);
  if (!p) p = openal_lookup_table(k_al_fns, k_al_fn_count, name);
  return p;
}

int trt_bridge_register_openal(void) {
  static trt_named_fn k_all[sizeof(k_al_fns) / sizeof(k_al_fns[0]) +
                            sizeof(k_alc_fns) / sizeof(k_alc_fns[0])];
  u32 n = 0;
  for (u32 i = 0; i < k_al_fn_count; ++i) k_all[n++] = k_al_fns[i];
  for (u32 i = 0; i < k_alc_fn_count; ++i) k_all[n++] = k_alc_fns[i];
  trt_module_register("openal32.dll", TRT_ROUTE_BUILTIN, k_all, (int)n);
  trt_module_register("OpenAL32.dll", TRT_ROUTE_BUILTIN, k_all, (int)n);
  return 0;
}

}  // extern "C"
