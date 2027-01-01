// tiramisu/src/trt/bridge_fmod.cpp
// FMOD audio bridge — fmodex.dll (FMOD Ex 4.x), fmod.dll / fmodstudio.dll
// (FMOD Studio 1.x/2.x). The C exports are the ABI for both families (the
// C++ API is inline wrappers over them), and the core lifecycle names are
// identical, so one table serves all five module names.
//
// Honest-audio model:
//  - WAV/PCM sounds DECODE for real (RIFF parse -> PCM 8/16/24/32/float) and
//    play through the host mixer (trt_audio_submit_voice) at real volume.
//  - Looping sounds are fed by a bridge scheduler thread that re-pushes the
//    decoded PCM until the channel stops (the mixer FIFO absorbs it).
//  - Compressed payloads (OGG/MP3/FSB banks) have NO decoder in the runtime
//    yet: the sound handle is real, play/channel control work, audio is
//    SILENT with a named one-time log per sound ("decoder pending"). The
//    game boots and its audio state machine runs — a named work item, never
//    a fake success.
//  - Configuration setters (output mode, speaker mode, DSP buffer size)
//    accept and record: the runtime has exactly one real output path, so
//    accepting the configuration IS the truthful answer.
#include "bridge_fmod.h"
#include "audio_codecs.h"
#include "bridge_audio.h"
#include "thunk.h"
#include "trt.h"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <stdio.h>
#include <thread>
#include <utility>

// vendored stb_vorbis 1.24 (public domain, src/trt/vendor_stb_vorbis.c):
// makes OGG payloads DECODE for real — the biggest FMOD payload class
extern "C" {
typedef struct stb_vorbis stb_vorbis;
typedef struct {
  unsigned int sample_rate;
  int channels;
  unsigned int setup_memory_required;
  unsigned int setup_temp_memory_required;
  unsigned int temp_memory_required;
  int max_frame_size;
} stb_vorbis_info;
stb_vorbis* stb_vorbis_open_memory(const unsigned char* data, int len,
                                   int* error_ret, const void* alloc);
void stb_vorbis_close(stb_vorbis* f);
stb_vorbis_info stb_vorbis_get_info(stb_vorbis* f);
int stb_vorbis_get_frame_short_interleaved(stb_vorbis* f, int num_c,
                                           short* buffer, int num_shorts);
}

// vendored dr_mp3 (public domain / MIT-0, src/trt/vendor_dr_mp3.c): MP3 is
// the last common FMOD payload class that was a named-silent path.
extern "C" {
// dr_mp3.h sets DR_MP3_NO_STDIO itself; the implementation TU does the same.
#include "vendor_dr_mp3.h"
}
#include <stdlib.h>
#include <string.h>
#include <time.h>

namespace fmodlog {
static void line(const char* s) { trt_core_log(s); }
}  // namespace fmodlog
#define log_line(s_) fmodlog::line(s_)

namespace {

// ---- FMOD result codes (public constants) ----
// FMOD_RESULT values (FMOD Studio 2.02 public enum, fmod_common.h).
// The old values here (INVALID_HANDLE=5, UNSUPPORTED=35,
// FILE_NOT_FOUND=22, INVALID_PARAM=3) were invented and did not match the
// SDK; the managed wrapper compares against the real enum (notably
// ERR_EVENT_NOTFOUND=70), so wrong values corrupt error handling.
// Fixed 2026-11-20 (dllmap1).
constexpr int FMOD_OK_ = 0;
constexpr int FMOD_ERR_INVALID_PARAM_ = 28;
constexpr int FMOD_ERR_INVALID_HANDLE_ = 27;
constexpr int FMOD_ERR_FILE_NOT_FOUND_ = 15;
[[maybe_unused]] constexpr int FMOD_ERR_UNSUPPORTED_ = 64;
[[maybe_unused]] constexpr int FMOD_ERR_NOTREADY_ = 43;

// ---- FMOD mode flags (subset the bridge reads) ----
[[maybe_unused]] constexpr u32 FMOD_LOOP_OFF_ = 0x00000001u;
constexpr u32 FMOD_LOOP_NORMAL_ = 0x00000002u;
constexpr u32 FMOD_LOOP_BIDI_ = 0x00000004u;
constexpr u32 FMOD_OPENMEMORY_ = 0x00000800u;
[[maybe_unused]] constexpr u32 FMOD_OPENRAW_ = 0x00001000u;
constexpr u32 FMOD_CREATESTREAM_ = 0x00000080u;

// ---- object model ----
enum fmod_type : u32 {
  FM_T_SYSTEM = 1,
  FM_T_SOUND = 2,
  FM_T_CHANNEL = 3,
  FM_T_CHANNELGROUP = 4,
  FM_T_DSP = 5,
  FM_T_REVERB = 6,
  FM_T_DSP_CONNECTION = 7,
  FM_T_GLOBAL = 8,
  FM_T_ASYNC = 9,
};

struct fmod_3d {
  float pos[3];
  float vel[3];
  float orient[3];
  float cone_orient[3];
  float cone_outer_gain;
  float cone_inner_gain;
  float cone_time;
  float min_distance;
  float max_distance;
  float distance_factor;
  float doppler;
  float occlusion;
  float pan_level;
  float spread;
  float audibility;
};

struct fmod_sound {
  u8* alloc_base;          // the malloc'd base (freed on Release)
  u8* pcm;                 // decoded PCM (may point INSIDE alloc_base)
  u32 pcm_bytes;
  u32 rate;
  u32 channels;
  u32 bps;                 // bytes per sample
  u32 is_float;
  u32 mode;                // guest's FMOD_MODE
  u32 loop;                // 1 = looping (feeder re-pushes)
  u32 length_ms;           // decoded length; 0 for undecoded
  int silent;              // 1 = compressed, named decoder-pending
  char name[128];
  void* user;              // C++ API user-data pointer
  u32 open_state;
  u32 loop_count;
  u32 format;
  u32 num_subsounds;
};

struct fmod_obj;

struct fmod_channel {
  fmod_sound* snd;
  float volume;
  float pitch;
  int muted;
  int paused;
  int playing;
  int loop_count;
  u64 voice_id;
  int mode;
  float frequency;
  float pan;
  float audibility;
  float mix_level;
  float delay;
  u32 delay_type;
  float input_mix_left;
  float input_mix_right;
  float speaker_mix[8];
  float speaker_levels[8];
  fmod_3d d3d;
  float reverb[26];
  void* user;
  void* callback;
  void* callback_user;
  void* group;
  fmod_obj* dsp_head;
  void* current;          // current sound handle (opaque guest pointer)
  u64 pos_base_ns;        // accumulated playhead before the active segment
  u64 active_start_ns;    // steady-clock start of the active segment (0=paused)
};

struct fmod_channelgroup {
  float volume;
  float pitch;
  u32 mode;
  int mute;
  int paused;
  int playing;
  int occlusion;
  void* user;
  char name[128];
  int is_master;
  void* dsp_head;
  void* kids[32];
  int n_kids;
};

u64 fmod_now_ns() {
  return (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct fmod_dsp {
  u32 type;
  u32 plugin;
  int active;
  int bypassed;
  int num_inputs;
  int num_outputs;
  void* user;
  char name[64];
};

struct fmod_reverb {
  int active;
  float props[26];
  float ambient[26];
  float pos[3];
  float vel[3];
  float orient[3];
  void* user;
};

struct fmod_dsp_connection {
  float mix;
  float levels[8];
  int speaker;
  int channel;
  void* dsp;
};

struct fmod_system {
  u32 max_channels;
  u32 flags;
  u32 output;
  u32 speaker_mode;
  u32 dsp_len;
  u32 dsp_num;
  u32 software_channels;
  u32 software_format;
  u32 resampler;
  u32 num_3d_listeners;
  float listener_pos[3];
  float listener_vel[3];
  float listener_orient[3];
  float listener_orient_up[3];
  float reverb_props[2][26];
  void* advanced;
  int driver;
  void* callback;
  void* callback_user;
  int stream_buffer_size;
};

struct fmod_global {
  void* system;
};

struct fmod_async {
  void* system;
};

struct fmod_obj {
  u32 type;
  u32 magic;
  union {
    fmod_sound snd;
    fmod_channel ch;
    fmod_channelgroup grp;
    fmod_dsp dsp;
    fmod_reverb rev;
    fmod_dsp_connection conn;
    fmod_system sys;
    fmod_global glob;
    fmod_async async;
  };
};

constexpr u32 k_max_objs = 1024;
fmod_obj g_objs[k_max_objs];
u32 g_obj_count = 0;
u32 g_magic_seq = 0xF0D1u;

void* obj_make(u32 type) {
  if (g_obj_count >= k_max_objs) return nullptr;
  fmod_obj& o = g_objs[g_obj_count];
  memset(&o, 0, sizeof(o));
  o.type = type;
  o.magic = ++g_magic_seq;
  // handle = pointer to the slot (guest treats it as opaque)
  void* h = &g_objs[g_obj_count];
  ++g_obj_count;
  return h;
}

// A handle is only valid if it is the address of a slot start. The old range
// check accepted interior pointers (e.g. slot start + 1): reading the object
// through one is misaligned, and near the end of g_objs it reads past the
// array. Compare as integers so a foreign guest pointer is never the subject
// of a relational pointer comparison either.
bool obj_slot(void* h) {
  if (!h) return false;
  const uintptr_t p = (uintptr_t)h;
  const uintptr_t base = (uintptr_t)&g_objs[0];
  const uintptr_t end = base + sizeof(g_objs);
  if (p < base || p >= end) return false;
  return ((p - base) % sizeof(fmod_obj)) == 0;
}

fmod_obj* obj_check(void* h, u32 type) {
  if (!obj_slot(h)) return nullptr;
  fmod_obj* o = (fmod_obj*)h;
  if (o->type != type || o->magic == 0) return nullptr;
  return o;
}

void obj_take(void* h) {
  // type-agnostic retire: zero magic so future checks fail
  if (!obj_slot(h)) return;
  ((fmod_obj*)h)->magic = 0;
}

// ---- mixer feed ----
struct feeder_ent {
  fmod_channel* ch;
  u32 rate, channels, bps, is_float;
};
static feeder_ent g_feeders[32];
static u32 g_feeder_count = 0;
static void* g_feeder_thread = nullptr;
static volatile int g_feeder_run = 0;

void feeder_push_once(fmod_channel* fc) {
  fmod_sound* s = fc->snd;
  if (!s || !s->pcm) return;
  trt_audio_submit_voice(fc->voice_id, s->pcm, s->pcm_bytes, s->rate,
                         s->channels, s->bps, s->is_float, fc->volume);
}

// channel state (playing/paused/volume) is touched by the guest thread AND
// the feeder thread — measured data race (TSan gate) without this lock.
static std::mutex g_ch_mu;

void feeder_fn(void) {
  while (g_feeder_run) {
    int active = 0;
    unsigned longest_step = 50u;
    {  // ONE lock for registry + channel state; NO sleep inside it
      // (std::mutex is not recursive — and PlaySound must not wait 250ms
      // behind a sleeping feeder)
      std::lock_guard<std::mutex> lk(g_ch_mu);
      const u32 feeder_n = g_feeder_count;
      for (u32 i = 0; i < feeder_n; ++i) {
        fmod_channel* fc = g_feeders[i].ch;
        if (!fc || !fc->playing || fc->paused) continue;
        fmod_sound* s = fc->snd;
        if (!s || !s->pcm || !s->loop) continue;
        // re-push at ~1/2 the sound's duration, bounded to 250ms steps
        u32 dur_ms = s->length_ms;
        unsigned step = dur_ms ? (dur_ms / 2u) : 250u;
        if (step < 30u) step = 30u;
        if (step > 250u) step = 250u;
        if (step > longest_step) longest_step = step;
        feeder_push_once(fc);
        active = 1;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(active ? longest_step
                                                                 : 50u));
  }
}

void feeder_ensure(void) {
  if (g_feeder_thread) return;
  g_feeder_run = 1;
  try {
    g_feeder_thread = new std::thread(feeder_fn);  // detached; exits on run=0
  } catch (...) {
    g_feeder_run = 0;
    g_feeder_thread = nullptr;
  }
}

void feeder_drop(fmod_channel* fc) {
  std::lock_guard<std::mutex> lk(g_ch_mu);
  for (u32 i = 0; i < g_feeder_count; ++i)
    if (g_feeders[i].ch == fc) {
      g_feeders[i] = g_feeders[g_feeder_count - 1];
      --g_feeder_count;
      return;
    }
}

// ---- WAV decode (RIFF parse) ----
u32 rd32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }
u16 rd16(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }

int wav_decode(const u8* data, u32 size, fmod_sound* out) {
  if (size < 44 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4))
    return -1;
  u32 pos = 12;
  u16 fmt_tag = 0, channels = 0, bits = 0;
  u32 rate = 0;
  const u8* payload = nullptr;
  u32 payload_bytes = 0;
  while (pos + 8 <= size) {
    const u8* id = data + pos;
    u32 clen = rd32(data + pos + 4);
    pos += 8;
    // Compare in 64 bits: pos + clen as u32 wraps for a chunk length near
    // 4 GiB, which let a malformed header hand the mixer a payload length
    // far past the end of the buffer (and could walk pos backwards).
    if ((u64)pos + (u64)clen > (u64)size) break;
    if (!memcmp(id, "fmt ", 4) && clen >= 16) {
      fmt_tag = rd16(data + pos);
      channels = rd16(data + pos + 2);
      rate = rd32(data + pos + 4);
      bits = rd16(data + pos + 14);
    } else if (!memcmp(id, "data", 4)) {
      payload = data + pos;
      payload_bytes = clen;
    }
    pos += clen + (clen & 1u);
  }
  if (!payload || !channels || !rate) return -1;
  // The mixer indexes per-channel state for at most 8 channels; a corrupt
  // fmt chunk can declare up to 65535.
  if (channels > 8) return -1;
  if (fmt_tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) {
    out->pcm = (u8*)payload;
    out->pcm_bytes = payload_bytes;
    out->rate = rate;
    out->channels = channels;
    out->bps = bits / 8;
    out->is_float = 0;
  } else if (fmt_tag == 3 && (bits == 32 || bits == 64)) {
    out->pcm = (u8*)payload;
    out->pcm_bytes = payload_bytes;
    out->rate = rate;
    out->channels = channels;
    out->bps = 4;  // f64 truncated to f32 by the mixer's reader
    out->is_float = 1;
  } else {
    return -1;  // ADPCM/IEEE-in-wav variants: named by the caller
  }
  const u32 stride = out->channels * out->bps;
  out->length_ms = stride ? (u32)((u64)(out->pcm_bytes / stride) * 1000ull /
                                  out->rate)
                          : 0;
  return 0;
}

// RAW PCM via exinfo (FMOD_OPENRAW / FMOD_OPENMEMORY with exinfo): the guest
// hands us the layout directly.
[[maybe_unused]] int raw_decode(const void* /*data*/, u32 size, const void* exinfo, fmod_sound* out) {
  if (!exinfo) return -1;
  // FMOD_CREATESOUNDEXINFO layout (x64): cbsize(4) length(4) ... decodeoffset
  // (4) ... numchannels(+0x24?) — offsets differ across versions; read the
  // two fields the docs pin: length at +4, and use defaultformat when the
  // guest sets FMOD_OPENRAW. conservative: require the caller's exinfo
  // cbsize >= 0x40 and read defaultfrequency/decodeformat conservatively.
  const u32* ex = (const u32*)exinfo;
  if (ex[0] < 0x40) return -1;
  // defaultfrequency at +0x28? — versions vary; only trust length (+4) and
  // ask the guest's mode for the rest. RAW without a decodable layout is
  // named unsupported rather than guessed.
  (void)size;
  (void)out;
  return -1;
}

// OGG/vorbis full decode -> s16 interleaved PCM (owned; the caller frees).
int ogg_decode(const u8* data, u32 size, fmod_sound* out) {
  int err = 0;
  stb_vorbis* v = stb_vorbis_open_memory(data, (int)size, &err, nullptr);
  if (!v) return -1;
  const stb_vorbis_info info = stb_vorbis_get_info(v);
  if (!info.channels || info.channels > 8 || !info.sample_rate) {
    stb_vorbis_close(v);
    return -1;
  }
  // Same decode budget as the shared codecs (trt_fsb5_sample_sane): a
  // crafted stream must not grow the PCM buffer without bound.
  constexpr u32 k_max_frames = 20000000u;
  u32 cap_frames = 1u << 16;
  short* pcm = (short*)malloc((size_t)cap_frames * info.channels * sizeof(short));
  if (!pcm) {
    stb_vorbis_close(v);
    return -1;
  }
  u32 total = 0;
  bool too_long = false;
  short frame_buf[8192 * 2];
  int n;
  while ((n = stb_vorbis_get_frame_short_interleaved(v, info.channels,
                                                     frame_buf, 8192 * 2)) > 0) {
    if (total > k_max_frames || (u32)n > k_max_frames - total) {
      too_long = true;
      break;
    }
    const u32 need = (total + (u32)n) * (u32)info.channels;
    if (need > cap_frames * (u32)info.channels) {
      while (need > cap_frames * (u32)info.channels) cap_frames <<= 1;
      short* np = (short*)realloc(pcm, (size_t)cap_frames * info.channels * sizeof(short));
      if (!np) {
        free(pcm);
        stb_vorbis_close(v);
        return -1;
      }
      pcm = np;
    }
    memcpy(pcm + total * info.channels, frame_buf,
           (size_t)n * info.channels * sizeof(short));
    total += (u32)n;
  }
  stb_vorbis_close(v);
  if (!total || too_long) {
    free(pcm);
    return -1;
  }
  out->alloc_base = (u8*)pcm;  // the decoded buffer is the owned base
  out->pcm = (u8*)pcm;
  out->pcm_bytes = total * (u32)info.channels * 2u;
  out->rate = info.sample_rate;
  out->channels = (u32)info.channels;
  out->bps = 2;
  out->is_float = 0;
  out->length_ms = (u32)((u64)total * 1000ull / info.sample_rate);
  return 0;
}

// MP3 full decode -> s16 interleaved PCM (owned; the caller frees).
// Same ownership contract as ogg_decode: alloc_base == the decoded buffer.
int mp3_decode(const u8* data, u32 size, fmod_sound* out) {
  drmp3 mp3{};
  if (!drmp3_init_memory(&mp3, data, (size_t)size, nullptr)) return -1;
  const drmp3_uint64 frames = drmp3_get_pcm_frame_count(&mp3);
  const u32 rate = mp3.sampleRate;
  const u32 channels = mp3.channels;
  if (!frames || frames > (drmp3_uint64)(1u << 26) || !rate || !channels ||
      channels > 8) {
    drmp3_uninit(&mp3);
    return -1;
  }
  short* pcm = (short*)malloc((size_t)frames * channels * sizeof(short));
  if (!pcm) {
    drmp3_uninit(&mp3);
    return -1;
  }
  const drmp3_uint64 got = drmp3_read_pcm_frames_s16(&mp3, frames, pcm);
  drmp3_uninit(&mp3);
  if (!got) {
    free(pcm);
    return -1;
  }
  out->alloc_base = (u8*)pcm;
  out->pcm = (u8*)pcm;
  out->pcm_bytes = (u32)(got * channels * 2u);
  out->rate = rate;
  out->channels = channels;
  out->bps = 2;
  out->is_float = 0;
  out->length_ms = (u32)(got * 1000ull / rate);
  return 0;
}

// MP3 containers: ID3 tag, or a bare MPEG frame sync.
int is_mp3(const u8* d, u32 n) {
  if (n < 4) return 0;
  if (!memcmp(d, "ID3", 3)) return 1;
  if (d[0] == 0xFF && (d[1] & 0xE0) == 0xE0) return 1;
  return 0;
}

int is_compressed(const u8* d, u32 n) {
  if (n < 4) return 1;
  if (!memcmp(d, "OggS", 4)) return 1;               // ogg/vorbis
  if (!memcmp(d, "FSB", 3)) return 1;                // FMOD sound bank
  if (!memcmp(d, "ID3", 3) || (d[0] == 0xFF && (d[1] & 0xE0) == 0xE0))
    return 1;                                        // mp3
  if (!memcmp(d, "RIFF", 4)) return 0;               // wav: decodable
  return 1;                                          // unknown container
}

}  // namespace

extern "C" {

// ---- lifecycle ----
int TRT_GUEST_ABI fmod_System_Create(const void* mem, void** out) {
  (void)mem;
  if (!out) return FMOD_ERR_INVALID_PARAM_;
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_SYSTEM);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  *out = o;
  log_line("fmod: FMOD_System_Create -> system handle (host mixer backend)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Release(void* sys) {
  if (!obj_check(sys, FM_T_SYSTEM)) return FMOD_ERR_INVALID_HANDLE_;
  obj_take(sys);
  log_line("fmod: FMOD_System_Release -> released");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Init(void* sys, u32 maxchannels, u32 flags,
                                   void* extra) {
  (void)maxchannels;
  (void)flags;
  (void)extra;
  if (!obj_check(sys, FM_T_SYSTEM)) return FMOD_ERR_INVALID_HANDLE_;
  feeder_ensure();
  char line[128];
  snprintf(line, sizeof(line),
           "fmod: FMOD_System_Init(maxch=%u) -> FMOD_OK (host mixer, 48k stereo)",
           maxchannels);
  log_line(line);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Close(void* sys) {
  if (!obj_check(sys, FM_T_SYSTEM)) return FMOD_ERR_INVALID_HANDLE_;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Update(void* sys) {
  (void)sys;  // the mixer runs host-side; update is a no-op pump
  return FMOD_OK_;
}

// ---- sounds ----
int TRT_GUEST_ABI fmod_System_CreateSound(void* sys, const void* name_or_data,
                                          u32 mode, void* exinfo, void** out) {
  if (!obj_check(sys, FM_T_SYSTEM) || !out) return FMOD_ERR_INVALID_PARAM_;
  *out = nullptr;
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_SOUND);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  fmod_sound* s = &o->snd;
  s->mode = mode;

  const u8* data = nullptr;
  u32 size = 0;
  char label[128] = "(memory)";

  if (mode & FMOD_OPENMEMORY_) {
    // FMOD_CREATESOUNDEXINFO: length at +4
    const u32* ex = (const u32*)exinfo;
    size = (ex && ex[0] >= 8) ? ex[1] : 0;
    data = (const u8*)name_or_data;
    if (!data || !size || size > (64u << 20)) {
      obj_take(o);
      return FMOD_ERR_INVALID_PARAM_;
    }
    // OPENMEMORY payloads are guest-owned (and may be freed the moment
    // CreateSound returns), so the decode paths must never read them later.
    // Take an owned copy: this is also what makes memory-backed sounds
    // decodable at all — previously any OPENMEMORY sound fell into the
    // "no alloc_base" branch and was silent.
    u8* copy = (u8*)malloc(size);
    if (!copy) {
      obj_take(o);
      return FMOD_ERR_INVALID_PARAM_;
    }
    memcpy(copy, data, size);
    data = copy;
    s->alloc_base = copy;
  } else {
    // guest file path (char*): resolve through the VFS like CreateFileW
    const char* path8 = (const char*)name_or_data;
    if (!path8 || !path8[0]) {
      obj_take(o);
      return FMOD_ERR_INVALID_PARAM_;
    }
    snprintf(label, sizeof(label), "%s", path8);
    u16 wpath[512];
    u32 n = 0;
    for (; path8[n] && n < 511; ++n) wpath[n] = (u16)(u8)path8[n];
    wpath[n] = 0;
    char host_path[1024];
    if (trt_vfs_resolve_utf16_rw(wpath, 0, host_path, sizeof(host_path)) != 0) {
      char line[224];
      snprintf(line, sizeof(line),
               "fmod: CreateSound(%s) -> FMOD_ERR_FILE_NOT_FOUND (VFS)", label);
      log_line(line);
      obj_take(o);
      return FMOD_ERR_FILE_NOT_FOUND_;
    }
    FILE* f = fopen(host_path, "rb");
    if (!f) {
      char line[224];
      snprintf(line, sizeof(line),
               "fmod: CreateSound(%s) -> FMOD_ERR_FILE_NOT_FOUND", label);
      log_line(line);
      obj_take(o);
      return FMOD_ERR_FILE_NOT_FOUND_;
    }
    fseek(f, 0, SEEK_END);
    const long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz > 0 && fsz < (64 << 20)) {
      u8* buf = (u8*)malloc((size_t)fsz);
      if (buf && fread(buf, 1, (size_t)fsz, f) == (size_t)fsz) {
        data = buf;
        size = (u32)fsz;
        s->alloc_base = buf;  // ownership: the BASE is freed on Sound_Release
      } else {
        free(buf);
      }
    }
    fclose(f);
    if (!data) {
      char line[224];
      snprintf(line, sizeof(line), "fmod: CreateSound(%s) -> read failed", label);
      log_line(line);
      obj_take(o);
      return FMOD_ERR_FILE_NOT_FOUND_;
    }
  }

  if (s->alloc_base) {
    // we own the buffer: try WAV, else classify
    fmod_sound tmp{};
    if (wav_decode(data, size, &tmp) == 0) {
      // steal the payload pointers into the persistent sound (no copy: the
      // buffer is ours for the handle's lifetime; pcm may point INSIDE
      // alloc_base — Release frees the base only)
      s->pcm = tmp.pcm;
      s->pcm_bytes = tmp.pcm_bytes;
      s->rate = tmp.rate;
      s->channels = tmp.channels;
      s->bps = tmp.bps;
      s->is_float = tmp.is_float;
      s->length_ms = tmp.length_ms;
      s->loop = (mode & (FMOD_LOOP_NORMAL_ | FMOD_LOOP_BIDI_)) ? 1 : 0;
    } else if (is_compressed(data, size) ||
               (size >= 44u && !memcmp(data, "RIFF", 4))) {
      // OGG: decode for real (stb_vorbis). The file buffer (alloc_base, when
      // we own it) feeds the decoder, then the decoded PCM replaces it.
      u8* old_base = s->alloc_base;
      const char* kind = "ogg";
      int decoded = ogg_decode(data, size, s);
      if (decoded != 0 && is_mp3(data, size)) {
        decoded = mp3_decode(data, size, s);
        kind = "mp3";
      }
      if (decoded != 0 && size >= 60u && !memcmp(data, "FSB5", 4)) {
        trt_decoded_pcm fsb_pcm{};
        if (trt_fsb5_decode_first_sample(data, size, &fsb_pcm) == 0 && fsb_pcm.samples) {
          s->alloc_base = reinterpret_cast<u8*>(fsb_pcm.samples);
          s->pcm = s->alloc_base;
          s->pcm_bytes = fsb_pcm.frames * fsb_pcm.channels * 2u;
          s->rate = fsb_pcm.rate;
          s->channels = fsb_pcm.channels;
          s->bps = 2;
          s->is_float = 0;
          s->length_ms = fsb_pcm.rate ? (u32)((u64)fsb_pcm.frames * 1000ull / fsb_pcm.rate) : 0;
          decoded = 0;
          kind = "fsb5";
        }
      }
      if (decoded != 0 && size >= 44u && !memcmp(data, "RIFF", 4)) {
        // WAV variants wav_decode doesn't pass through directly (e.g. IMA-ADPCM 0x0011)
        trt_decoded_pcm wav_pcm{};
        if (trt_decode_audio_buffer(data, size, &wav_pcm) == 0 && wav_pcm.samples) {
          s->alloc_base = reinterpret_cast<u8*>(wav_pcm.samples);
          s->pcm = s->alloc_base;
          s->pcm_bytes = wav_pcm.frames * wav_pcm.channels * 2u;
          s->rate = wav_pcm.rate;
          s->channels = wav_pcm.channels;
          s->bps = 2;
          s->is_float = 0;
          s->length_ms = wav_pcm.rate ? (u32)((u64)wav_pcm.frames * 1000ull / wav_pcm.rate) : 0;
          decoded = 0;
          kind = "wav-adpcm";
        }
      }
      s->alloc_base = (decoded == 0) ? s->alloc_base : nullptr;
      if (decoded == 0) {
        s->loop = (mode & (FMOD_LOOP_NORMAL_ | FMOD_LOOP_BIDI_)) ? 1 : 0;
        char line[224];
        snprintf(line, sizeof(line),
                 "fmod: CreateSound(%s) -> %s decoded (%ums, %uhz %uch, real "
                 "audio)", label, kind, s->length_ms, s->rate, s->channels);
        log_line(line);
      } else {
        s->pcm = nullptr;
        s->silent = 1;
        // Name the container class and the missing decoder. The channel is
        // still real (play/stop/volume work); only the PCM is absent.
        const char* fmt = "unknown container";
        if (size >= 4 && !memcmp(data, "OggS", 4)) fmt = "ogg (decode failed)";
        else if (size >= 3 && !memcmp(data, "FSB", 3)) fmt = "fsb bank (no decoder)";
        else if (size >= 3 && !memcmp(data, "ID3", 3)) fmt = "mp3 (no decoder)";
        else if (size >= 2 && data[0] == 0xFF && (data[1] & 0xE0) == 0xE0)
          fmt = "mp3 (no decoder)";
        else if (size >= 3 && !memcmp(data, "RIFF", 4)) fmt = "wav (decode failed)";
        char line[256];
        snprintf(line, sizeof(line),
                 "fmod: CreateSound(%s) -> %s: channel control real, audio "
                 "SILENT (named)", label, fmt);
        log_line(line);
      }
      if (old_base) free(old_base);  // data pointed inside it: free AFTER reading header/fmt
    } else {
      free(s->alloc_base);
      s->alloc_base = nullptr;
      s->pcm = nullptr;
      char line[256];
      snprintf(line, sizeof(line),
               "fmod: CreateSound(%s) -> undecodable container (%u bytes, "
               "named; handle valid, audio silent)", label, size);
      log_line(line);
      s->silent = 1;
    }
  } else {
    s->silent = 1;
  }
  snprintf(s->name, sizeof(s->name), "%s", label);
  *out = o;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_CreateStream(void* sys, const void* name_or_data,
                                           u32 mode, void* exinfo, void** out) {
  // streams decode identically at this layer (the mixer is the stream)
  return fmod_System_CreateSound(sys, name_or_data, mode | FMOD_CREATESTREAM_,
                                 exinfo, out);
}

int TRT_GUEST_ABI fmod_Sound_Release(void* snd) {
  fmod_obj* o = obj_check(snd, FM_T_SOUND);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  if (o->snd.alloc_base) free(o->snd.alloc_base);  // the base, never the
  o->snd.alloc_base = nullptr;                     // interior payload pointer
  o->snd.pcm = nullptr;
  obj_take(snd);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_SetMode(void* snd, u32 mode) {
  fmod_obj* o = obj_check(snd, FM_T_SOUND);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  o->snd.mode = mode;
  o->snd.loop = (mode & (FMOD_LOOP_NORMAL_ | FMOD_LOOP_BIDI_)) ? 1 : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetMode(void* snd, u32* mode) {
  fmod_obj* o = obj_check(snd, FM_T_SOUND);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  if (mode) *mode = o->snd.mode;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetLength(void* snd, u32* len, u32 unit) {
  fmod_obj* o = obj_check(snd, FM_T_SOUND);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  if (!len) return FMOD_ERR_INVALID_PARAM_;
  // unit 1 = milliseconds
  *len = (unit == 1) ? o->snd.length_ms : 0;
  return FMOD_OK_;
}

// ---- channels ----
// NOTE (dllmap1): the parameter order here used to be (sys,
// channel_or_index, sound) — swapped vs the real FMOD C API
// (sys, sound, channelgroup). Fixed to the real order; the Mono door and
// native games both pass sound second.
int TRT_GUEST_ABI fmod_System_PlaySound(void* sys, void* sound,
                                        void* channelgroup, int paused,
                                        void** out) {
  (void)sys;
  if (!out) return FMOD_ERR_INVALID_PARAM_;
  *out = nullptr;
  fmod_obj* so = obj_check(sound, FM_T_SOUND);
  if (!so) return FMOD_ERR_INVALID_HANDLE_;
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  fmod_channel* fc = &o->ch;
  {
    std::lock_guard<std::mutex> lk(g_ch_mu);
    fc->snd = &so->snd;
    fc->volume = 1.0f;
    fc->pitch = 1.0f;
    fc->muted = 0;
    fc->paused = paused ? 1 : 0;
    fc->playing = 1;
    fc->loop_count = (int)so->snd.loop_count;
    fc->frequency = so->snd.rate ? (float)so->snd.rate : 44100.0f;
    fc->group = channelgroup;
    fc->current = so;
    fc->pos_base_ns = 0;
    fc->active_start_ns = fc->paused ? 0 : fmod_now_ns();
    fc->voice_id = (u64)(uintptr_t)o * 2654435761ull + 1ull;
    if (!fc->paused && so->snd.pcm) feeder_push_once(fc);
  }
  if (!paused && so->snd.pcm && so->snd.loop) {
    { std::lock_guard<std::mutex> lk(g_ch_mu);
      if (g_feeder_count < 32) g_feeders[g_feeder_count++].ch = fc; }
    feeder_ensure();
  }
  if (so->snd.silent && so->snd.pcm == nullptr) {
    // one named line per silent sound (first play only: snd->silent acts as
    // the flag after the first play)
    char line[192];
    snprintf(line, sizeof(line),
             "fmod: PlaySound(%s) -> channel real, audio silent (decoder "
             "pending)",
             so->snd.name);
    log_line(line);
    so->snd.silent = 2;
  }
  *out = o;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Stop(void* ch) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  {
    std::lock_guard<std::mutex> lk(g_ch_mu);
    o->ch.playing = 0;
    o->ch.active_start_ns = 0;
  }
  feeder_drop(&o->ch);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetVolume(void* ch, float vol) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  { std::lock_guard<std::mutex> lk(g_ch_mu); o->ch.volume = vol; }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetVolume(void* ch, float* vol) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  { std::lock_guard<std::mutex> lk(g_ch_mu); if (vol) *vol = o->ch.volume; }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetPaused(void* ch, int paused) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  std::lock_guard<std::mutex> lk(g_ch_mu);
  const int np = paused ? 1 : 0;
  if (np == o->ch.paused) return FMOD_OK_;
  if (np) {
    if (o->ch.playing && o->ch.active_start_ns) {
      const u64 now = fmod_now_ns();
      if (now > o->ch.active_start_ns)
        o->ch.pos_base_ns += now - o->ch.active_start_ns;
    }
    o->ch.active_start_ns = 0;
  } else if (o->ch.playing) {
    o->ch.active_start_ns = fmod_now_ns();
  }
  o->ch.paused = np;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetPaused(void* ch, int* paused) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  { std::lock_guard<std::mutex> lk(g_ch_mu); if (paused) *paused = o->ch.paused; }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_IsPlaying(void* ch, int* playing) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  { std::lock_guard<std::mutex> lk(g_ch_mu); if (playing) *playing = o->ch.playing; }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetFrequency(void* ch, float freq) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  { std::lock_guard<std::mutex> lk(g_ch_mu); o->ch.frequency = freq; }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetFrequency(void* ch, float* freq) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  if (freq) {
    std::lock_guard<std::mutex> lk(g_ch_mu);
    *freq = o->ch.frequency > 0
                ? o->ch.frequency
                : (o->ch.snd && o->ch.snd->rate ? (float)o->ch.snd->rate
                                                 : 44100.0f);
  }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetPosition(void* ch, u32 pos, u32 unit) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  fmod_channel* c = &o->ch;
  u64 ms = 0;
  const u32 rate = (c->snd && c->snd->rate) ? c->snd->rate : 44100u;
  switch (unit) {
    case 1:  // FMOD_TIMEUNIT_MS
      ms = pos;
      break;
    case 2:  // FMOD_TIMEUNIT_PCM
      ms = ((u64)pos * 1000ull) / rate;
      break;
    case 4:  // FMOD_TIMEUNIT_PCMBYTES
    case 8: {  // FMOD_TIMEUNIT_RAWBYTES
      const u32 stride = c->snd ? c->snd->channels * c->snd->bps : 0u;
      const u64 frames = stride ? (u64)pos / stride : 0ull;
      ms = (frames * 1000ull) / rate;
      break;
    }
    default:
      return FMOD_ERR_INVALID_PARAM_;
  }
  std::lock_guard<std::mutex> lk(g_ch_mu);
  c->pos_base_ns = ms * 1000000ull;
  c->active_start_ns = (c->playing && !c->paused) ? fmod_now_ns() : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetLoopCount(void* ch, int loopcount) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  { std::lock_guard<std::mutex> lk(g_ch_mu); o->ch.loop_count = loopcount; }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetLoopCount(void* ch, int* loopcount) {
  fmod_obj* o = obj_check(ch, FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  if (!loopcount) return FMOD_ERR_INVALID_PARAM_;
  { std::lock_guard<std::mutex> lk(g_ch_mu); *loopcount = o->ch.loop_count; }
  return FMOD_OK_;
}

// ---- channel groups ----
int TRT_GUEST_ABI fmod_System_GetMasterChannelGroup(void* sys, void** out) {
  if (!obj_check(sys, FM_T_SYSTEM)) return FMOD_ERR_INVALID_HANDLE_;
  if (!out) return FMOD_ERR_INVALID_PARAM_;
  fmod_obj* g = (fmod_obj*)obj_make(FM_T_CHANNELGROUP);
  if (!g) return FMOD_ERR_INVALID_PARAM_;
  g->grp.volume = 1.0f;
  g->grp.pitch = 1.0f;
  g->grp.is_master = 1;
  *out = g;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_AddChannelGroup(void* grp, void* other) {
  (void)grp;
  (void)other;
  return FMOD_OK_;  // grouping is bookkeeping the mixer flattens
}

int TRT_GUEST_ABI fmod_ChannelGroup_SetVolume(void* grp, float vol) {
  fmod_obj* o = obj_check(grp, FM_T_CHANNELGROUP);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  o->grp.volume = vol;
  return FMOD_OK_;
}

// ---- configuration setters/getters: one real output path exists ----
int TRT_GUEST_ABI fmod_System_SetOutput(void* sys, u32 output) {
  if (fmod_obj* o = obj_check(sys, FM_T_SYSTEM)) o->sys.output = output;
  return FMOD_OK_;
}
int TRT_GUEST_ABI fmod_System_SetSpeakerMode(void* sys, u32 mode) {
  if (fmod_obj* o = obj_check(sys, FM_T_SYSTEM)) o->sys.speaker_mode = mode;
  return FMOD_OK_;
}
int TRT_GUEST_ABI fmod_System_SetDSPBufferSize(void* sys, u32 len, u32 num) {
  if (fmod_obj* o = obj_check(sys, FM_T_SYSTEM)) {
    o->sys.dsp_len = len;
    o->sys.dsp_num = num;
  }
  return FMOD_OK_;
}
int TRT_GUEST_ABI fmod_System_Init2(void* sys, u32 maxch, u32 flags, void* ex) {
  return fmod_System_Init(sys, maxch, flags, ex);
}
int TRT_GUEST_ABI fmod_Memory_Initialize(void* pool, u32 size,
                                          const void* funcs, u32 memtype) {
  (void)pool;
  (void)size;
  (void)funcs;
  (void)memtype;
  log_line("fmod: FMOD_Memory_Initialize -> accepted (bridge uses host heap)");
  return FMOD_OK_;
}
int TRT_GUEST_ABI fmod_Debug_Initialize(u32 flags, const char* filename,
                                        int mode) {
  (void)flags;
  (void)filename;
  (void)mode;
  return FMOD_OK_;
}

}  // extern "C"

// ---- registration ----


typedef int FMOD_RESULT;
typedef void* FMOD_ADVANCED_SETTINGS;
typedef int  FMOD_CHANNELINDEX;
typedef int  FMOD_SPEAKER;
const int FMOD_READY = 0;
const int FMOD_LOADING = 1;
const int FMOD_SOUND_TYPE_NORMAL = 0;
const int FMOD_SOUND_FORMAT_16 = 0;
const int FMOD_SOUND_FORMAT_32 = 1;
const int FMOD_DSP_PARAMETER_TYPE_FLOAT = 0;
typedef void* FMOD_DSP_DESCRIPTION;

// FMOD_VECTOR is {float x,y,z}; the bridge only needs the layout, not the SDK.
struct fmod_vector { float x, y, z; };

static inline void blob_set(void* dst, const void* src) {
  if (dst && src) memcpy(dst, src, 26 * sizeof(float));
}
static inline void blob_get(void* dst, const void* src) {
  if (dst && src) memcpy(dst, src, 26 * sizeof(float));
}

typedef void* FMOD_CHANNEL;
typedef void* FMOD_CHANNELGROUP;
typedef void* FMOD_SOUND;
typedef void* FMOD_DSP;
typedef void* FMOD_REVERB;
typedef void* FMOD_DSP_CONNECTION;
typedef int  FMOD_MODE;
typedef int  FMOD_TIMEUNIT;
typedef int  FMOD_DSP_TYPE;
typedef int  FMOD_SOUND_TYPE;
typedef int  FMOD_SOUND_FORMAT;
typedef int  FMOD_SPEAKERMODE;
typedef int  FMOD_PLUGINTYPE;
typedef int  FMOD_DSP_RESAMPLER;
typedef int  FMOD_OPENSTATE;
typedef int  FMOD_DELAYTYPE;
typedef int  FMOD_DSP_PARAMETER_TYPE;
typedef void* FMOD_DSP_PROCESSOR;
typedef void* FMOD_SYSTEM_CALLBACK;
typedef void* FMOD_CHANNEL_CALLBACK;
typedef void* FMOD_FILE_SYSTEM_CALLBACK;
typedef int  FMOD_SYSTEM_CALLBACK_TYPE;
typedef void* FMOD_MEMORY_USAGE_DETAILS;
typedef void* FMOD_3D_ROLLOFF_SCALE;
typedef int  FMOD_DSP_PARAMETER_TYPE_FLOAT_VALUE_PLACEHOLDER;

static fmod_obj* as_obj(void* h, u32 t) { return obj_check(h, t); }
static fmod_sound* snd_of(void* h) { fmod_obj* o = as_obj(h, FM_T_SOUND); return o ? &o->snd : nullptr; }
static fmod_channel* ch_of(void* h) { fmod_obj* o = as_obj(h, FM_T_CHANNEL); return o ? &o->ch : nullptr; }
static fmod_channelgroup* grp_of(void* h) { fmod_obj* o = as_obj(h, FM_T_CHANNELGROUP); return o ? &o->grp : nullptr; }
static fmod_dsp* dsp_of(void* h) { fmod_obj* o = as_obj(h, FM_T_DSP); return o ? &o->dsp : nullptr; }
static fmod_reverb* rev_of(void* h) { fmod_obj* o = as_obj(h, FM_T_REVERB); return o ? &o->rev : nullptr; }
static fmod_system* sys_of(void* h) { fmod_obj* o = as_obj(h, FM_T_SYSTEM); return o ? &o->sys : nullptr; }
int TRT_GUEST_ABI fmod_System_GetNumDrivers(void* sys, int* numdrivers) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (numdrivers) *numdrivers = 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetDriverCaps(void* sys, int driver, int* bitdepth, int* channels, FMOD_SPEAKERMODE* speaker_mode) {
  (void)driver;
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (bitdepth) *bitdepth = 0;
  if (channels) *channels = 0;
  if (speaker_mode) *speaker_mode = 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetDriver(void* sys, int driver) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  fmod_system* s = sys_of(sys);
  s->driver = driver;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetNum3DListeners(void* sys, int* numlisteners) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (numlisteners) *numlisteners = sys_of(sys)->num_3d_listeners;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Set3DNumListeners(void* sys, int numlisteners) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  sys_of(sys)->num_3d_listeners = numlisteners > 0 ? numlisteners : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Get3DListenerAttributes(void* sys, int* numlisteners, void* pos, void* vel, void* orient) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (numlisteners) *numlisteners = s->num_3d_listeners;
  if (pos) memcpy(pos, s->listener_pos, 3 * sizeof(float));
  if (vel) memcpy(vel, s->listener_vel, 3 * sizeof(float));
  if (orient) memcpy(orient, s->listener_orient, 3 * sizeof(float));
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Set3DListenerAttributes(void* sys, int numlisteners,
                                                     const void* pos,
                                                     const void* vel,
                                                     const void* orient) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (pos) memcpy(s->listener_pos, pos, 3 * sizeof(float));
  if (vel) memcpy(s->listener_vel, vel, 3 * sizeof(float));
  if (orient) memcpy(s->listener_orient, orient, 3 * sizeof(float));
  s->num_3d_listeners = numlisteners > 0 ? numlisteners : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Get3DSettings(void* sys, float* max_distance, float* rolloff_factor, FMOD_3D_ROLLOFF_SCALE* rolloff_scale) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  (void)rolloff_scale;
  if (max_distance) *max_distance = 0.0f;
  if (rolloff_factor) *rolloff_factor = 1.0f;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_Set3DSettings(void* sys, const float* max_distance, const float* rolloff_factor, const FMOD_3D_ROLLOFF_SCALE* rolloff_scale) {
  (void)max_distance;
  (void)rolloff_factor;
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  (void)rolloff_scale;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetReverbProperties(void* sys, void* props) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  blob_get(props, s->reverb_props[0]);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetReverbProperties(void* sys, const void* props) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  blob_set(s->reverb_props[0], props);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetReverbAmbientProperties(void* sys, void* props) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  blob_get(props, s->reverb_props[1]);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetReverbAmbientProperties(void* sys, const void* props) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  blob_set(s->reverb_props[1], props);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetSpeakerMode(void* sys, FMOD_SPEAKERMODE* mode) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (mode) *mode = (FMOD_SPEAKERMODE)s->speaker_mode;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetSoftwareChannels(void* sys, int* numchannels) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (numchannels) *numchannels = (int)s->software_channels;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetSoftwareChannels(void* sys, int numchannels) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  s->software_channels = numchannels > 0 ? (u32)numchannels : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetSoftwareFormat(void* sys, float* frequency, FMOD_SOUND_FORMAT* format, int* channels, FMOD_DSP_RESAMPLER* resampler) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (frequency) *frequency = 0;
  if (format) *format = (FMOD_SOUND_FORMAT)s->software_format;
  if (channels) *channels = (int)s->software_channels;
  if (resampler) *resampler = (FMOD_DSP_RESAMPLER)s->resampler;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetSoftwareFormat(void* sys, int frequency, FMOD_SOUND_FORMAT format,
                                              int numchannels, FMOD_DSP_RESAMPLER resampler) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  s->software_format = (u32)format;
  s->software_channels = (u32)numchannels;
  s->resampler = (u32)resampler;
  (void)frequency;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetDSPBufferSize(void* sys, u32* len, u32* num) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (len) *len = (int)s->dsp_len;
  if (num) *num = (int)s->dsp_num;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetStreamBufferSize(void* sys, int len, int num) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  s->stream_buffer_size = len;
  (void)num;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetDSPClock(void* sys, u64* current, u64* ambient) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (current) *current = 0;
  if (ambient) *ambient = 0.0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetGeometryOcclusion(void* sys, float* occ, void* obj, void* listener) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (occ) *occ = 0.0f;
  (void)obj;
  (void)listener;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetHardwareChannels(void* sys, int* numchannels) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (numchannels) *numchannels = (int)sys_of(sys)->max_channels;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetNumPlugins(void* sys, FMOD_PLUGINTYPE type, int* numplugins) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (numplugins) *numplugins = 0;
  (void)type;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetPluginHandle(void* sys, FMOD_PLUGINTYPE type, int index, int* handle) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (handle) *handle = 0;
  (void)type;
  (void)index;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetPluginInfo(void* sys, FMOD_PLUGINTYPE* type, int index, char* name, int namelen, int* handle) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (name && namelen > 0) name[0] = '\0';
  if (handle) *handle = 0;
  (void)type;
  (void)index;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_GetAdvancedSettings(void* sys, FMOD_ADVANCED_SETTINGS* advanced) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  log_line("fmod: GetAdvancedSettings -> zeroed (advanced settings are not "
           "modelled in the bridge; named)");
  if (advanced) memset(advanced, 0, 512);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetAdvancedSettings(void* sys, const FMOD_ADVANCED_SETTINGS* advanced) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  (void)advanced;
  log_line("fmod: SetAdvancedSettings accepted (not modelled; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_CreateDSPByType(void* sys, FMOD_DSP_TYPE type, void* dsp) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (!dsp) return FMOD_ERR_INVALID_PARAM_;
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_DSP);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  fmod_dsp* d = &o->dsp;
  d->type = (u32)type;
  d->plugin = 0;
  d->active = 1;
  d->bypassed = 0;
  d->num_inputs = 2;
  d->num_outputs = 2;
  d->user = nullptr;
  snprintf(d->name, sizeof(d->name), "dsp:%u", (unsigned)type);
  *(void**)dsp = o;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_CreateDSPByPlugin(void* sys, void* plugin, void* dsp) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (!dsp) return FMOD_ERR_INVALID_PARAM_;
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_DSP);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  fmod_dsp* d = &o->dsp;
  d->type = 0;
  d->plugin = (u32)(unsigned long long)plugin;
  d->active = 1;
  d->bypassed = 0;
  d->num_inputs = 2;
  d->num_outputs = 2;
  snprintf(d->name, sizeof(d->name), "dsp:plugin");
  *(void**)dsp = o;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_CreateDSP(void* sys, const void* desc, void* dsp) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (!dsp) return FMOD_ERR_INVALID_PARAM_;
  if (!desc) return FMOD_ERR_INVALID_PARAM_;
  log_line("fmod: System_CreateDSP accepted (DSP description not decoded; the "
           "DSP handle is real, processing is not wired; named)");
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_DSP);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  fmod_dsp* d = &o->dsp;
  d->type = 0;              // FMOD_DSP_TYPE_UNKNOWN
  d->plugin = 0;
  d->active = 1;
  d->bypassed = 0;
  d->num_inputs = 2;
  d->num_outputs = 2;
  snprintf(d->name, sizeof(d->name), "dsp:%u", (unsigned)d->type);
  *(void**)dsp = o;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_CreateReverb(void* sys, void* reverb) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (!reverb) return FMOD_ERR_INVALID_PARAM_;
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_REVERB);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  fmod_reverb* r = &o->rev;
  r->active = 0;
  memset(r->props, 0, sizeof(r->props));
  memset(r->ambient, 0, sizeof(r->ambient));
  memset(r->pos, 0, sizeof(r->pos));
  memset(r->vel, 0, sizeof(r->vel));
  memset(r->orient, 0, sizeof(r->orient));
  r->user = nullptr;
  *(void**)reverb = o;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_LoadPlugin(void* sys, const char* filename, void* userdata, int* pluginhandle) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  log_line("fmod: System_LoadPlugin accepted (no plugin loading in the bridge; "
           "named)");
  if (pluginhandle) *pluginhandle = 0;
  (void)filename;
  (void)userdata;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_RegisterDSP(void* sys, const FMOD_DSP_DESCRIPTION* description, int* pluginhandle) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  if (pluginhandle) *pluginhandle = 0;
  (void)description;
  log_line("fmod: System_RegisterDSP accepted (plugin registration is a "
           "named no-op in the bridge)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_PlayDSP(void* sys, FMOD_CHANNELINDEX channel, void* dsp,
                                     void* associated) {
  if (!sys_of(sys)) return FMOD_ERR_INVALID_HANDLE_;
  // `channel` is an index, not a handle; the bridge does not keep a per-index
  // channel map, so the DSP attach is accepted but not wired (named).
  (void)channel;
  (void)dsp;
  (void)associated;
  log_line("fmod: System_PlayDSP accepted (DSP attach per channel index not "
           "wired; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_PlayDSPCore(void* sys, void* dsp,
                                          void* channelgroup, int paused,
                                          void** out) {
  if (!obj_check(sys, FM_T_SYSTEM)) return FMOD_ERR_INVALID_HANDLE_;
  fmod_obj* d = dsp ? obj_check(dsp, FM_T_DSP) : nullptr;
  if (dsp && !d) return FMOD_ERR_INVALID_HANDLE_;
  if (!out) return FMOD_ERR_INVALID_PARAM_;
  fmod_obj* o = (fmod_obj*)obj_make(FM_T_CHANNEL);
  if (!o) return FMOD_ERR_INVALID_PARAM_;
  fmod_channel* c = &o->ch;
  c->volume = 1.0f;
  c->pitch = 1.0f;
  c->frequency = 44100.0f;
  c->paused = paused ? 1 : 0;
  c->playing = 1;
  c->group = channelgroup;
  c->dsp_head = d;
  c->voice_id = (u64)(uintptr_t)o * 2654435761ull + 1ull;
  c->pos_base_ns = 0;
  c->active_start_ns = c->paused ? 0 : fmod_now_ns();
  *out = o;
  log_line("fmod: System::playDSP -> channel (DSP graph not wired; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetCallback(void* sys, FMOD_SYSTEM_CALLBACK callback,
                                         FMOD_SYSTEM_CALLBACK_TYPE callback_mask,
                                         void* userdata) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  s->callback = (void*)callback;
  s->callback_user = userdata;
  (void)callback_mask;
  log_line("fmod: System_SetCallback accepted; bridge callbacks are not invoked "
           "(named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_System_SetFileSystem(void* sys, FMOD_FILE_SYSTEM_CALLBACK callbacks,
                                           void* userdata, void* userdata2,
                                           void* userdata3, int numstreams) {
  fmod_system* s = sys_of(sys);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  (void)callbacks;
  (void)userdata2;
  (void)userdata3;
  (void)numstreams;
  s->callback_user = userdata;
  log_line("fmod: System_SetFileSystem accepted; the bridge serves files through "
           "the VFS (named)");
  return FMOD_OK_;
}

// ---- Channel ---------------------------------------------------------------
int TRT_GUEST_ABI fmod_Channel_SetAudibility(void* channel, float audibility) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->audibility = audibility;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetAudibility(void* channel, float* audibility) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (audibility) *audibility = c->audibility;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetCurrentSound(void* channel, FMOD_SOUND** sound) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (sound) *sound = (FMOD_SOUND*)c->current;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetDelay(void* channel, FMOD_DELAYTYPE* type, int* delay) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (type) *type = (FMOD_DELAYTYPE)c->delay_type;
  if (delay) *delay = (int)c->delay;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetDelay(void* channel, FMOD_DELAYTYPE type, int delay) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->delay_type = (u32)type;
  c->delay = (float)delay;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetFinalFrequency(void* channel, float* frequency) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (frequency) *frequency = c->frequency > 0 ? c->frequency : 44100.0f;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetMode(void* channel, FMOD_MODE mode) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->mode = (u32)mode;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetMode(void* channel, FMOD_MODE* mode) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (mode) *mode = (FMOD_MODE)c->mode;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetPan(void* channel, float pan) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->pan = pan;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetInputChannelMix(void* channel, float left, float right) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->input_mix_left = left;
  c->input_mix_right = right;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetSpeakerMix(void* channel, FMOD_SPEAKER speaker,
                                            int numchannels, const void* gain) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (numchannels < 0 || numchannels > 8) return FMOD_ERR_INVALID_PARAM_;
  if (gain) memcpy(c->speaker_mix + speaker, gain, sizeof(float) * (size_t)numchannels);
  (void)numchannels;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetSpeakerLevels(void* channel, FMOD_SPEAKER speaker,
                                               int numchannels, const void* level) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (numchannels < 0 || numchannels > 8) return FMOD_ERR_INVALID_PARAM_;
  if (level) memcpy(c->speaker_levels + speaker, level, sizeof(float) * (size_t)numchannels);
  (void)numchannels;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DAttributes(void* channel, const void* pos,
                                              const void* vel,
                                              const void* orient) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (pos) memcpy(c->d3d.pos, pos, sizeof(c->d3d.pos));
  if (vel) memcpy(c->d3d.vel, vel, sizeof(c->d3d.vel));
  if (orient) memcpy(c->d3d.orient, orient, sizeof(c->d3d.orient));
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DConeOrientation(void* channel, const void* orient) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (orient) memcpy(c->d3d.cone_orient, orient, sizeof(c->d3d.cone_orient));
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DConeSettings(void* channel, float outer_gain,
                                                float inner_gain, float time) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->d3d.cone_outer_gain = outer_gain;
  c->d3d.cone_inner_gain = inner_gain;
  c->d3d.cone_time = time;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DDistanceFilter(void* channel, float distance_factor,
                                                  float min_distance, float max_distance) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->d3d.distance_factor = distance_factor;
  c->d3d.min_distance = min_distance;
  c->d3d.max_distance = max_distance;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DDopplerLevel(void* channel, float doppler) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->d3d.doppler = doppler;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DMinMaxDistance(void* channel, float min_distance,
                                                  float max_distance) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->d3d.min_distance = min_distance;
  c->d3d.max_distance = max_distance;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DOcclusion(void* channel, float occ) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->d3d.occlusion = occ;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DPanLevel(void* channel, float pan) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->d3d.pan_level = pan;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_Set3DSpread(void* channel, float spread) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->d3d.spread = spread;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetReverbProperties(void* channel, const void* props) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  blob_set(c->reverb, props);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetReverbProperties(void* channel, void* props) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  blob_get(props, c->reverb);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetUserData(void* channel, void* userdata) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->user = userdata;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetCallback(void* channel, FMOD_CHANNEL_CALLBACK callback,
                                          void* userdata) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->callback = (void*)callback;
  c->callback_user = userdata;
  log_line("fmod: Channel_SetCallback accepted; bridge callbacks are not invoked "
           "(named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_SetChannelGroup(void* channel, void* group) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (group && !grp_of(group)) return FMOD_ERR_INVALID_HANDLE_;
  c->group = group;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Channel_GetChannelGroup(void* channel, FMOD_CHANNELGROUP** group) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (group) *(void**)group = c->group;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_AddChannel(void* group, void* channel) {
  fmod_channelgroup* g = grp_of(group);
  fmod_channel* c = ch_of(channel);
  if (!g || !c) return FMOD_ERR_INVALID_HANDLE_;
  if (g->n_kids < 32) g->kids[g->n_kids++] = channel;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_AddGroup(void* group, void* subgroup) {
  fmod_channelgroup* g = grp_of(group);
  fmod_channelgroup* s = grp_of(subgroup);
  if (!g || !s) return FMOD_ERR_INVALID_HANDLE_;
  if (g->n_kids < 32) g->kids[g->n_kids++] = subgroup;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_AddDSP(void* group, void* dsp) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  (void)dsp;
  log_line("fmod: ChannelGroup_AddDSP accepted; DSP graph is not wired in the "
           "bridge (named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetChannel(void* group, int index, FMOD_CHANNEL** channel) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (!channel) return FMOD_ERR_INVALID_PARAM_;
  *(void**)channel = (void*)(index >= 0 && index < g->n_kids ? g->kids[index] : nullptr);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetNumChannels(void* group, int* numchannels) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (numchannels) *numchannels = g->n_kids;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetNumGroups(void* group, int* numgroups) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (numgroups) {
    int n = 0;
    for (int i = 0; i < g->n_kids; ++i)
      if (grp_of(g->kids[i])) ++n;
    *numgroups = n;
  }
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetDSPHead(void* group, FMOD_DSP** dsp) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (dsp) *(void**)dsp = (void*)g->dsp_head;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_SetMute(void* group, int mute) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  g->mute = mute ? 1 : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetMute(void* group, int* mute) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (mute) *mute = g->mute;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_SetPaused(void* group, int paused) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  g->paused = paused ? 1 : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetPaused(void* group, int* paused) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (paused) *paused = g->paused;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_SetPitch(void* group, float pitch) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  g->pitch = pitch;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetPitch(void* group, float* pitch) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (pitch) *pitch = g->pitch > 0.0f ? g->pitch : 1.0f;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_OverrideReverbProperties(void* group, int index,
                                                            const void* props) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  (void)index;
  (void)props;
  log_line("fmod: ChannelGroup_OverrideReverbProperties accepted (per-child "
           "overrides not modelled; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_OverrideSpeakerMix(void* group, int index,
                                                      int numspeakers, const void* gain) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  (void)index;
  (void)numspeakers;
  (void)gain;
  log_line("fmod: ChannelGroup_OverrideSpeakerMix accepted (per-child overrides "
           "not modelled; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_Set3DOcclusion(void* group, int index, float occ) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  (void)index;
  g->occlusion = (int)(occ * 1000.0f);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_GetVolume(void* group, float* volume) {
  fmod_channelgroup* g = grp_of(group);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  if (volume) *volume = g->volume;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_ChannelGroup_Release(void* group) {
  if (!grp_of(group)) return FMOD_ERR_INVALID_HANDLE_;
  obj_take(group);
  return FMOD_OK_;
}

// ---- Sound ------------------------------------------------------------------
int TRT_GUEST_ABI fmod_Sound_SetLoopCount(void* sound, int loopcount) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  s->loop_count = (u32)loopcount;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetLoopCount(void* sound, int* loopcount) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (!loopcount) return FMOD_ERR_INVALID_PARAM_;
  *loopcount = (int)s->loop_count;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetOpenState(void* sound, FMOD_OPENSTATE* state, int* numsubsounds, int* is_ready) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (state) *state = (FMOD_OPENSTATE)(s->pcm ? FMOD_READY : FMOD_LOADING);
  if (numsubsounds) *numsubsounds = (int)s->num_subsounds;
  if (is_ready) *is_ready = s->pcm ? 1 : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetNumSubSounds(void* sound, int* numsubsounds) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (numsubsounds) *numsubsounds = (int)s->num_subsounds;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetNumSyncPoints(void* sound, int* numsyncpoints) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (numsyncpoints) *numsyncpoints = 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetSubSound(void* sound, int index, FMOD_SOUND** subsound) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (subsound) *(void**)subsound = nullptr;
  (void)index;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_SetSubSound(void* sound, int index, void* subsound) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  (void)index;
  (void)subsound;
  log_line("fmod: Sound_SetSubSound accepted (sub-sounds not modelled; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetDefaults(void* sound, float* frequency, float* phase, int* numchannels) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (frequency) *frequency = (float)s->rate;
  if (phase) *phase = 0.0f;
  if (numchannels) *numchannels = (int)s->channels;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_SetDefaults(void* sound, float frequency, float phase, int numchannels) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  (void)frequency;
  (void)phase;
  s->channels = (u32)numchannels;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetMemoryInfo(void* sound, int start_type, FMOD_MEMORY_USAGE_DETAILS* info) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (info) {
    memset(info, 0, 512);  // opaque out-struct; the bridge does not charge one
  }
  (void)start_type;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Sound_GetFormat(void* sound, FMOD_SOUND_TYPE* type, FMOD_SOUND_FORMAT* format, int* channels, int* bits) {
  fmod_sound* s = snd_of(sound);
  if (!s) return FMOD_ERR_INVALID_HANDLE_;
  if (type) *type = FMOD_SOUND_TYPE_NORMAL;
  if (format) *format = (FMOD_SOUND_FORMAT)s->is_float ? FMOD_SOUND_FORMAT_32 : FMOD_SOUND_FORMAT_16;
  if (channels) *channels = (int)s->channels;
  if (bits) *bits = s->bps ? (int)(s->bps * 8u) : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetType(void* dsp, FMOD_DSP_TYPE* type) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (type) *type = (FMOD_DSP_TYPE)d->type;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetInfo(void* dsp, char* name, u32* version, FMOD_DSP_TYPE* type, int* num_supports, FMOD_DSP_PROCESSOR* processor) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (name) snprintf(name, 256, "%s", d->name);
  if (version) *version = 0;
  if (type) *type = (FMOD_DSP_TYPE)d->type;
  if (num_supports) *num_supports = 0;
  if (processor) *(void**)processor = nullptr;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetNumInputs(void* dsp, int* numinputs) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (numinputs) *numinputs = d->num_inputs;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetInput(void* dsp, int index, FMOD_DSP** input) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (input) *(void**)input = nullptr;
  (void)index;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetOutput(void* dsp, int index, FMOD_DSP** output) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (output) *(void**)output = nullptr;
  (void)index;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_SetActive(void* dsp, int active) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  d->active = active ? 1 : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_SetBypass(void* dsp, int bypass) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  d->bypassed = bypass ? 1 : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_SetParameter(void* dsp, int index, float value) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  (void)index;
  (void)value;
  log_line("fmod: DSP_SetParameter accepted (DSP parameters not modelled; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetParameterInfo(void* dsp, int index, char* name, int namelen, float* min, float* max, float* default_val, FMOD_DSP_PARAMETER_TYPE* type) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (name && namelen > 0) name[0] = '\0';
  if (min) *min = 0.0f;
  if (max) *max = 0.0f;
  if (default_val) *default_val = 0.0f;
  if (type) *type = FMOD_DSP_PARAMETER_TYPE_FLOAT;
  (void)index;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetDefaults(void* dsp, float* frequency, float* phase, int* numchannels) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (frequency) *frequency = 44100.0f;
  if (phase) *phase = 0.0f;
  if (numchannels) *numchannels = d->num_outputs;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_SetDefaults(void* dsp, float frequency, float phase, int numchannels) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  (void)frequency;
  (void)phase;
  d->num_outputs = numchannels > 0 ? numchannels : 2;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_AddInput(void* dsp, void* input) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  (void)input;
  log_line("fmod: DSP_AddInput accepted (DSP graph not wired; named)");
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_DisconnectFrom(void* dsp, void* target, void* connection) {
  (void)connection;
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  (void)target;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_DisconnectAll(void* dsp) {
  if (!dsp_of(dsp)) return FMOD_ERR_INVALID_HANDLE_;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_Release(void* dsp) {
  if (!dsp_of(dsp)) return FMOD_ERR_INVALID_HANDLE_;
  obj_take(dsp);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSP_GetUserData(void* dsp, void** userdata) {
  fmod_dsp* d = dsp_of(dsp);
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (userdata) *userdata = d->user;
  return FMOD_OK_;
}

// ---- DSPConnection -----------------------------------------------------------
int TRT_GUEST_ABI fmod_DSPConnection_SetMix(void* connection, float mix) {
  fmod_dsp_connection* c = (fmod_dsp_connection*)connection;
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  c->mix = mix;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_DSPConnection_SetLevels(void* connection, FMOD_SPEAKER speaker,
                                             int numchannels, const void* level) {
  fmod_dsp_connection* c = (fmod_dsp_connection*)connection;
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (numchannels < 0 || numchannels > 8) return FMOD_ERR_INVALID_PARAM_;
  if (level) memcpy(c->levels + speaker, level, sizeof(float) * (size_t)numchannels);
  (void)numchannels;
  return FMOD_OK_;
}

// ---- Reverb -------------------------------------------------------------------
int TRT_GUEST_ABI fmod_Reverb_SetProperties(void* reverb, const void* props) {
  fmod_reverb* r = rev_of(reverb);
  if (!r) return FMOD_ERR_INVALID_HANDLE_;
  blob_set(r->props, props);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Reverb_GetProperties(void* reverb, void* props) {
  fmod_reverb* r = rev_of(reverb);
  if (!r) return FMOD_ERR_INVALID_HANDLE_;
  blob_get(props, r->props);
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Reverb_SetActive(void* reverb, int active) {
  fmod_reverb* r = rev_of(reverb);
  if (!r) return FMOD_ERR_INVALID_HANDLE_;
  r->active = active ? 1 : 0;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Reverb_GetActive(void* reverb, int* active) {
  fmod_reverb* r = rev_of(reverb);
  if (!r) return FMOD_ERR_INVALID_HANDLE_;
  if (active) *active = r->active;
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Reverb_Set3DAttributes(void* reverb, const void* pos,
                                             const void* vel,
                                             const void* orient) {
  fmod_reverb* r = rev_of(reverb);
  if (!r) return FMOD_ERR_INVALID_HANDLE_;
  if (pos) memcpy(r->pos, pos, 3 * sizeof(float));
  if (vel) memcpy(r->vel, vel, 3 * sizeof(float));
  if (orient) memcpy(r->orient, orient, 3 * sizeof(float));
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Reverb_Get3DAttributes(void* reverb, void* pos,
                                             void* vel, void* orient) {
  fmod_reverb* r = rev_of(reverb);
  if (!r) return FMOD_ERR_INVALID_HANDLE_;
  if (pos) memcpy(pos, r->pos, 3 * sizeof(float));
  if (vel) memcpy(vel, r->vel, 3 * sizeof(float));
  if (orient) memcpy(orient, r->orient, 3 * sizeof(float));
  return FMOD_OK_;
}

int TRT_GUEST_ABI fmod_Reverb_Release(void* reverb) {
  if (!rev_of(reverb)) return FMOD_ERR_INVALID_HANDLE_;
  obj_take(reverb);
  return FMOD_OK_;
}

// ---- System lifecycle remainders --------------------------------------------






 // ===========================================================================
// C++ API surface (fmodex64.dll)
// ---------------------------------------------------------------------------
// The C++ API is inline wrappers over the C exports, but the DLL also exports
// the non-inline member functions themselves (MSVC-mangled).  Games such as
// Sekiro import those mangled symbols directly.  This section implements:
//   1. the FMOD Ex C API functions the C++ wrappers forward to (many of which
//      the bridge did not export before),
//   2. the mangled C++ member functions (generated, see the block at the end),
//   3. registration of both tables under the five FMOD module names.
//
// Object model: the bridge keeps one opaque handle per object (a pointer into
// g_objs).  The C++ member functions receive that same handle as `this`
// (FMOD's C++ classes are the C handles), so the generated wrappers and the
// C functions share one state store.
// ===========================================================================



// ---- typed accessors -------------------------------------------------------
// ---------------------------------------------------------------------------
// Minimal FMOD type surface for the C++ API block.  The bridge does not ship
// fmod.h; these aliases give the generated member functions and C wrappers the
// same signatures the real DLL exports, using layouts the bridge stores
// (handles are opaque void*, scalars are the FMOD enum widths, reverb
// properties are the 26-float blob).
// ---------------------------------------------------------------------------

// ---- System -----------------------------------------------------------------

int TRT_GUEST_ABI fmod_Channel_GetPosition(void* channel, int* position, FMOD_TIMEUNIT unit) {
  fmod_channel* c = ch_of(channel);
  if (!c) return FMOD_ERR_INVALID_HANDLE_;
  if (!position) return FMOD_ERR_INVALID_PARAM_;
  u64 pos_ns = 0;
  u32 rate = 44100, channels = 2, bps = 2;
  int loop = 0;
  u32 length_ms = 0;
  {
    std::lock_guard<std::mutex> lk(g_ch_mu);
    pos_ns = c->pos_base_ns;
    if (c->playing && !c->paused && c->active_start_ns) {
      const u64 now = fmod_now_ns();
      if (now > c->active_start_ns) pos_ns += now - c->active_start_ns;
    }
    if (c->snd) {
      if (c->snd->rate) rate = c->snd->rate;
      if (c->snd->channels) channels = c->snd->channels;
      if (c->snd->bps) bps = c->snd->bps;
      loop = c->snd->loop;
      length_ms = c->snd->length_ms;
    }
  }
  u64 pos_ms = pos_ns / 1000000ull;
  if (length_ms > 0) {
    if (loop)
      pos_ms %= length_ms;
    else if (pos_ms > length_ms)
      pos_ms = length_ms;
  }
  u32 out = 0;
  switch (unit) {
    case 1:  // FMOD_TIMEUNIT_MS
      out = (u32)pos_ms;
      break;
    case 2:  // FMOD_TIMEUNIT_PCM
      out = (u32)((pos_ns * (u64)rate) / 1000000000ull);
      break;
    case 4:  // FMOD_TIMEUNIT_PCMBYTES
    case 8: {  // FMOD_TIMEUNIT_RAWBYTES
      const u64 frames = (pos_ns * (u64)rate) / 1000000000ull;
      out = (u32)(frames * (u64)channels * (u64)bps);
      break;
    }
    default:
      out = 0;
      break;
  }
  *position = (int)out;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_AsyncThread_addCallback(void* self, void* p0, void* p1, void* p2, void* p3) {
  (void)self;
log_line("fmod-cpp: AsyncThread::addCallback -> accepted; the bridge has no guest thread-callback dispatch (named)");
  (void)p0; (void)p1; (void)p2; (void)p3;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_addDSP(void* self, void* dsp) {{
  return fmod_ChannelGroup_AddDSP((void*)self, dsp);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_addGroup(void* self, void* subgroup) {{
  return fmod_ChannelGroup_AddGroup((void*)self, subgroup);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_addInput(void* self, void* input) {{
  return fmod_DSP_AddInput((void*)self, input);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_close(void* self) {{
  return fmod_System_Close((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SystemI_createChannelGroupInternal(void* self, void* p0, void* p1) {
  (void)self;
  (void)p0;
  fmod_obj* grp = (fmod_obj*)obj_make(FM_T_CHANNELGROUP);
  if (!grp) return FMOD_ERR_INVALID_PARAM_;
  grp->grp.volume = 1.0f;
  grp->grp.pitch = 1.0f;
  grp->grp.is_master = 0;
  *(void**)p1 = grp;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_createChannelGroup(void* self, void* p0, void* p1) {
  (void)self;
  fmod_obj* grp = (fmod_obj*)obj_make(FM_T_CHANNELGROUP);
  if (!grp) return FMOD_ERR_INVALID_PARAM_;
  grp->grp.volume = 1.0f;
  grp->grp.pitch = 1.0f;
  grp->grp.is_master = 0;
  snprintf(grp->grp.name, sizeof(grp->grp.name), "%s", (const char*)p0);
  *(void**)p1 = grp;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_createDSPByPlugin(void* self, void* plugin, void* dsp) {{
  return fmod_System_CreateDSPByPlugin((void*)self, plugin, dsp);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_createDSPByType(void* self, FMOD_DSP_TYPE type, void* dsp) {{
  return fmod_System_CreateDSPByType((void*)self, type, dsp);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_createDSP(void* self, const void* desc, void* dsp) {{
  return fmod_System_CreateDSP((void*)self, desc, dsp);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_createReverb(void* self, void* reverb) {{
  return fmod_System_CreateReverb((void*)self, reverb);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SystemI_createSoundInternal(void* self, const void* name_or_data, u32 mode, void* exinfo, void** out) {
  return fmod_System_CreateSound(self, name_or_data, mode, exinfo, out);
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_createSound(void* self, const void* name_or_data, u32 mode, void* exinfo, void** out) {{
  return fmod_System_CreateSound((void*)self, name_or_data, mode, exinfo, out);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_createStream(void* self, const void* name_or_data, u32 mode, void* exinfo, void** out) {{
  return fmod_System_CreateStream((void*)self, name_or_data, mode, exinfo, out);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_disconnectAll(void* self) {{
  return fmod_DSP_DisconnectAll((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_disconnectFrom(void* self, void* target, void* connection) {{
  return fmod_DSP_DisconnectFrom((void*)self, target, connection);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_FS_convertMultiChannelLevelToSpeakerLevel(void* self, void* p0, void* p1, void* p2) {
  (void)self;
log_line("fmod-cpp: FS_convertMultiChannelLevelToSpeakerLevel -> accepted; the bridge mixes through the host mixer and does not build FMOD speaker matrices (named)");
  (void)p0; (void)p1; (void)p2;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_FS_GetEmulatedChannelsUsed(void* self, void* p0) {
  (void)self;
if (p0) *(int*)p0 = 0;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_FS_GetHardwareChannelsUsed(void* self, void* p0) {
  (void)self;
if (p0) *(int*)p0 = 0;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_FS_GetSoftwareChannelsUsed(void* self, void* p0) {
  (void)self;
if (p0) *(int*)p0 = 0;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Reverb_get3DAttributes(void* self, void* pos, void* vel, void* orient) {{
  return fmod_Reverb_Get3DAttributes((void*)self, pos, vel, orient);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_get3DListenerAttributes(void* self, int* numlisteners, void* pos, void* vel, void* orient) {{
  return fmod_System_Get3DListenerAttributes((void*)self, numlisteners, pos, vel, orient);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_get3DNumListeners(void* self, int* numlisteners) {{
  return fmod_System_GetNum3DListeners((void*)self, numlisteners);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_get3DSettings(void* self, float* max_distance, float* rolloff_factor, FMOD_3D_ROLLOFF_SCALE* rolloff_scale) {{
  return fmod_System_Get3DSettings((void*)self, max_distance, rolloff_factor, rolloff_scale);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Reverb_getActive(void* self, bool* active) {{
  int a = 0;
  const int rc = fmod_Reverb_GetActive((void*)self, &a);
  if (rc == FMOD_OK_ && active) *active = a != 0;
  return rc;
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getAdvancedSettings(void* self, FMOD_ADVANCED_SETTINGS* advanced) {{
  return fmod_System_GetAdvancedSettings((void*)self, advanced);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_AsyncThread_getAsyncThread(void* self, void* p0) {
if (!p0) return FMOD_ERR_INVALID_PARAM_;
  *(void**)p0 = self;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getAudibility(void* self, float* audibility) {{
  return fmod_Channel_GetAudibility((void*)self, audibility);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_getChannel(void* self, int index, FMOD_CHANNEL** channel) {{
  return fmod_ChannelGroup_GetChannel((void*)self, index, channel);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getCurrentSound(void* self, FMOD_SOUND** sound) {{
  return fmod_Channel_GetCurrentSound((void*)self, sound);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getDefaults(void* self, float* frequency, float* phase, int* numchannels) {{
  return fmod_DSP_GetDefaults((void*)self, frequency, phase, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getDefaults(void* self, float* frequency, float* phase, int* numchannels) {{
  return fmod_Sound_GetDefaults((void*)self, frequency, phase, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getDelay(void* self, FMOD_DELAYTYPE* type, int* delay) {{
  return fmod_Channel_GetDelay((void*)self, type, delay);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getDriverCaps(void* self, int driver, int* bitdepth, int* channels, FMOD_SPEAKERMODE* speaker_mode) {{
  return fmod_System_GetDriverCaps((void*)self, driver, bitdepth, channels, speaker_mode);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getDSPBufferSize(void* self, u32* len, u32* num) {{
  return fmod_System_GetDSPBufferSize((void*)self, len, num);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getDSPClock(void* self, u32* current, u32* ambient) {{
  u64 c = 0, a = 0;
  const int rc = fmod_System_GetDSPClock((void*)self, &c, &a);
  if (current) *current = (u32)c;
  if (ambient) *ambient = (u32)a;
  return rc;
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_getDSPHead(void* self, FMOD_DSP** dsp) {{
  return fmod_ChannelGroup_GetDSPHead((void*)self, dsp);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelI_getFinalFrequency(void* self, float* frequency) {{
  return fmod_Channel_GetFinalFrequency((void*)self, frequency);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getFormat(void* self, FMOD_SOUND_TYPE* type, FMOD_SOUND_FORMAT* format, int* channels, int* bits) {{
  return fmod_Sound_GetFormat((void*)self, type, format, channels, bits);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getGeometryOcclusion(void* self, float* occ, void* obj, void* listener) {{
  return fmod_System_GetGeometryOcclusion((void*)self, occ, obj, listener);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SystemI_getGlobals(void* self, void* p0) {
  (void)self;
fmod_obj* g = (fmod_obj*)obj_make(FM_T_GLOBAL);
  if (!g) return FMOD_ERR_INVALID_PARAM_;
  if (!p0) return FMOD_ERR_INVALID_PARAM_;
  *(void**)p0 = g;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getHardwareChannels(void* self, int* numchannels) {{
  return fmod_System_GetHardwareChannels((void*)self, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getInfo(void* self, char* name, u32* version, FMOD_DSP_TYPE* type, int* num_supports, FMOD_DSP_PROCESSOR* processor) {{
  return fmod_DSP_GetInfo((void*)self, name, version, type, num_supports, processor);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getInput(void* self, int index, FMOD_DSP** input) {{
  return fmod_DSP_GetInput((void*)self, index, input);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getLength(void* self, u32* len, u32 unit) {{
  return fmod_Sound_GetLength((void*)self, len, unit);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getMasterChannelGroup(void* self, void** out) {{
  return fmod_System_GetMasterChannelGroup((void*)self, out);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getMemoryInfo(void* self, int start_type, FMOD_MEMORY_USAGE_DETAILS* info) {{
  return fmod_Sound_GetMemoryInfo((void*)self, start_type, info);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SystemI_getMemoryUsedImpl(void* self, void* p0) {
  (void)self;
log_line("fmod-cpp: System::getMemoryUsedImpl -> accepted (0 bytes tracked; the bridge does not charge a memory tracker)");
  (void)p0;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getMode(void* self, FMOD_MODE* mode) {{
  return fmod_Channel_GetMode((void*)self, mode);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getMode(void* self, u32* mode) {{
  return fmod_Sound_GetMode((void*)self, mode);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_getMute(void* self, bool* mute) {{
  int m = 0;
  const int rc = fmod_ChannelGroup_GetMute((void*)self, &m);
  if (rc == FMOD_OK_ && mute) *mute = m != 0;
  return rc;
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_getNumChannels(void* self, int* numchannels) {{
  return fmod_ChannelGroup_GetNumChannels((void*)self, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getNumDrivers(void* self, int* numdrivers) {{
  return fmod_System_GetNumDrivers((void*)self, numdrivers);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_getNumGroups(void* self, int* numgroups) {{
  return fmod_ChannelGroup_GetNumGroups((void*)self, numgroups);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getNumInputs(void* self, int* numinputs) {{
  return fmod_DSP_GetNumInputs((void*)self, numinputs);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getNumPlugins(void* self, FMOD_PLUGINTYPE type, int* numplugins) {{
  return fmod_System_GetNumPlugins((void*)self, type, numplugins);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getNumSubSounds(void* self, int* numsubsounds) {{
  return fmod_Sound_GetNumSubSounds((void*)self, numsubsounds);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getNumSyncPoints(void* self, int* numsyncpoints) {{
  return fmod_Sound_GetNumSyncPoints((void*)self, numsyncpoints);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getOpenState(void* self, FMOD_OPENSTATE* state, int* numsubsounds, int* is_ready) {{
  return fmod_Sound_GetOpenState((void*)self, state, numsubsounds, is_ready);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getOutput(void* self, int index, FMOD_DSP** output) {{
  return fmod_DSP_GetOutput((void*)self, index, output);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getOutputHandle(void* self, void* p0) {
if (!p0) return FMOD_ERR_INVALID_PARAM_;
  *(void**)p0 = (void*)self;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getParameterInfo(void* self, int index, char* name, int namelen, float* min, float* max, float* default_val, FMOD_DSP_PARAMETER_TYPE* type) {{
  return fmod_DSP_GetParameterInfo((void*)self, index, name, namelen, min, max, default_val, type);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getPaused(void* self, bool* paused) {{
  int p = 0;
  const int rc = fmod_Channel_GetPaused((void*)self, &p);
  if (rc == FMOD_OK_ && paused) *paused = p != 0;
  return rc;
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getPluginHandle(void* self, FMOD_PLUGINTYPE type, int index, int* handle) {{
  return fmod_System_GetPluginHandle((void*)self, type, index, handle);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getPluginInfo(void* self, FMOD_PLUGINTYPE* type, int index, char* name, int namelen, int* handle) {{
  return fmod_System_GetPluginInfo((void*)self, type, index, name, namelen, handle);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getPosition(void* self, int* position, FMOD_TIMEUNIT unit) {{
  return fmod_Channel_GetPosition((void*)self, position, unit);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Reverb_getProperties(void* self, void* props) {{
  return fmod_Reverb_GetProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getReverbAmbientProperties(void* self, void* props) {{
  return fmod_System_GetReverbAmbientProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getReverbProperties(void* self, void* props) {{
  return fmod_Channel_GetReverbProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getReverbProperties(void* self, void* props) {{
  return fmod_System_GetReverbProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getSoftwareChannels(void* self, int* numchannels) {{
  return fmod_System_GetSoftwareChannels((void*)self, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getSoftwareFormat(void* self, float* frequency, FMOD_SOUND_FORMAT* format, int* channels, FMOD_DSP_RESAMPLER* resampler) {{
  return fmod_System_GetSoftwareFormat((void*)self, frequency, format, channels, resampler);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_getSpeakerMode(void* self, FMOD_SPEAKERMODE* mode) {{
  return fmod_System_GetSpeakerMode((void*)self, mode);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getSubSound(void* self, int index, FMOD_SOUND** subsound) {{
  return fmod_Sound_GetSubSound((void*)self, index, subsound);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getType(void* self, FMOD_DSP_TYPE* type) {{
  return fmod_DSP_GetType((void*)self, type);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_getUserData(void* self, void** userdata) {{
  return fmod_DSP_GetUserData((void*)self, userdata);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SoundI_getUserDataInternal(void* self, void** p0) {
  (void)p0;
fmod_obj* o = obj_check(self, FM_T_SOUND);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  *p0 = o->snd.user;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_getVolume(void* self, float* volume) {{
  return fmod_ChannelGroup_GetVolume((void*)self, volume);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_init(void* self, u32 maxchannels, u32 flags, void* extra) {{
  return fmod_System_Init((void*)self, maxchannels, flags, extra);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_isPlaying(void* self, bool* playing) {{
  int p = 0;
  const int rc = fmod_Channel_IsPlaying((void*)self, &p);
  if (rc == FMOD_OK_ && playing) *playing = p != 0;
  return rc;
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_loadPlugin(void* self, const char* filename, void* userdata, int* pluginhandle) {{
  return fmod_System_LoadPlugin((void*)self, filename, userdata, pluginhandle);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_overrideReverbProperties(void* self, int index, const void* props) {{
  return fmod_ChannelGroup_OverrideReverbProperties((void*)self, index, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_overrideSpeakerMix(void* self, int index, int numspeakers, const void* gain) {{
  return fmod_ChannelGroup_OverrideSpeakerMix((void*)self, index, numspeakers, gain);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_playDSP(void* self, void* dsp, void* channelgroup, bool paused, void** out) {{
  return fmod_System_PlayDSPCore((void*)self, dsp, channelgroup, paused ? 1 : 0, out);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SystemEx_playDSP(void* self, FMOD_CHANNELINDEX channelid, void* dsp, bool paused, void** out) {{
  (void)channelid;
  return fmod_System_PlayDSPCore((void*)self, dsp, nullptr, paused ? 1 : 0, out);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_playSound(void* self, void* sound, void* channelgroup, bool paused, void** out) {{
  return fmod_System_PlaySound((void*)self, sound, channelgroup, paused ? 1 : 0, out);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SystemEx_playSound(void* self, FMOD_CHANNELINDEX channelid, void* sound, bool paused, void** out) {{
  (void)channelid;
  return fmod_System_PlaySound((void*)self, sound, nullptr, paused ? 1 : 0, out);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_registerDSP(void* self, const FMOD_DSP_DESCRIPTION* description, int* pluginhandle) {{
  return fmod_System_RegisterDSP((void*)self, description, pluginhandle);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_release(void* self) {{
  return fmod_ChannelGroup_Release((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_release(void* self) {{
  return fmod_DSP_Release((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Reverb_release(void* self) {{
  return fmod_Reverb_Release((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_release(void* self) {{
  return fmod_Sound_Release((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_release(void* self) {{
  return fmod_System_Release((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_AsyncThread_removeCallback(void* self, void* p0, void* p1, void* p2, void* p3) {
  (void)self;
log_line("fmod-cpp: AsyncThread::removeCallback -> accepted (none wired)");
  (void)p0; (void)p1; (void)p2; (void)p3;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DAttributes(void* self, const void* pos, const void* vel) {{
  return fmod_Channel_Set3DAttributes((void*)self, pos, vel, nullptr);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Reverb_set3DAttributes(void* self, const void* pos, const void* vel, const void* orient) {{
  return fmod_Reverb_Set3DAttributes((void*)self, pos, vel, orient);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DConeOrientation(void* self, const void* orient) {{
  return fmod_Channel_Set3DConeOrientation((void*)self, orient);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DConeSettings(void* self, float outer_gain, float inner_gain, float time) {{
  return fmod_Channel_Set3DConeSettings((void*)self, outer_gain, inner_gain, time);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DDistanceFilter(void* self, float distance_factor, float min_distance, float max_distance) {{
  return fmod_Channel_Set3DDistanceFilter((void*)self, distance_factor, min_distance, max_distance);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DDopplerLevel(void* self, float doppler) {{
  return fmod_Channel_Set3DDopplerLevel((void*)self, doppler);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_set3DListenerAttributes(void* self, int numlisteners, const void* pos, const void* vel, const void* orient) {{
  return fmod_System_Set3DListenerAttributes((void*)self, numlisteners, pos, vel, orient);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DMinMaxDistance(void* self, float min_distance, float max_distance) {{
  return fmod_Channel_Set3DMinMaxDistance((void*)self, min_distance, max_distance);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_set3DNumListeners(void* self, int numlisteners) {{
  return fmod_System_Set3DNumListeners((void*)self, numlisteners);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DOcclusion(void* self, float occ) {{
  return fmod_Channel_Set3DOcclusion((void*)self, occ);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_set3DOcclusion(void* self, int index, float occ) {{
  return fmod_ChannelGroup_Set3DOcclusion((void*)self, index, occ);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DPanLevel(void* self, float pan) {{
  return fmod_Channel_Set3DPanLevel((void*)self, pan);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_set3DSpread(void* self, float spread) {{
  return fmod_Channel_Set3DSpread((void*)self, spread);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_setActive(void* self, bool active) {{
  return fmod_DSP_SetActive((void*)self, active ? 1 : 0);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Reverb_setActive(void* self, bool active) {{
  return fmod_Reverb_SetActive((void*)self, active ? 1 : 0);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setAdvancedSettings(void* self, const FMOD_ADVANCED_SETTINGS* advanced) {{
  return fmod_System_SetAdvancedSettings((void*)self, advanced);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_setBypass(void* self, bool bypass) {{
  return fmod_DSP_SetBypass((void*)self, bypass ? 1 : 0);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setCallback(void* self, FMOD_CHANNEL_CALLBACK callback, void* userdata) {{
  return fmod_Channel_SetCallback((void*)self, callback, userdata);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setCallback(void* self, FMOD_SYSTEM_CALLBACK callback, FMOD_SYSTEM_CALLBACK_TYPE callback_mask, void* userdata) {{
  return fmod_System_SetCallback((void*)self, callback, callback_mask, userdata);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setChannelGroup(void* self, void* group) {{
  return fmod_Channel_SetChannelGroup((void*)self, group);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_setDefaults(void* self, float frequency, float phase, int numchannels) {{
  return fmod_DSP_SetDefaults((void*)self, frequency, phase, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_setDefaults(void* self, float frequency, float phase, int numchannels) {{
  return fmod_Sound_SetDefaults((void*)self, frequency, phase, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setDelay(void* self, FMOD_DELAYTYPE type, int delay) {{
  return fmod_Channel_SetDelay((void*)self, type, delay);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setDriver(void* self, int driver) {{
  return fmod_System_SetDriver((void*)self, driver);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setDSPBufferSize(void* self, u32 len, u32 num) {{
  return fmod_System_SetDSPBufferSize((void*)self, len, num);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setFileSystem(void* self, void* p0, int p1, void* p2) {
  (void)self;
log_line("fmod-cpp: System::setFileSystem -> accepted; the bridge uses the VFS for guest file paths (named)");
  (void)p0; (void)p1; (void)p2;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setFrequency(void* self, float freq) {{
  return fmod_Channel_SetFrequency((void*)self, freq);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setInputChannelMix(void* self, float left, float right) {{
  return fmod_Channel_SetInputChannelMix((void*)self, left, right);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSPConnection_setLevels(void* self, FMOD_SPEAKER speaker, int numchannels, const void* level) {{
  return fmod_DSPConnection_SetLevels((void*)self, speaker, numchannels, level);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_setLoopCount(void* self, int loopcount) {{
  return fmod_Sound_SetLoopCount((void*)self, loopcount);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSPConnection_setMix(void* self, float mix) {{
  return fmod_DSPConnection_SetMix((void*)self, mix);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setMode(void* self, FMOD_MODE mode) {{
  return fmod_Channel_SetMode((void*)self, mode);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_setMode(void* self, u32 mode) {{
  return fmod_Sound_SetMode((void*)self, mode);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_setMute(void* self, bool mute) {{
  return fmod_ChannelGroup_SetMute((void*)self, mute ? 1 : 0);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setOutput(void* self, u32 output) {{
  return fmod_System_SetOutput((void*)self, output);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setPan(void* self, float pan) {{
  return fmod_Channel_SetPan((void*)self, pan);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_DSP_setParameter(void* self, int index, float value) {{
  return fmod_DSP_SetParameter((void*)self, index, value);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setPaused(void* self, bool paused) {{
  return fmod_Channel_SetPaused((void*)self, paused ? 1 : 0);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_setPaused(void* self, bool paused) {{
  return fmod_ChannelGroup_SetPaused((void*)self, paused ? 1 : 0);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_setPitch(void* self, float pitch) {{
  return fmod_ChannelGroup_SetPitch((void*)self, pitch);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setPosition(void* self, u32 pos, u32 unit) {{
  return fmod_Channel_SetPosition((void*)self, pos, unit);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Reverb_setProperties(void* self, const void* props) {{
  return fmod_Reverb_SetProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setReverbAmbientProperties(void* self, const void* props) {{
  return fmod_System_SetReverbAmbientProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setReverbProperties(void* self, const void* props) {{
  return fmod_Channel_SetReverbProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setReverbProperties(void* self, const void* props) {{
  return fmod_System_SetReverbProperties((void*)self, props);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setSoftwareChannels(void* self, int numchannels) {{
  return fmod_System_SetSoftwareChannels((void*)self, numchannels);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setSoftwareFormat(void* self, int frequency, FMOD_SOUND_FORMAT format, int numchannels, FMOD_DSP_RESAMPLER resampler) {{
  return fmod_System_SetSoftwareFormat((void*)self, frequency, format, numchannels, resampler);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setSpeakerLevels(void* self, FMOD_SPEAKER speaker, int numchannels, const void* level) {{
  return fmod_Channel_SetSpeakerLevels((void*)self, speaker, numchannels, level);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setSpeakerMix(void* self, FMOD_SPEAKER speaker, int numchannels, const void* gain) {{
  return fmod_Channel_SetSpeakerMix((void*)self, speaker, numchannels, gain);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setSpeakerMode(void* self, u32 mode) {{
  return fmod_System_SetSpeakerMode((void*)self, mode);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_setStreamBufferSize(void* self, int len, int num) {{
  return fmod_System_SetStreamBufferSize((void*)self, len, num);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_setSubSound(void* self, int index, void* subsound) {{
  return fmod_Sound_SetSubSound((void*)self, index, subsound);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setUserData(void* self, void* userdata) {{
  return fmod_Channel_SetUserData((void*)self, userdata);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_SoundI_setUserDataInternal(void* self, void* p0) {
fmod_obj* o = obj_check(self, FM_T_SOUND);
  if (!o) return FMOD_ERR_INVALID_HANDLE_;
  o->snd.user = p0;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setVolume(void* self, float vol) {{
  return fmod_Channel_SetVolume((void*)self, vol);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelGroup_setVolume(void* self, float vol) {{
  return fmod_ChannelGroup_SetVolume((void*)self, vol);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_stop(void* self) {{
  return fmod_Channel_Stop((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_update(void* self) {{
  return fmod_System_Update((void*)self);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelI_validate(void* self, void* p0) {
  (void)p0;
if (obj_check(self, FM_T_CHANNEL) || obj_check(self, FM_T_CHANNELGROUP))
    return FMOD_OK_;
  log_line("fmod-cpp: Channel::validate -> FMOD_ERR_INVALID_HANDLE_");
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_AsyncThread_wakeupThread(void* self) {
  (void)self;
log_line("fmod-cpp: AsyncThread::wakeupThread -> accepted (no guest thread parked)");
  return FMOD_OK_;
}

// ---- FMOD Core 2.x member functions ----------------------------------------
extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_Create(void** out, u32 headerversion) {
  (void)headerversion;
  return fmod_System_Create(nullptr, out);
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_System_Create1(void** out) {
  return fmod_System_Create(nullptr, out);
}

static int cc_group_is_playing(fmod_channelgroup* g, int depth) {
  if (!g || depth > 8) return 0;
  for (int i = 0; i < g->n_kids; ++i) {
    if (fmod_channel* c = ch_of(g->kids[i])) {
      std::lock_guard<std::mutex> lk(g_ch_mu);
      if (c->playing) return 1;
    } else if (fmod_channelgroup* sg = grp_of(g->kids[i])) {
      if (cc_group_is_playing(sg, depth + 1)) return 1;
    }
  }
  return 0;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_stop(void* self) {
  if (obj_check(self, FM_T_CHANNEL)) return fmod_Channel_Stop(self);
  fmod_channelgroup* g = grp_of(self);
  if (!g) return FMOD_ERR_INVALID_HANDLE_;
  for (int i = 0; i < g->n_kids; ++i)
    if (obj_check(g->kids[i], FM_T_CHANNEL)) fmod_Channel_Stop(g->kids[i]);
  g->playing = 0;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_setPaused(void* self, bool paused) {
  if (obj_check(self, FM_T_CHANNEL)) return fmod_Channel_SetPaused(self, paused ? 1 : 0);
  if (grp_of(self)) return fmod_ChannelGroup_SetPaused(self, paused ? 1 : 0);
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_getPaused(void* self, bool* paused) {
  if (!paused) return FMOD_ERR_INVALID_PARAM_;
  int p = 0;
  if (obj_check(self, FM_T_CHANNEL)) {
    const int rc = fmod_Channel_GetPaused(self, &p);
    if (rc == FMOD_OK_) *paused = p != 0;
    return rc;
  }
  if (fmod_channelgroup* g = grp_of(self)) {
    *paused = g->paused != 0;
    return FMOD_OK_;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_setVolume(void* self, float volume) {
  if (obj_check(self, FM_T_CHANNEL)) return fmod_Channel_SetVolume(self, volume);
  if (grp_of(self)) return fmod_ChannelGroup_SetVolume(self, volume);
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_getVolume(void* self, float* volume) {
  if (obj_check(self, FM_T_CHANNEL)) return fmod_Channel_GetVolume(self, volume);
  if (grp_of(self)) return fmod_ChannelGroup_GetVolume(self, volume);
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_setPitch(void* self, float pitch) {
  if (fmod_channel* c = ch_of(self)) {
    std::lock_guard<std::mutex> lk(g_ch_mu);
    c->pitch = pitch;
    return FMOD_OK_;
  }
  if (grp_of(self)) return fmod_ChannelGroup_SetPitch(self, pitch);
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_getPitch(void* self, float* pitch) {
  if (fmod_channel* c = ch_of(self)) {
    if (pitch) {
      std::lock_guard<std::mutex> lk(g_ch_mu);
      *pitch = c->pitch > 0.0f ? c->pitch : 1.0f;
    }
    return FMOD_OK_;
  }
  if (grp_of(self)) return fmod_ChannelGroup_GetPitch(self, pitch);
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_setMute(void* self, bool mute) {
  if (fmod_channel* c = ch_of(self)) {
    std::lock_guard<std::mutex> lk(g_ch_mu);
    c->muted = mute ? 1 : 0;
    return FMOD_OK_;
  }
  if (grp_of(self)) return fmod_ChannelGroup_SetMute(self, mute ? 1 : 0);
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_getMute(void* self, bool* mute) {
  if (!mute) return FMOD_ERR_INVALID_PARAM_;
  if (fmod_channel* c = ch_of(self)) {
    int m = 0;
    { std::lock_guard<std::mutex> lk(g_ch_mu); m = c->muted; }
    *mute = m != 0;
    return FMOD_OK_;
  }
  if (grp_of(self)) {
    int m = 0;
    const int rc = fmod_ChannelGroup_GetMute(self, &m);
    if (rc == FMOD_OK_) *mute = m != 0;
    return rc;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_isPlaying(void* self, bool* isplaying) {
  if (!isplaying) return FMOD_ERR_INVALID_PARAM_;
  if (obj_check(self, FM_T_CHANNEL)) {
    int p = 0;
    const int rc = fmod_Channel_IsPlaying(self, &p);
    if (rc == FMOD_OK_) *isplaying = p != 0;
    return rc;
  }
  if (fmod_channelgroup* g = grp_of(self)) {
    *isplaying = cc_group_is_playing(g, 0) != 0;
    return FMOD_OK_;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_addDSP(void* self, int index, void* dsp) {
  if (index < 0) return FMOD_ERR_INVALID_PARAM_;
  fmod_obj* d = dsp ? obj_check(dsp, FM_T_DSP) : nullptr;
  if (!d) return FMOD_ERR_INVALID_HANDLE_;
  if (fmod_obj* o = obj_check(self, FM_T_CHANNEL)) {
    if (index == 0) o->ch.dsp_head = d;
    return FMOD_OK_;
  }
  if (fmod_obj* o = obj_check(self, FM_T_CHANNELGROUP)) {
    if (index == 0) o->grp.dsp_head = d;
    return FMOD_OK_;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_removeDSP(void* self, void* dsp) {
  if (dsp && !obj_check(dsp, FM_T_DSP)) return FMOD_ERR_INVALID_HANDLE_;
  if (fmod_obj* o = obj_check(self, FM_T_CHANNEL)) {
    if (!dsp || o->ch.dsp_head == (fmod_obj*)dsp) o->ch.dsp_head = nullptr;
    return FMOD_OK_;
  }
  if (fmod_obj* o = obj_check(self, FM_T_CHANNELGROUP)) {
    if (!dsp || o->grp.dsp_head == dsp) o->grp.dsp_head = nullptr;
    return FMOD_OK_;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_getDSP(void* self, int index, void** dsp) {
  if (index < 0) return FMOD_ERR_INVALID_PARAM_;
  if (fmod_obj* o = obj_check(self, FM_T_CHANNEL)) {
    if (dsp) *dsp = (index == 0) ? (void*)o->ch.dsp_head : nullptr;
    return FMOD_OK_;
  }
  if (fmod_obj* o = obj_check(self, FM_T_CHANNELGROUP)) {
    if (dsp) *dsp = (index == 0) ? o->grp.dsp_head : nullptr;
    return FMOD_OK_;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_setMode(void* self, u32 mode) {
  if (obj_check(self, FM_T_CHANNEL)) return fmod_Channel_SetMode(self, (FMOD_MODE)mode);
  if (fmod_obj* o = obj_check(self, FM_T_CHANNELGROUP)) {
    o->grp.mode = mode;
    return FMOD_OK_;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_getMode(void* self, u32* mode) {
  if (obj_check(self, FM_T_CHANNEL)) {
    FMOD_MODE m = 0;
    const int rc = fmod_Channel_GetMode(self, &m);
    if (rc == FMOD_OK_ && mode) *mode = (u32)m;
    return rc;
  }
  if (fmod_obj* o = obj_check(self, FM_T_CHANNELGROUP)) {
    if (mode) *mode = o->grp.mode;
    return FMOD_OK_;
  }
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_set3DAttributes(void* self, const void* pos, const void* vel) {
  if (obj_check(self, FM_T_CHANNEL))
    return fmod_Channel_Set3DAttributes(self, pos, vel, nullptr);
  if (grp_of(self)) return FMOD_OK_;
  return FMOD_ERR_INVALID_HANDLE_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_setFadePointRamp(void* self, u64 dspclock, float volume) {
  if (!obj_check(self, FM_T_CHANNEL) && !obj_check(self, FM_T_CHANNELGROUP))
    return FMOD_ERR_INVALID_HANDLE_;
  (void)dspclock;
  (void)volume;
  static bool logged = false;
  if (!logged) {
    log_line("fmod-cpp: ChannelControl::setFadePointRamp accepted (timed fade "
             "ramps are not modelled; named)");
    logged = true;
  }
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_ChannelControl_getDSPClock(void* self, u64* dspclock, u64* parentclock) {
  if (!obj_check(self, FM_T_CHANNEL) && !obj_check(self, FM_T_CHANNELGROUP))
    return FMOD_ERR_INVALID_HANDLE_;
  if (dspclock) *dspclock = 0;
  if (parentclock) *parentclock = 0;
  return FMOD_OK_;
}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Sound_getLoopCount(void* self, int* loopcount) {{
  return fmod_Sound_GetLoopCount((void*)self, loopcount);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getFrequency(void* self, float* frequency) {{
  return fmod_Channel_GetFrequency((void*)self, frequency);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_setLoopCount(void* self, int loopcount) {{
  return fmod_Channel_SetLoopCount((void*)self, loopcount);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getLoopCount(void* self, int* loopcount) {{
  return fmod_Channel_GetLoopCount((void*)self, loopcount);
}}

extern "C" FMOD_RESULT TRT_GUEST_ABI fmodcpp_Channel_getChannelGroup(void* self, FMOD_CHANNELGROUP** group) {{
  return fmod_Channel_GetChannelGroup((void*)self, group);
}}

static const trt_named_fn k_fmod_cpp_fns[] = {
       {"?addCallback@AsyncThread@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@H@Z@Z", (void*)&fmodcpp_AsyncThread_addCallback},
       {"?addDSP@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVDSP@2@PEAPEAVDSPConnection@2@@Z", (void*)&fmodcpp_ChannelGroup_addDSP},
       {"?addGroup@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEAV12@@Z", (void*)&fmodcpp_ChannelGroup_addGroup},
       {"?addInput@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@PEAV12@PEAPEAVDSPConnection@2@@Z", (void*)&fmodcpp_DSP_addInput},
       {"?close@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_System_close},
       {"?createChannelGroupInternal@SystemI@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAPEAVChannelGroupI@2@_N2@Z", (void*)&fmodcpp_SystemI_createChannelGroupInternal},
       {"?createChannelGroup@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAPEAVChannelGroup@2@@Z", (void*)&fmodcpp_System_createChannelGroup},
       {"?createDSPByPlugin@System@FMOD@@QEAA?AW4FMOD_RESULT@@IPEAPEAVDSP@2@@Z", (void*)&fmodcpp_System_createDSPByPlugin},
       {"?createDSPByType@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_DSP_TYPE@@PEAPEAVDSP@2@@Z", (void*)&fmodcpp_System_createDSPByType},
       {"?createDSP@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_DSP_DESCRIPTION@@PEAPEAVDSP@2@@Z", (void*)&fmodcpp_System_createDSP},
       {"?createReverb@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVReverb@2@@Z", (void*)&fmodcpp_System_createReverb},
       {"?createSoundInternal@SystemI@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIIIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVFile@2@_NPEAPEAVSoundI@2@@Z", (void*)&fmodcpp_SystemI_createSoundInternal},
       {"?createSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVSound@2@@Z", (void*)&fmodcpp_System_createSound},
       {"?createStream@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVSound@2@@Z", (void*)&fmodcpp_System_createStream},
       {"?disconnectAll@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@_N0@Z", (void*)&fmodcpp_DSP_disconnectAll},
       {"?disconnectFrom@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@PEAV12@@Z", (void*)&fmodcpp_DSP_disconnectFrom},
       {"?FS_convertMultiChannelLevelToSpeakerLevel@System@FMOD@@QEAA?AW4FMOD_RESULT@@QEAY07MQEAY07$$CBMH@Z", (void*)&fmodcpp_System_FS_convertMultiChannelLevelToSpeakerLevel},
       {"?FS_GetEmulatedChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_System_FS_GetEmulatedChannelsUsed},
       {"?FS_GetHardwareChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_System_FS_GetHardwareChannelsUsed},
       {"?FS_GetSoftwareChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_System_FS_GetSoftwareChannelsUsed},
       {"?get3DAttributes@Reverb@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_VECTOR@@PEAM1@Z", (void*)&fmodcpp_Reverb_get3DAttributes},
       {"?get3DListenerAttributes@System@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAUFMOD_VECTOR@@000@Z", (void*)&fmodcpp_System_get3DListenerAttributes},
       {"?get3DNumListeners@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_System_get3DNumListeners},
       {"?get3DSettings@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM00@Z", (void*)&fmodcpp_System_get3DSettings},
       {"?getActive@Reverb@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z", (void*)&fmodcpp_Reverb_getActive},
       {"?getAdvancedSettings@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_ADVANCEDSETTINGS@@@Z", (void*)&fmodcpp_System_getAdvancedSettings},
       {"?getAsyncThread@AsyncThread@FMOD@@SA?AW4FMOD_RESULT@@PEAVSystemI@2@HPEAPEAV12@@Z", (void*)&fmodcpp_AsyncThread_getAsyncThread},
       {"?getAudibility@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z", (void*)&fmodcpp_Channel_getAudibility},
       {"?getChannel@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAVChannel@2@@Z", (void*)&fmodcpp_ChannelGroup_getChannel},
       {"?getCurrentSound@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVSound@2@@Z", (void*)&fmodcpp_Channel_getCurrentSound},
       {"?getDefaults@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM00PEAH@Z", (void*)&fmodcpp_DSP_getDefaults},
       {"?getDefaults@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM00PEAH@Z", (void*)&fmodcpp_Sound_getDefaults},
       {"?getDelay@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_DELAYTYPE@@PEAI1@Z", (void*)&fmodcpp_Channel_getDelay},
       {"?getDriverCaps@System@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAIPEAHPEAW4FMOD_SPEAKERMODE@@@Z", (void*)&fmodcpp_System_getDriverCaps},
       {"?getDSPBufferSize@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAIPEAH@Z", (void*)&fmodcpp_System_getDSPBufferSize},
       {"?getDSPClock@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI0@Z", (void*)&fmodcpp_System_getDSPClock},
       {"?getDSPHead@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVDSP@2@@Z", (void*)&fmodcpp_ChannelGroup_getDSPHead},
       {"?getFinalFrequency@ChannelI@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z", (void*)&fmodcpp_ChannelI_getFinalFrequency},
       {"?getFormat@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_SOUND_TYPE@@PEAW4FMOD_SOUND_FORMAT@@PEAH2@Z", (void*)&fmodcpp_Sound_getFormat},
       {"?getGeometryOcclusion@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_VECTOR@@0PEAM1@Z", (void*)&fmodcpp_System_getGeometryOcclusion},
       {"?getGlobals@SystemI@FMOD@@SA?AW4FMOD_RESULT@@PEAPEAVGlobal@2@@Z", (void*)&fmodcpp_SystemI_getGlobals},
       {"?getHardwareChannels@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_System_getHardwareChannels},
       {"?getInfo@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@PEADPEAIPEAH22@Z", (void*)&fmodcpp_DSP_getInfo},
       {"?getInput@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAV12@PEAPEAVDSPConnection@2@@Z", (void*)&fmodcpp_DSP_getInput},
       {"?getLength@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAII@Z", (void*)&fmodcpp_Sound_getLength},
       {"?getMasterChannelGroup@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVChannelGroup@2@@Z", (void*)&fmodcpp_System_getMasterChannelGroup},
       {"?getMemoryInfo@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@IIPEAIPEAUFMOD_MEMORY_USAGE_DETAILS@@@Z", (void*)&fmodcpp_Sound_getMemoryInfo},
       {"?getMemoryUsedImpl@SystemI@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVMemoryTracker@2@@Z", (void*)&fmodcpp_SystemI_getMemoryUsedImpl},
       {"?getMode@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z", (void*)&fmodcpp_Channel_getMode},
       {"?getMode@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z", (void*)&fmodcpp_Sound_getMode},
       {"?getMute@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z", (void*)&fmodcpp_ChannelGroup_getMute},
       {"?getNumChannels@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_ChannelGroup_getNumChannels},
       {"?getNumDrivers@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_System_getNumDrivers},
       {"?getNumGroups@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_ChannelGroup_getNumGroups},
       {"?getNumInputs@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_DSP_getNumInputs},
       {"?getNumPlugins@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_PLUGINTYPE@@PEAH@Z", (void*)&fmodcpp_System_getNumPlugins},
       {"?getNumSubSounds@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_Sound_getNumSubSounds},
       {"?getNumSyncPoints@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_Sound_getNumSyncPoints},
       {"?getOpenState@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_OPENSTATE@@PEAIPEA_N2@Z", (void*)&fmodcpp_Sound_getOpenState},
       {"?getOutput@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAV12@PEAPEAVDSPConnection@2@@Z", (void*)&fmodcpp_DSP_getOutput},
       {"?getOutputHandle@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAX@Z", (void*)&fmodcpp_System_getOutputHandle},
       {"?getParameterInfo@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAD00HPEAM1@Z", (void*)&fmodcpp_DSP_getParameterInfo},
       {"?getPaused@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z", (void*)&fmodcpp_Channel_getPaused},
       {"?getPluginHandle@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_PLUGINTYPE@@HPEAI@Z", (void*)&fmodcpp_System_getPluginHandle},
       {"?getPluginInfo@System@FMOD@@QEAA?AW4FMOD_RESULT@@IPEAW4FMOD_PLUGINTYPE@@PEADHPEAI@Z", (void*)&fmodcpp_System_getPluginInfo},
       {"?getPosition@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAII@Z", (void*)&fmodcpp_Channel_getPosition},
       {"?getProperties@Reverb@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_REVERB_PROPERTIES@@@Z", (void*)&fmodcpp_Reverb_getProperties},
       {"?getReverbAmbientProperties@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_REVERB_PROPERTIES@@@Z", (void*)&fmodcpp_System_getReverbAmbientProperties},
       {"?getReverbProperties@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_REVERB_CHANNELPROPERTIES@@@Z", (void*)&fmodcpp_Channel_getReverbProperties},
       {"?getReverbProperties@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_REVERB_PROPERTIES@@@Z", (void*)&fmodcpp_System_getReverbProperties},
       {"?getSoftwareChannels@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_System_getSoftwareChannels},
       {"?getSoftwareFormat@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAHPEAW4FMOD_SOUND_FORMAT@@00PEAW4FMOD_DSP_RESAMPLER@@0@Z", (void*)&fmodcpp_System_getSoftwareFormat},
       {"?getSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_SPEAKERMODE@@@Z", (void*)&fmodcpp_System_getSpeakerMode},
       {"?getSubSound@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAV12@@Z", (void*)&fmodcpp_Sound_getSubSound},
       {"?getType@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_DSP_TYPE@@@Z", (void*)&fmodcpp_DSP_getType},
       {"?getUserData@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAX@Z", (void*)&fmodcpp_DSP_getUserData},
       {"?getUserDataInternal@SoundI@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAX@Z", (void*)&fmodcpp_SoundI_getUserDataInternal},
       {"?getVolume@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z", (void*)&fmodcpp_ChannelGroup_getVolume},
       {"?init@System@FMOD@@QEAA?AW4FMOD_RESULT@@HIPEAX@Z", (void*)&fmodcpp_System_init},
       {"?isPlaying@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z", (void*)&fmodcpp_Channel_isPlaying},
       {"?loadPlugin@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAII@Z", (void*)&fmodcpp_System_loadPlugin},
       {"?overrideReverbProperties@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_REVERB_CHANNELPROPERTIES@@@Z", (void*)&fmodcpp_ChannelGroup_overrideReverbProperties},
       {"?overrideSpeakerMix@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@MMMMMMMM@Z", (void*)&fmodcpp_ChannelGroup_overrideSpeakerMix},
       {"?playDSP@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_CHANNELINDEX@@PEAVDSP@2@_NPEAPEAVChannel@2@@Z", (void*)&fmodcpp_SystemEx_playDSP},
       {"?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_CHANNELINDEX@@PEAVSound@2@_NPEAPEAVChannel@2@@Z", (void*)&fmodcpp_SystemEx_playSound},
       {"?registerDSP@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_DSP_DESCRIPTION@@PEAI@Z", (void*)&fmodcpp_System_registerDSP},
       {"?release@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_ChannelGroup_release},
       {"?release@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_DSP_release},
       {"?release@Reverb@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_Reverb_release},
       {"?release@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_Sound_release},
       {"?release@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_System_release},
       {"?removeCallback@AsyncThread@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@H@Z@Z", (void*)&fmodcpp_AsyncThread_removeCallback},
       {"?set3DAttributes@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_VECTOR@@0@Z", (void*)&fmodcpp_Channel_set3DAttributes},
       {"?set3DAttributes@Reverb@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_VECTOR@@MM@Z", (void*)&fmodcpp_Reverb_set3DAttributes},
       {"?set3DConeOrientation@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_VECTOR@@@Z", (void*)&fmodcpp_Channel_set3DConeOrientation},
       {"?set3DConeSettings@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@MMM@Z", (void*)&fmodcpp_Channel_set3DConeSettings},
       {"?set3DDistanceFilter@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@_NMM@Z", (void*)&fmodcpp_Channel_set3DDistanceFilter},
       {"?set3DDopplerLevel@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_Channel_set3DDopplerLevel},
       {"?set3DListenerAttributes@System@FMOD@@QEAA?AW4FMOD_RESULT@@HPEBUFMOD_VECTOR@@000@Z", (void*)&fmodcpp_System_set3DListenerAttributes},
       {"?set3DMinMaxDistance@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@MM@Z", (void*)&fmodcpp_Channel_set3DMinMaxDistance},
       {"?set3DNumListeners@System@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z", (void*)&fmodcpp_System_set3DNumListeners},
       {"?set3DOcclusion@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@MM@Z", (void*)&fmodcpp_Channel_set3DOcclusion},
       {"?set3DOcclusion@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@MM@Z", (void*)&fmodcpp_ChannelGroup_set3DOcclusion},
       {"?set3DPanLevel@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_Channel_set3DPanLevel},
       {"?set3DSpread@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_Channel_set3DSpread},
       {"?setActive@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_DSP_setActive},
       {"?setActive@Reverb@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_Reverb_setActive},
       {"?setAdvancedSettings@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_ADVANCEDSETTINGS@@@Z", (void*)&fmodcpp_System_setAdvancedSettings},
       {"?setBypass@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_DSP_setBypass},
       {"?setCallback@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@PEAUFMOD_CHANNEL@@W4FMOD_CHANNEL_CALLBACKTYPE@@PEAX2@Z@Z", (void*)&fmodcpp_Channel_setCallback},
       {"?setCallback@System@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@PEAUFMOD_SYSTEM@@W4FMOD_SYSTEM_CALLBACKTYPE@@PEAX2@Z@Z", (void*)&fmodcpp_System_setCallback},
       {"?setChannelGroup@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVChannelGroup@2@@Z", (void*)&fmodcpp_Channel_setChannelGroup},
       {"?setDefaults@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@MMMH@Z", (void*)&fmodcpp_DSP_setDefaults},
       {"?setDefaults@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@MMMH@Z", (void*)&fmodcpp_Sound_setDefaults},
       {"?setDelay@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_DELAYTYPE@@II@Z", (void*)&fmodcpp_Channel_setDelay},
       {"?setDriver@System@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z", (void*)&fmodcpp_System_setDriver},
       {"?setDSPBufferSize@System@FMOD@@QEAA?AW4FMOD_RESULT@@IH@Z", (void*)&fmodcpp_System_setDSPBufferSize},
       {"?setFileSystem@System@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@PEBDHPEAIPEAPEAX2@ZP6A?AW43@PEAX4@ZP6A?AW43@44I14@ZP6A?AW43@4I4@ZP6A?AW43@PEAUFMOD_ASYNCREADINFO@@4@Z5H@Z", (void*)&fmodcpp_System_setFileSystem},
       {"?setFrequency@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_Channel_setFrequency},
       {"?setInputChannelMix@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAMH@Z", (void*)&fmodcpp_Channel_setInputChannelMix},
       {"?setLevels@DSPConnection@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_SPEAKER@@PEAMH@Z", (void*)&fmodcpp_DSPConnection_setLevels},
       {"?setLoopCount@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z", (void*)&fmodcpp_Sound_setLoopCount},
       {"?setMix@DSPConnection@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_DSPConnection_setMix},
       {"?setMode@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@I@Z", (void*)&fmodcpp_Channel_setMode},
       {"?setMode@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@I@Z", (void*)&fmodcpp_Sound_setMode},
       {"?setMute@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_ChannelGroup_setMute},
       {"?setOutput@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_OUTPUTTYPE@@@Z", (void*)&fmodcpp_System_setOutput},
       {"?setPan@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_Channel_setPan},
       {"?setParameter@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@HM@Z", (void*)&fmodcpp_DSP_setParameter},
       {"?setPaused@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_Channel_setPaused},
       {"?setPaused@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_ChannelGroup_setPaused},
       {"?setPitch@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_ChannelGroup_setPitch},
       {"?setPosition@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@II@Z", (void*)&fmodcpp_Channel_setPosition},
       {"?setProperties@Reverb@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_REVERB_PROPERTIES@@@Z", (void*)&fmodcpp_Reverb_setProperties},
       {"?setReverbAmbientProperties@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_REVERB_PROPERTIES@@@Z", (void*)&fmodcpp_System_setReverbAmbientProperties},
       {"?setReverbProperties@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_REVERB_CHANNELPROPERTIES@@@Z", (void*)&fmodcpp_Channel_setReverbProperties},
       {"?setReverbProperties@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_REVERB_PROPERTIES@@@Z", (void*)&fmodcpp_System_setReverbProperties},
       {"?setSoftwareChannels@System@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z", (void*)&fmodcpp_System_setSoftwareChannels},
       {"?setSoftwareFormat@System@FMOD@@QEAA?AW4FMOD_RESULT@@HW4FMOD_SOUND_FORMAT@@HHW4FMOD_DSP_RESAMPLER@@@Z", (void*)&fmodcpp_System_setSoftwareFormat},
       {"?setSpeakerLevels@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_SPEAKER@@PEAMH@Z", (void*)&fmodcpp_Channel_setSpeakerLevels},
       {"?setSpeakerMix@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@MMMMMMMM@Z", (void*)&fmodcpp_Channel_setSpeakerMix},
       {"?setSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_SPEAKERMODE@@@Z", (void*)&fmodcpp_System_setSpeakerMode},
       {"?setStreamBufferSize@System@FMOD@@QEAA?AW4FMOD_RESULT@@II@Z", (void*)&fmodcpp_System_setStreamBufferSize},
       {"?setSubSound@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAV12@@Z", (void*)&fmodcpp_Sound_setSubSound},
       {"?setUserData@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAX@Z", (void*)&fmodcpp_Channel_setUserData},
       {"?setUserDataInternal@SoundI@FMOD@@QEAA?AW4FMOD_RESULT@@PEAX@Z", (void*)&fmodcpp_SoundI_setUserDataInternal},
       {"?setVolume@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_Channel_setVolume},
       {"?setVolume@ChannelGroup@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_ChannelGroup_setVolume},
       {"?stop@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_Channel_stop},
       {"?update@System@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_System_update},
       {"?validate@ChannelI@FMOD@@SA?AW4FMOD_RESULT@@PEAVChannel@2@PEAPEAV12@@Z", (void*)&fmodcpp_ChannelI_validate},
       {"?wakeupThread@AsyncThread@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_AsyncThread_wakeupThread},
       // FMOD Core 1.x/2.x C++ members (ChannelControl base class, Core System
       // create/play signatures, and the remaining Sound/Channel getters).
       {"?addDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAVDSP@2@@Z", (void*)&fmodcpp_ChannelControl_addDSP},
       {"?getChannelGroup@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVChannelGroup@2@@Z", (void*)&fmodcpp_Channel_getChannelGroup},
       {"?getDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAVDSP@2@@Z", (void*)&fmodcpp_ChannelControl_getDSP},
       {"?getDSPClock@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_K0@Z", (void*)&fmodcpp_ChannelControl_getDSPClock},
       {"?getFrequency@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z", (void*)&fmodcpp_Channel_getFrequency},
       {"?getLoopCount@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_Channel_getLoopCount},
       {"?getLoopCount@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z", (void*)&fmodcpp_Sound_getLoopCount},
       {"?getMode@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z", (void*)&fmodcpp_ChannelControl_getMode},
       {"?getMute@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z", (void*)&fmodcpp_ChannelControl_getMute},
       {"?getPaused@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z", (void*)&fmodcpp_ChannelControl_getPaused},
       {"?getPitch@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z", (void*)&fmodcpp_ChannelControl_getPitch},
       {"?getVolume@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z", (void*)&fmodcpp_ChannelControl_getVolume},
       {"?isPlaying@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z", (void*)&fmodcpp_ChannelControl_isPlaying},
       {"?playDSP@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVDSP@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z", (void*)&fmodcpp_System_playDSP},
       {"?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVSound@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z", (void*)&fmodcpp_System_playSound},
       {"?removeDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVDSP@2@@Z", (void*)&fmodcpp_ChannelControl_removeDSP},
       {"?set3DAttributes@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_VECTOR@@0@Z", (void*)&fmodcpp_ChannelControl_set3DAttributes},
       {"?setFadePointRamp@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_KM@Z", (void*)&fmodcpp_ChannelControl_setFadePointRamp},
       {"?setLoopCount@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z", (void*)&fmodcpp_Channel_setLoopCount},
       {"?setMode@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@I@Z", (void*)&fmodcpp_ChannelControl_setMode},
       {"?setMute@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_ChannelControl_setMute},
       {"?setPaused@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z", (void*)&fmodcpp_ChannelControl_setPaused},
       {"?setPitch@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_ChannelControl_setPitch},
       {"?setVolume@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z", (void*)&fmodcpp_ChannelControl_setVolume},
       {"?stop@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@XZ", (void*)&fmodcpp_ChannelControl_stop},
       {"?System_Create@FMOD@@YA?AW4FMOD_RESULT@@PEAPEAVSystem@1@I@Z", (void*)&fmodcpp_System_Create},
       {"?System_Create@FMOD@@YA?AW4FMOD_RESULT@@PEAPEAVSystem@1@@Z", (void*)&fmodcpp_System_Create1},
};

int trt_bridge_register_fmod(void) {
  static const trt_named_fn k_fmod_fns[] = {
      {"FMOD_System_Create", (void*)&fmod_System_Create},
      {"FMOD_System_Release", (void*)&fmod_System_Release},
      {"FMOD_System_Init", (void*)&fmod_System_Init},
      {"FMOD_System_Close", (void*)&fmod_System_Close},
      {"FMOD_System_Update", (void*)&fmod_System_Update},
      {"FMOD_System_CreateSound", (void*)&fmod_System_CreateSound},
      {"FMOD_System_CreateStream", (void*)&fmod_System_CreateStream},
      {"FMOD_System_PlaySound", (void*)&fmod_System_PlaySound},
      {"FMOD_System_GetMasterChannelGroup",
       (void*)&fmod_System_GetMasterChannelGroup},
      {"FMOD_System_SetOutput", (void*)&fmod_System_SetOutput},
      {"FMOD_System_SetSpeakerMode", (void*)&fmod_System_SetSpeakerMode},
      {"FMOD_System_SetDSPBufferSize", (void*)&fmod_System_SetDSPBufferSize},
      {"FMOD_Sound_Release", (void*)&fmod_Sound_Release},
      {"FMOD_Sound_SetMode", (void*)&fmod_Sound_SetMode},
      {"FMOD_Sound_GetMode", (void*)&fmod_Sound_GetMode},
      {"FMOD_Sound_GetLength", (void*)&fmod_Sound_GetLength},
      {"FMOD_Channel_Stop", (void*)&fmod_Channel_Stop},
      {"FMOD_Channel_SetVolume", (void*)&fmod_Channel_SetVolume},
      {"FMOD_Channel_GetVolume", (void*)&fmod_Channel_GetVolume},
      {"FMOD_Channel_SetPaused", (void*)&fmod_Channel_SetPaused},
      {"FMOD_Channel_GetPaused", (void*)&fmod_Channel_GetPaused},
      {"FMOD_Channel_IsPlaying", (void*)&fmod_Channel_IsPlaying},
      {"FMOD_Channel_SetFrequency", (void*)&fmod_Channel_SetFrequency},
      {"FMOD_Channel_SetPosition", (void*)&fmod_Channel_SetPosition},
      {"FMOD_ChannelGroup_AddChannelGroup",
       (void*)&fmod_ChannelGroup_AddChannelGroup},
      {"FMOD_ChannelGroup_SetVolume", (void*)&fmod_ChannelGroup_SetVolume},
      {"FMOD_Memory_Initialize", (void*)&fmod_Memory_Initialize},
      {"FMOD_Debug_Initialize", (void*)&fmod_Debug_Initialize},
  };
  // FMOD Ex and Studio ship under these module names; one table serves all
  trt_module_register("fmodex.dll", TRT_ROUTE_BUILTIN, k_fmod_fns,
                      (int)(sizeof(k_fmod_fns) / sizeof(k_fmod_fns[0])));
  trt_module_register("fmodex64.dll", TRT_ROUTE_BUILTIN, k_fmod_fns,
                      (int)(sizeof(k_fmod_fns) / sizeof(k_fmod_fns[0])));
  trt_module_register("fmod.dll", TRT_ROUTE_BUILTIN, k_fmod_fns,
                      (int)(sizeof(k_fmod_fns) / sizeof(k_fmod_fns[0])));
  trt_module_register("fmodstudio.dll", TRT_ROUTE_BUILTIN, k_fmod_fns,
                      (int)(sizeof(k_fmod_fns) / sizeof(k_fmod_fns[0])));
  trt_module_register("fmodstudioL.dll", TRT_ROUTE_BUILTIN, k_fmod_fns,
                      (int)(sizeof(k_fmod_fns) / sizeof(k_fmod_fns[0])));
  // C++ API: FMOD Ex / low-level-core member functions, keyed by the mangled
  // import names. Registered on the Ex/core module names only -- NOT on
  // fmodstudio.dll/fmodstudioL.dll: those export FMOD::Studio::* (served by
  // bridge_fmod_studio), and Ex members there would be wrong-module names
  // that shadow a Studio table under merge-replace registration.
  trt_module_register("fmodex.dll", TRT_ROUTE_BUILTIN, k_fmod_cpp_fns,
                      (int)(sizeof(k_fmod_cpp_fns) / sizeof(k_fmod_cpp_fns[0])));
  trt_module_register("fmodex64.dll", TRT_ROUTE_BUILTIN, k_fmod_cpp_fns,
                      (int)(sizeof(k_fmod_cpp_fns) / sizeof(k_fmod_cpp_fns[0])));
  trt_module_register("fmod.dll", TRT_ROUTE_BUILTIN, k_fmod_cpp_fns,
                      (int)(sizeof(k_fmod_cpp_fns) / sizeof(k_fmod_cpp_fns[0])));
  char line[256];
  snprintf(line, sizeof(line),
           "fmod: registered %d C (5 module names) + %d C++ (fmodex/fmodex64/fmod) "
           "(wav/pcm real, compressed named-silent)",
           (int)(sizeof(k_fmod_fns) / sizeof(k_fmod_fns[0])),
           (int)(sizeof(k_fmod_cpp_fns) / sizeof(k_fmod_cpp_fns[0])));
  log_line(line);
  return 0;
}
