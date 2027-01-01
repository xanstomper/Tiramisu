// tiramisu/src/trt/bridge_wwise.cpp
// Audiokinetic Wwise SoundEngine bridge — real .bnk (BKHD/DIDX/DATA/HIRC)
// parsing, .wem PCM/IMA-ADPCM/Ogg/MP3 decoding via audio_codecs, RTPC/State/
// Switch/GameObject tracking, and real PCM voice submission to the host mixer.
//
// C++ surface: native (non-Unity) titles import the MSVC-mangled
// AK::SoundEngine::* / AK::MemoryMgr::* / AK::StreamMgr::* /
// AK::MusicEngine::* names from AkSoundEngine.dll & friends. The
// k_wwise_cpp_fns table at the end maps those names (classic pre-2021 and
// 2023-era signature variants side by side; each name demangle-verified
// against the SDK declaration it was generated from) onto the same impls
// as the C/CSharp names above. Event callbacks (AK_EndOfEvent) fire from
// RenderAudio/Term; bank callbacks complete synchronously after the
// (synchronous) bank load/unload so a title spinning on the callback flag
// cannot softlock.
#include "bridge_wwise.h"
#include "audio_codecs.h"
#include "bridge_audio.h"
#include "images.h"
#include "thunk.h"
#include "trt.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// Preserved legacy return contract (AK_Success = 0) expected by existing tests
// and thunked Wwise shims.
constexpr int AK_Success = 0;
constexpr int AK_Fail = 2;

struct wwise_media_blob {
  u32 media_id = 0;
  std::vector<u8> bytes;
};

struct wwise_action {
  u32 action_id = 0;
  u8 scope = 0;
  u8 type = 0;       // 1 = Stop, 2 = Pause, 3 = Resume, 4 = Play
  u32 target_id = 0; // Sound / Container ID
};

struct wwise_bank {
  u32 bank_id = 0;
  std::string name;
  std::unordered_map<u32, wwise_media_blob> media;       // media_id -> .wem bytes
  std::unordered_map<u32, u32> sound_to_media;           // sound_obj_id -> media_id
  std::unordered_map<u32, std::vector<u32>> containers;  // RanSeq/Switch/ActorMixer -> child IDs
  std::unordered_map<u32, wwise_action> actions;         // action_id -> action
  std::unordered_map<u32, std::vector<u32>> events;      // event_id -> action_ids
};

struct wwise_pending_voice {
  u64 voice_id = 0;
  u32 game_obj = 0;
  u32 media_id = 0;
  float volume = 1.0f;
  std::vector<int16_t> pcm;
  u32 rate = 44100;
  u32 channels = 2;
};

std::mutex g_wwise_mu;
std::atomic<bool> g_wwise_init{false};
std::atomic<u32> g_next_playing_id{1};
std::atomic<u32> g_next_bank_id{100};
std::atomic<u64> g_total_samples_submitted{0};

std::string g_base_path;
std::unordered_map<u32, wwise_bank> g_banks;
std::unordered_map<u32, std::string> g_game_objs;
std::unordered_map<u32, float> g_rtpcs;
std::unordered_map<u32, float> g_bus_volumes;  // game_obj -> output bus gain
std::unordered_map<u32, u32> g_states;
std::unordered_map<u64, u32> g_switches;  // (game_obj << 32) | group_id -> state_id
std::vector<wwise_pending_voice> g_pending_voices;
u32 g_container_rr = 0;

// --- C++-surface state (positions/listeners/callbacks/pools) ---
struct wwise_event_callback {
  void* cb = nullptr;
  void* cookie = nullptr;
  u32 playing_id = 0;
  u32 event_id = 0;
  u64 game_obj = 0;
};
std::vector<wwise_event_callback> g_event_callbacks;
std::unordered_map<u32, u32> g_playing_event;  // playing_id -> event_id
std::unordered_map<u32, std::array<float, 9>> g_positions;
std::unordered_map<u32, std::array<float, 9>> g_listener_positions;
std::unordered_map<u32, std::vector<u64>> g_listeners;  // emitter -> listeners
std::vector<u64> g_default_listeners;
std::unordered_map<u32, float> g_scaling;           // game_obj -> attenuation scale
std::unordered_map<u32, float> g_listener_scaling;  // listener index -> scale
std::unordered_map<u32, u64> g_distance_probe;
std::unordered_map<u32, u32> g_aux_send_count;
std::unordered_map<u64, std::pair<float, float>> g_obstruction;
std::unordered_map<u64, u32> g_obstruction_count;
std::vector<float> g_speaker_angles;
float g_height_angle = 0.0f;
float g_volume_threshold = -96.0f;
u32 g_max_voices = 0;
int g_panning_rule = 0;
u32 g_random_seed = 0;
bool g_bg_muted = false;
bool g_suspended = false;
std::atomic<u32> g_buffer_tick{0};
bool g_mem_init = false;
std::unordered_map<int, std::unique_ptr<std::string>> g_pools;
int g_next_pool_id = 1;
struct mm_alloc_rec { void* base; size_t size; };
std::unordered_map<void*, mm_alloc_rec> g_mm_allocs;
void* g_file_resolver = nullptr;
std::string g_current_language;

// AkGameObjectID is 64-bit in the C++ API; the bridge keys game objects by
// u32 (the C/CSharp surface). Fold high bits in so pointer-valued IDs do
// not all collapse onto their low word's neighbours more than necessary.
inline u32 fold_id(u64 id) {
  return static_cast<u32>(id) ^ static_cast<u32>(id >> 32);
}

void log_named(const char* what) {
  char buf[224];
  snprintf(buf, sizeof(buf), "wwise: %s", what);
  trt_core_log(buf);
}

inline u32 rd32(const u8* p) {
  u32 v = 0;
  memcpy(&v, p, 4);
  return v;
}

// Wwise FNV-1 32-bit lowercase hash (official AkSoundEngine::GetIDFromString)
u32 wwise_fnv1(const char* str) {
  if (!str || !*str) return 0;
  u32 h = 2166136261u;
  for (const unsigned char* p = reinterpret_cast<const unsigned char*>(str); *p; ++p) {
    unsigned char c = *p;
    if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32);
    h = (h * 16777619u) ^ c;
  }
  return h;
}

void log_wwise_summary(const char* verb, u32 banks_cnt, u64 samples_cnt) {
  char buf[192];
  snprintf(buf, sizeof(buf),
           "wwise: %s, %u banks loaded, %llu samples submitted",
           verb, banks_cnt, static_cast<unsigned long long>(samples_cnt));
  trt_core_log(buf);
}

// Parse a Wwise SoundBank (.bnk) binary buffer: BKHD, DIDX, DATA, HIRC.
bool parse_wwise_bank(const u8* data, size_t size, wwise_bank* out) {
  if (!data || size < 16u || !out) return false;
  if (memcmp(data, "BKHD", 4) != 0) return false;

  struct didx_entry { u32 id, off, sz; };
  std::vector<didx_entry> didx;
  const u8* data_chunk = nullptr;
  size_t data_chunk_sz = 0;
  const u8* hirc_chunk = nullptr;
  size_t hirc_chunk_sz = 0;

  size_t pos = 0;
  while (pos + 8u <= size) {
    const u8* cid = data + pos;
    const u32 clen = rd32(data + pos + 4u);
    pos += 8u;
    if (clen > size - pos) break;
    const u8* body = data + pos;

    if (memcmp(cid, "BKHD", 4) == 0 && clen >= 8u) {
      // body[0..3] = bank generator version, body[4..7] = bank_id
      out->bank_id = rd32(body + 4u);
    } else if (memcmp(cid, "DIDX", 4) == 0) {
      const size_t n = clen / 12u;
      didx.reserve(n);
      for (size_t i = 0; i < n; ++i) {
        didx.push_back({rd32(body + i * 12u),
                        rd32(body + i * 12u + 4u),
                        rd32(body + i * 12u + 8u)});
      }
    } else if (memcmp(cid, "DATA", 4) == 0) {
      data_chunk = body;
      data_chunk_sz = clen;
    } else if (memcmp(cid, "HIRC", 4) == 0) {
      hirc_chunk = body;
      hirc_chunk_sz = clen;
    }
    pos += clen;
  }

  if (data_chunk && !didx.empty()) {
    for (const auto& e : didx) {
      if (e.sz == 0 || e.off > data_chunk_sz || e.sz > data_chunk_sz - e.off)
        continue;
      if (e.sz > (64u << 20)) continue;
      wwise_media_blob blob;
      blob.media_id = e.id;
      blob.bytes.assign(data_chunk + e.off, data_chunk + e.off + e.sz);
      out->media[e.id] = std::move(blob);
    }
  }

  if (hirc_chunk && hirc_chunk_sz >= 4u) {
    const u32 num_objs = rd32(hirc_chunk);
    size_t hp = 4u;
    for (u32 i = 0; i < num_objs && hp + 5u <= hirc_chunk_sz; ++i) {
      const u8 type = hirc_chunk[hp];
      const u32 obj_sz = rd32(hirc_chunk + hp + 1u);
      hp += 5u;
      if (obj_sz < 4u || obj_sz > hirc_chunk_sz - hp) break;
      const u32 obj_id = rd32(hirc_chunk + hp);
      const u8* ob = hirc_chunk + hp + 4u;
      const u32 ob_len = obj_sz - 4u;

      if (type == 2u && ob_len >= 9u) {
        // Sound SFX/Voice: AkBankSourceData starts with u32 plugin_id + u8 stream_type + u32 source_id
        u32 source_id = rd32(ob + 5u);
        if (out->media.find(source_id) == out->media.end() && ob_len >= 13u) {
          // Some Wwise versions prepend 4 bytes of plugin/source flags
          const u32 alt = rd32(ob + 9u);
          if (out->media.find(alt) != out->media.end()) source_id = alt;
        }
        out->sound_to_media[obj_id] = source_id;
      } else if (type == 3u && ob_len >= 6u) {
        // Action: u8 scope, u8 action_type, u32 target_id
        wwise_action act;
        act.action_id = obj_id;
        act.scope = ob[0];
        act.type = ob[1];
        act.target_id = rd32(ob + 2u);
        out->actions[obj_id] = act;
      } else if (type == 4u && ob_len >= 5u) {
        // Event: either u32 count (v<=120) or u8 count (v>=122) followed by action IDs
        std::vector<u32> aids;
        const u32 cnt32 = rd32(ob);
        if (cnt32 <= 256u && ob_len == 4u + cnt32 * 4u) {
          for (u32 k = 0; k < cnt32; ++k) aids.push_back(rd32(ob + 4u + k * 4u));
        } else {
          const u32 cnt8 = ob[0];
          if (1u + cnt8 * 4u <= ob_len) {
            for (u32 k = 0; k < cnt8; ++k) aids.push_back(rd32(ob + 1u + k * 4u));
          }
        }
        if (!aids.empty()) out->events[obj_id] = std::move(aids);
      } else if ((type == 5u || type == 6u || type == 7u) && ob_len >= 8u) {
        // RanSeqCntr (5), SwitchCntr (6), ActorMixer (7): extract child object IDs.
        // Supports both compact `[u32 count][u32 child_ids...]` layouts and full
        // Wwise node-parameter-prefixed layouts (scanning u32 aligned offsets for
        // a valid count + child IDs matching known sounds/media/containers).
        std::vector<u32> kids;
        const u32 c0 = rd32(ob);
        if (c0 > 0 && c0 <= 64u && ob_len == 4u + c0 * 4u) {
          for (u32 k = 0; k < c0; ++k) kids.push_back(rd32(ob + 4u + k * 4u));
        } else {
          for (size_t off = 0; off + 8u <= ob_len; off += 4u) {
            const u32 cnt = rd32(ob + off);
            if (cnt == 0 || cnt > 64u || off + 4u + cnt * 4u > ob_len) continue;
            bool any_known = false;
            for (u32 k = 0; k < cnt; ++k) {
              const u32 cid = rd32(ob + off + 4u + k * 4u);
              if (out->sound_to_media.count(cid) || out->media.count(cid) ||
                  out->containers.count(cid)) {
                any_known = true;
                break;
              }
            }
            if (any_known) {
              for (u32 k = 0; k < cnt; ++k) kids.push_back(rd32(ob + off + 4u + k * 4u));
              break;
            }
          }
        }
        if (!kids.empty()) out->containers[obj_id] = std::move(kids);
      }
      hp += obj_sz;
    }
  }
  return true;
}

bool read_file_vfs_or_host(const char* name, std::vector<u8>* out) {
  if (!name || !name[0] || !out) return false;
  std::string path = name;
  if (!g_base_path.empty() && path.find(':') == std::string::npos &&
      path[0] != '/' && path[0] != '\\') {
    std::string sep = (g_base_path.back() == '\\' || g_base_path.back() == '/') ? "" : "\\";
    path = g_base_path + sep + path;
  }
  u16 wpath[512] = {};
  size_t n = 0;
  for (; n < path.size() && n < 511u; ++n) wpath[n] = static_cast<u16>(static_cast<unsigned char>(path[n]));
  wpath[n] = 0;

  char resolved[1024] = {};
  const char* open_path = path.c_str();
  if (trt_vfs_resolve_utf16_rw(wpath, 0, resolved, sizeof(resolved)) == 0 && resolved[0]) {
    open_path = resolved;
  }
  FILE* f = fopen(open_path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long fsz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (fsz <= 0 || fsz > (128L << 20)) {
    fclose(f);
    return false;
  }
  out->resize(static_cast<size_t>(fsz));
  const size_t got = fread(out->data(), 1, out->size(), f);
  fclose(f);
  out->resize(got);
  return got > 0;
}

float compute_effective_volume_locked(u32 game_obj) {
  float gain = 1.0f;
  auto apply_rtpc = [&](const char* name) {
    auto it = g_rtpcs.find(wwise_fnv1(name));
    if (it == g_rtpcs.end()) return;
    const float v = it->second;
    if (v <= 0.0f && v >= -96.0f) {
      // Negative RTPC values represent dB attenuation (-96..0 dB)
      gain *= (v <= -95.0f) ? 0.0f : powf(10.0f, v / 20.0f);
    } else if (v > 1.0f && v <= 100.0f) {
      // Standard 0..100 slider scale
      gain *= (v / 100.0f);
    } else {
      gain *= std::clamp(v, 0.0f, 1.0f);
    }
  };
  apply_rtpc("MasterVolume");
  apply_rtpc("Volume");
  auto bit = g_bus_volumes.find(game_obj);
  if (bit != g_bus_volumes.end()) gain *= std::clamp(bit->second, 0.0f, 1.0f);
  auto sit = g_scaling.find(game_obj);
  if (sit != g_scaling.end()) gain *= std::clamp(sit->second, 0.0f, 1.0f);
  return std::clamp(gain, 0.0f, 1.0f);
}

u32 resolve_target_to_media_locked(const wwise_bank& bk, u32 target_id, int depth) {
  if (depth > 8) return 0;
  auto sit = bk.sound_to_media.find(target_id);
  if (sit != bk.sound_to_media.end()) return sit->second;
  if (bk.media.find(target_id) != bk.media.end()) return target_id;
  auto cit = bk.containers.find(target_id);
  if (cit != bk.containers.end() && !cit->second.empty()) {
    const auto& kids = cit->second;
    const u32 pick = (g_container_rr++) % static_cast<u32>(kids.size());
    for (size_t i = 0; i < kids.size(); ++i) {
      const u32 kid = kids[(pick + i) % kids.size()];
      const u32 mid = resolve_target_to_media_locked(bk, kid, depth + 1);
      if (mid != 0) return mid;
    }
  }
  return 0;
}

void queue_media_playback_locked(u32 media_id, u32 game_obj, u32 playing_id) {
  const std::vector<u8>* blob = nullptr;
  std::vector<u8> external_wem;
  for (const auto& kv : g_banks) {
    auto it = kv.second.media.find(media_id);
    if (it != kv.second.media.end() && !it->second.bytes.empty()) {
      blob = &it->second.bytes;
      break;
    }
  }
  if (!blob) {
    char wem_name[64];
    snprintf(wem_name, sizeof(wem_name), "%u.wem", media_id);
    if (read_file_vfs_or_host(wem_name, &external_wem) && !external_wem.empty()) {
      blob = &external_wem;
    }
  }
  if (!blob) return;

  trt_decoded_pcm dec{};
  if (trt_decode_audio_buffer(blob->data(), blob->size(), &dec) != 0 ||
      !dec.samples || dec.frames == 0) {
    return;
  }
  wwise_pending_voice v;
  v.voice_id = (0x57574953ull << 32) | static_cast<u64>(playing_id);
  v.game_obj = game_obj;
  v.media_id = media_id;
  v.volume = compute_effective_volume_locked(game_obj);
  v.rate = dec.rate ? dec.rate : 44100u;
  v.channels = dec.channels ? dec.channels : 2u;
  const size_t n_samps = static_cast<size_t>(dec.frames) * v.channels;
  v.pcm.assign(dec.samples, dec.samples + n_samps);
  free(dec.samples);
  g_pending_voices.push_back(std::move(v));
}

void trigger_event_locked(u32 event_id, u32 game_obj, u32 playing_id) {
  bool matched = false;
  for (const auto& kv : g_banks) {
    const auto& bk = kv.second;
    auto eit = bk.events.find(event_id);
    if (eit != bk.events.end()) {
      matched = true;
      for (u32 aid : eit->second) {
        auto ait = bk.actions.find(aid);
        if (ait == bk.actions.end()) continue;
        const auto& act = ait->second;
        if (act.type == 1u) {
          // Stop action
          g_pending_voices.erase(
              std::remove_if(g_pending_voices.begin(), g_pending_voices.end(),
                             [&](const wwise_pending_voice& v) {
                               return game_obj == 0 || v.game_obj == game_obj;
                             }),
              g_pending_voices.end());
        } else if (act.type == 4u) {
          // Play action: target_id -> Sound or Container (RanSeq/Switch/ActorMixer) -> media_id
          u32 media_id = resolve_target_to_media_locked(bk, act.target_id, 0);
          if (!media_id) media_id = act.target_id;
          queue_media_playback_locked(media_id, game_obj, playing_id);
        }
      }
    }
  }
  if (!matched) {
    // Direct container / sound ID / media ID fallback
    for (const auto& kv : g_banks) {
      const u32 mid = resolve_target_to_media_locked(kv.second, event_id, 0);
      if (mid != 0) {
        queue_media_playback_locked(mid, game_obj, playing_id);
        return;
      }
    }
  }
}

void flush_pending_voices_locked() {
  if (g_pending_voices.empty()) return;
  auto voices = std::move(g_pending_voices);
  g_pending_voices.clear();
  for (const auto& v : voices) {
    if (v.pcm.empty()) continue;
    const u32 bytes = static_cast<u32>(v.pcm.size() * sizeof(int16_t));
    trt_audio_submit_voice(v.voice_id, v.pcm.data(), bytes, v.rate, v.channels,
                           2u, 0u, v.volume);
    g_total_samples_submitted.fetch_add(v.pcm.size() / v.channels);
  }
}

// --- Event / bank callbacks ---
// AkCallbackType::AK_EndOfEvent. Only EndOfEvent is delivered: it is the
// one titles wait on to release per-event state, and the bridge knows when
// an event's voices have been submitted (RenderAudio flush). Marker/music
// sync callbacks have no HIRC timing source here and stay undelivered
// (named in the header comment), never faked.
constexpr u32 kAkEndOfEvent = 0x0001u;

void queue_event_callback_locked(u32 flags, void* cb, void* cookie,
                                 u32 playing_id, u32 event_id, u64 game_obj) {
  if (!cb || !(flags & kAkEndOfEvent)) return;
  g_event_callbacks.push_back({cb, cookie, playing_id, event_id, game_obj});
}

// Fire queued EndOfEvent callbacks. Runs guest code, so never under
// g_wwise_mu (a handler may PostEvent/RenderAudio re-entrantly).
void fire_event_callbacks() {
  std::vector<wwise_event_callback> cbs;
  {
    std::lock_guard<std::mutex> lk(g_wwise_mu);
    cbs.swap(g_event_callbacks);
  }
  for (const auto& c : cbs) {
    // AkEventCallbackInfo layout: {void* pCookie; AkGameObjectID
    // gameObjectID; AkPlayingID playingID; AkUniqueID eventID;}
    struct {
      void* pCookie;
      u64 gameObjectID;
      u32 playingID;
      u32 eventID;
    } info{c.cookie, c.game_obj, c.playing_id, c.event_id};
    trt_call_guest(c.cb, kAkEndOfEvent,
                   static_cast<u64>(reinterpret_cast<uintptr_t>(&info)), 0, 0);
  }
}

void se_cancel_event_callbacks(void* cookie, u64 game_obj, u32 playing_id,
                               int mode) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_event_callbacks.erase(
      std::remove_if(g_event_callbacks.begin(), g_event_callbacks.end(),
                     [&](const wwise_event_callback& c) {
                       return (mode == 1 && c.cookie == cookie) ||
                              (mode == 2 && c.game_obj == game_obj) ||
                              (mode == 3 && c.playing_id == playing_id);
                     }),
      g_event_callbacks.end());
}

// AkBankCallbackFunc: pre-2021 (bankID, memPtr, result, memPoolId, cookie),
// 2021+ drops memPoolId. The old form needs 5 guest args, one more than
// trt_call_guest delivers, so bank callbacks go through a direct
// TRT_GUEST_ABI function pointer (the bridge_steam pattern).
void fire_bank_callback(void* cb, bool old_style, u32 bank_id,
                        const void* mem_ptr, int result, void* cookie) {
  if (!cb) return;
  if (old_style) {
    auto fn = reinterpret_cast<void(TRT_GUEST_ABI*)(u32, const void*, int,
                                                    int, void*)>(cb);
    fn(bank_id, mem_ptr, result, 0, cookie);
  } else {
    auto fn = reinterpret_cast<void(TRT_GUEST_ABI*)(u32, const void*, int,
                                                    void*)>(cb);
    fn(bank_id, mem_ptr, result, cookie);
  }
}

u32 se_post_event(u32 event_id, u64 game_obj, u32 flags, void* cb,
                  void* cookie, u32 playing_hint) {
  const u32 pid = playing_hint ? playing_hint
                               : g_next_playing_id.fetch_add(1);
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  trigger_event_locked(event_id, fold_id(game_obj), pid);
  g_playing_event[pid] = event_id;
  queue_event_callback_locked(flags, cb, cookie, pid, event_id, game_obj);
  return pid;
}

// AkActionOnEventType: 0 Stop, 1 Pause, 2 Resume, 3 Break, 4 ReleaseEnvelope.
int se_execute_action(u32 event_id, int action, u64 game_obj,
                      u32 playing_id) {
  (void)event_id;
  if (action == 0 || action == 3) {
    std::lock_guard<std::mutex> lk(g_wwise_mu);
    const u64 vid = (0x57574953ull << 32) | static_cast<u64>(playing_id);
    g_pending_voices.erase(
        std::remove_if(g_pending_voices.begin(), g_pending_voices.end(),
                       [&](const wwise_pending_voice& v) {
                         if (playing_id) return v.voice_id == vid;
                         return game_obj == ~0ull ||
                                v.game_obj == fold_id(game_obj);
                       }),
        g_pending_voices.end());
    return AK_Success;
  }
  log_named("ExecuteActionOnEvent pause/resume accepted; voices not "
            "pausable (named)");
  return AK_Success;
}

int se_set_position(u64 game_obj, const void* pos) {
  if (!pos) return AK_Fail;
  std::array<float, 9> p;
  memcpy(p.data(), pos, sizeof(p));
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_positions[fold_id(game_obj)] = p;
  return AK_Success;
}

int se_get_position(u64 game_obj, void* pos) {
  if (!pos) return AK_Fail;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  auto it = g_positions.find(fold_id(game_obj));
  if (it == g_positions.end()) {
    memset(pos, 0, sizeof(std::array<float, 9>));
    return AK_Fail;
  }
  memcpy(pos, it->second.data(), sizeof(it->second));
  return AK_Success;
}

int se_set_multiple_positions(u64 game_obj, const void* positions, u32 count) {
  if (!positions || count == 0) return AK_Fail;
  return se_set_position(game_obj, positions);
}

int se_set_listeners(u64 emitter, const u64* listeners, u32 count) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  auto& v = g_listeners[fold_id(emitter)];
  v.clear();
  if (listeners) v.assign(listeners, listeners + count);
  return AK_Success;
}

int se_add_listener(u64 emitter, u64 listener, bool add) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  auto& v = g_listeners[fold_id(emitter)];
  if (add) {
    if (std::find(v.begin(), v.end(), listener) == v.end())
      v.push_back(listener);
  } else {
    v.erase(std::remove(v.begin(), v.end(), listener), v.end());
  }
  return AK_Success;
}

int se_set_listener_position(const void* pos, u32 index) {
  if (!pos) return AK_Fail;
  std::array<float, 9> p;
  memcpy(p.data(), pos, sizeof(p));
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_listener_positions[index] = p;
  return AK_Success;
}

int se_get_listener_position(void* pos, u32 index) {
  if (!pos) return AK_Fail;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  auto it = g_listener_positions.find(index);
  if (it == g_listener_positions.end()) {
    memset(pos, 0, sizeof(std::array<float, 9>));
    return AK_Fail;
  }
  memcpy(pos, it->second.data(), sizeof(it->second));
  return AK_Success;
}

int se_set_current_language(const void* lang_wide) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_current_language.clear();
  if (lang_wide) {
    const u16* w = static_cast<const u16*>(lang_wide);
    for (size_t i = 0; i < 128 && w[i]; ++i)
      g_current_language.push_back(
          w[i] < 128 ? static_cast<char>(w[i]) : '?');
  }
  return AK_Success;
}

// --- MemoryMgr allocation (pool id is bookkeeping only; real malloc) ---
void* mm_alloc(size_t size, u32 align) {
  if (size == 0) size = 1;
  if (align < sizeof(void*)) align = sizeof(void*);
  if (align & (align - 1)) return nullptr;
  void* base = malloc(size + align);
  if (!base) return nullptr;
  const uintptr_t raw = reinterpret_cast<uintptr_t>(base) + sizeof(void*);
  const uintptr_t aligned = (raw + align - 1) & ~static_cast<uintptr_t>(align - 1);
  void* p = reinterpret_cast<void*>(aligned);
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_mm_allocs[p] = {base, size};
  return p;
}

void mm_free(void* p) {
  if (!p) return;
  void* base = p;
  {
    std::lock_guard<std::mutex> lk(g_wwise_mu);
    auto it = g_mm_allocs.find(p);
    if (it != g_mm_allocs.end()) {
      base = it->second.base;
      g_mm_allocs.erase(it);
    }
  }
  free(base);
}

void* mm_realloc(void* p, size_t size) {
  if (!p) return mm_alloc(size, 1);
  if (size == 0) {
    mm_free(p);
    return nullptr;
  }
  size_t old_size = 0;
  {
    std::lock_guard<std::mutex> lk(g_wwise_mu);
    auto it = g_mm_allocs.find(p);
    if (it != g_mm_allocs.end()) old_size = it->second.size;
  }
  void* np = mm_alloc(size, 1);
  if (!np) return nullptr;
  memcpy(np, p, std::min(old_size, size));
  mm_free(p);
  return np;
}

int mm_dump_to_file(const void* path_wide) {
  if (!path_wide) return AK_Fail;
  char path[512] = {};
  const u16* w = static_cast<const u16*>(path_wide);
  size_t n = 0;
  for (; n < sizeof(path) - 1 && w[n]; ++n)
    path[n] = w[n] < 128 ? static_cast<char>(w[n]) : '?';
  if (n == 0) return AK_Fail;
  FILE* f = fopen(path, "w");
  if (!f) return AK_Fail;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  fprintf(f, "wwise MemoryMgr dump: %zu pools, %zu live allocations, "
             "%zu banks loaded\n",
          g_pools.size(), g_mm_allocs.size(), g_banks.size());
  fclose(f);
  return AK_Success;
}

}  // namespace

extern "C" {

// Memory Manager
int TRT_GUEST_ABI wwise_AK_MemoryMgr_Init(void* settings) { (void)settings; return AK_Success; }
void TRT_GUEST_ABI wwise_AK_MemoryMgr_Term(void) {}
void* TRT_GUEST_ABI wwise_AK_MemoryMgr_Malloc(u32 size) { return malloc(size ? size : 1); }
void TRT_GUEST_ABI wwise_AK_MemoryMgr_Free(void* p) { free(p); }

// Stream Manager
void* TRT_GUEST_ABI wwise_AK_StreamMgr_Create(void* settings) {
  (void)settings;
  static int dummy_stream_mgr = 1;
  return &dummy_stream_mgr;
}
void TRT_GUEST_ABI wwise_AK_StreamMgr_SetCurrentLanguage(const void* lang) { (void)lang; }
int TRT_GUEST_ABI wwise_AK_StreamMgr_SetBasePath(const char* path) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_base_path = path ? path : "";
  return AK_Success;
}

// Sound Engine Lifecycle
int TRT_GUEST_ABI wwise_AK_SoundEngine_Init(void* settings, void* platform) {
  (void)settings; (void)platform;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_wwise_init.store(true);
  log_wwise_summary("audio initialized", static_cast<u32>(g_banks.size()),
                    g_total_samples_submitted.load());
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_Term(void) {
  {
    std::lock_guard<std::mutex> lk(g_wwise_mu);
    flush_pending_voices_locked();
    log_wwise_summary("audio terminated", static_cast<u32>(g_banks.size()),
                      g_total_samples_submitted.load());
    g_wwise_init.store(false);
    g_banks.clear();
    g_game_objs.clear();
    g_pending_voices.clear();
    g_playing_event.clear();
    g_positions.clear();
    g_listener_positions.clear();
    g_listeners.clear();
    g_default_listeners.clear();
  }
  // Deliver EndOfEvent for anything still queued before the title tears
  // down its callback state.
  fire_event_callbacks();
  return AK_Success;
}
u32 TRT_GUEST_ABI wwise_AK_SoundEngine_IsInitialized(void) {
  return g_wwise_init.load() ? 1u : 0u;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_RenderAudio(int allow_sync) {
  (void)allow_sync;
  {
    std::lock_guard<std::mutex> lk(g_wwise_mu);
    flush_pending_voices_locked();
  }
  g_buffer_tick.fetch_add(1);
  fire_event_callbacks();
  return AK_Success;
}
void TRT_GUEST_ABI wwise_AK_SoundEngine_GetDefaultInitSettings(void* s) {
  if (s) memset(s, 0, 64);
}
void TRT_GUEST_ABI wwise_AK_SoundEngine_GetDefaultPlatformInitSettings(void* s) {
  if (s) memset(s, 0, 64);
}

// Game Objects
int TRT_GUEST_ABI wwise_AK_SoundEngine_RegisterGameObj(u32 id, const char* name) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_game_objs[id] = name ? name : "";
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_UnregisterGameObj(u32 id) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_game_objs.erase(id);
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_UnregisterAllGameObj(void) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_game_objs.clear();
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetPosition(u32 id, const void* pos) {
  return se_set_position(fold_id(id), pos);
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetDefaultListeners(const u32* ids, u32 count) {
  (void)ids; (void)count; return AK_Success;
}

// Banks
int TRT_GUEST_ABI wwise_AK_SoundEngine_LoadBank(const char* name, u32* out_bank_id) {
  if (!name || !name[0]) return AK_Fail;
  std::vector<u8> raw;
  wwise_bank bk;
  bk.name = name;
  bk.bank_id = wwise_fnv1(name);
  if (!bk.bank_id) bk.bank_id = g_next_bank_id.fetch_add(1);

  std::lock_guard<std::mutex> lk(g_wwise_mu);
  if (read_file_vfs_or_host(name, &raw) && !raw.empty()) {
    parse_wwise_bank(raw.data(), raw.size(), &bk);
  }
  const u32 bid = bk.bank_id;
  g_banks[bid] = std::move(bk);
  if (out_bank_id) *out_bank_id = bid;
  log_wwise_summary("bank loaded", static_cast<u32>(g_banks.size()),
                    g_total_samples_submitted.load());
  return AK_Success;
}

int TRT_GUEST_ABI wwise_AK_SoundEngine_LoadBankMemoryView(const void* buf, u32 size, u32* out_bank_id) {
  if (!buf || size < 16u) return AK_Fail;
  wwise_bank bk;
  bk.name = "(memory)";
  bk.bank_id = g_next_bank_id.fetch_add(1);
  if (!parse_wwise_bank(static_cast<const u8*>(buf), size, &bk)) return AK_Fail;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  const u32 bid = bk.bank_id;
  g_banks[bid] = std::move(bk);
  if (out_bank_id) *out_bank_id = bid;
  log_wwise_summary("memory bank loaded", static_cast<u32>(g_banks.size()),
                    g_total_samples_submitted.load());
  return AK_Success;
}

int TRT_GUEST_ABI wwise_AK_SoundEngine_LoadBankID(u32 bank_id) {
  char fn[64];
  snprintf(fn, sizeof(fn), "%u.bnk", bank_id);
  u32 out_id = bank_id;
  std::vector<u8> raw;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  wwise_bank bk;
  bk.bank_id = bank_id;
  bk.name = fn;
  if (read_file_vfs_or_host(fn, &raw) && !raw.empty()) {
    parse_wwise_bank(raw.data(), raw.size(), &bk);
  }
  g_banks[out_id] = std::move(bk);
  return AK_Success;
}

int TRT_GUEST_ABI wwise_AK_SoundEngine_UnloadBank(const char* name, const void* mem) {
  (void)mem;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  if (!name) return AK_Success;
  const u32 bid = wwise_fnv1(name);
  g_banks.erase(bid);
  for (auto it = g_banks.begin(); it != g_banks.end(); ++it) {
    if (it->second.name == name) {
      g_banks.erase(it);
      break;
    }
  }
  return AK_Success;
}

int TRT_GUEST_ABI wwise_AK_SoundEngine_UnloadBankID(u32 bank_id, const void* mem) {
  (void)mem;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_banks.erase(bank_id);
  return AK_Success;
}

int TRT_GUEST_ABI wwise_AK_SoundEngine_ClearBanks(void) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_banks.clear();
  return AK_Success;
}

// Events & Playback
u32 TRT_GUEST_ABI wwise_AK_SoundEngine_PostEvent(const char* event_name, u32 game_obj,
                                                 u32 flags, void* cb, void* cookie) {
  return se_post_event(event_name ? wwise_fnv1(event_name) : 0, game_obj,
                       flags, cb, cookie, 0);
}

u32 TRT_GUEST_ABI wwise_AK_SoundEngine_PostEventID(u32 event_id, u32 game_obj,
                                                   u32 flags, void* cb, void* cookie) {
  return se_post_event(event_id, game_obj, flags, cb, cookie, 0);
}

void TRT_GUEST_ABI wwise_AK_SoundEngine_StopAll(u32 game_obj) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  if (game_obj == 0 || game_obj == 0xFFFFFFFFu) {
    g_pending_voices.clear();
  } else {
    g_pending_voices.erase(
        std::remove_if(g_pending_voices.begin(), g_pending_voices.end(),
                       [&](const wwise_pending_voice& v) { return v.game_obj == game_obj; }),
        g_pending_voices.end());
  }
}

void TRT_GUEST_ABI wwise_AK_SoundEngine_StopPlayingID(u32 playing_id, int fade_ms, int curve) {
  (void)fade_ms; (void)curve;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  const u64 vid = (0x57574953ull << 32) | static_cast<u64>(playing_id);
  g_pending_voices.erase(
      std::remove_if(g_pending_voices.begin(), g_pending_voices.end(),
                     [&](const wwise_pending_voice& v) { return v.voice_id == vid; }),
      g_pending_voices.end());
}

// The managed Unity binding's StopAll import reads an AKRESULT return. The
// legacy C entry point above is void (matching the old bridge contract), so
// give CSharp_StopAll its own AKRESULT-returning wrapper instead of aliasing
// it to a function whose return register the caller would read as garbage.
int TRT_GUEST_ABI wwise_CSharp_StopAll(u32 game_obj) {
  wwise_AK_SoundEngine_StopAll(game_obj);
  return AK_Success;
}

// RTPCs, States, Switches
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetRTPCValue(const char* name, float val, u32 game_obj, int dur, int curve) {
  (void)game_obj; (void)dur; (void)curve;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  if (name) g_rtpcs[wwise_fnv1(name)] = val;
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetRTPCValueID(u32 id, float val, u32 game_obj, int dur, int curve) {
  (void)game_obj; (void)dur; (void)curve;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_rtpcs[id] = val;
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetState(const char* group, const char* state) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  if (group && state) g_states[wwise_fnv1(group)] = wwise_fnv1(state);
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetStateID(u32 group, u32 state) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_states[group] = state;
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetSwitch(const char* group, const char* state, u32 game_obj) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  if (group && state) {
    g_switches[(static_cast<u64>(game_obj) << 32) | wwise_fnv1(group)] = wwise_fnv1(state);
  }
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetSwitchID(u32 group, u32 state, u32 game_obj) {
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_switches[(static_cast<u64>(game_obj) << 32) | group] = state;
  return AK_Success;
}
int TRT_GUEST_ABI wwise_AK_SoundEngine_SetGameObjectOutputBusVolume(u32 emitter, u32 listener, float val) {
  (void)listener;
  std::lock_guard<std::mutex> lk(g_wwise_mu);
  g_bus_volumes[emitter] = std::clamp(val, 0.0f, 1.0f);
  return AK_Success;
}

// Music Engine
int TRT_GUEST_ABI wwise_AK_MusicEngine_Init(void* settings) { (void)settings; return AK_Success; }
void TRT_GUEST_ABI wwise_AK_MusicEngine_Term(void) {}
void TRT_GUEST_ABI wwise_AK_MusicEngine_GetDefaultInitSettings(void* s) { if (s) memset(s, 0, 32); }

// Hashing
u32 TRT_GUEST_ABI wwise_AK_SoundEngine_GetIDFromString(const char* str) {
  return wwise_fnv1(str);
}

// Diagnostics
u64 wwise_get_total_samples_submitted(void) {
  return g_total_samples_submitted.load();
}


// --- Async bank helpers: load/unload synchronously, then complete the
// bank callback before returning (see header comment). ---
static int se_load_bank_name(const char* name, void* cb, bool old_style,
                             void* cookie, u32* out_bank_id) {
  u32 bid = 0;
  const int r = wwise_AK_SoundEngine_LoadBank(name, &bid);
  if (out_bank_id) *out_bank_id = bid;
  fire_bank_callback(cb, old_style, bid, nullptr, r, cookie);
  return r;
}

static int se_load_bank_id(u32 bank_id, void* cb, bool old_style,
                           void* cookie) {
  const int r = wwise_AK_SoundEngine_LoadBankID(bank_id);
  fire_bank_callback(cb, old_style, bank_id, nullptr, r, cookie);
  return r;
}

static int se_load_bank_mem(const void* buf, u32 size, void* cb,
                            bool old_style, void* cookie, u32* out_bank_id,
                            int* out_bank_type) {
  u32 bid = 0;
  const int r = wwise_AK_SoundEngine_LoadBankMemoryView(buf, size, &bid);
  if (out_bank_id) *out_bank_id = bid;
  if (out_bank_type) *out_bank_type = 0;
  fire_bank_callback(cb, old_style, bid, buf, r, cookie);
  return r;
}

static int se_unload_bank_name(const char* name, const void* mem, void* cb,
                               bool old_style, void* cookie) {
  const u32 bid = name ? wwise_fnv1(name) : 0;
  const int r = wwise_AK_SoundEngine_UnloadBank(name, mem);
  fire_bank_callback(cb, old_style, bid, mem, r, cookie);
  return r;
}

static int se_unload_bank_id(u32 bank_id, const void* mem, void* cb,
                             bool old_style, void* cookie) {
  const int r = wwise_AK_SoundEngine_UnloadBankID(bank_id, mem);
  fire_bank_callback(cb, old_style, bank_id, mem, r, cookie);
  return r;
}

// PreparationType: 0 Load, 1 Unload, 2 LoadAndDecode.
static int se_prepare_bank_name(int prep, const char* name, void* cb,
                                bool old_style, void* cookie) {
  if (prep == 1) return se_unload_bank_name(name, nullptr, cb, old_style, cookie);
  u32 bid = 0;
  return se_load_bank_name(name, cb, old_style, cookie, &bid);
}

static int se_prepare_bank_id(int prep, u32 bank_id, void* cb, bool old_style,
                              void* cookie) {
  if (prep == 1) return se_unload_bank_id(bank_id, nullptr, cb, old_style, cookie);
  return se_load_bank_id(bank_id, cb, old_style, cookie);
}

// ===========================================================================
// C++ API surface: MSVC-mangled AK::SoundEngine::* / AK::MemoryMgr::* /
// AK::StreamMgr::* / AK::MusicEngine::* (see header comment). Wrappers take
// the exact guest arity of the mangled name they serve; enum/struct params
// arrive as int/void* slots. Generated from SDK declarations and
// demangle-verified; wrong-arity or unverified names stay absent.
// ===========================================================================

// AK::IAkStreamMgr::Get() -> IAkStreamMgr *
void* TRT_GUEST_ABI wwisecpp_IAkStreamMgr_Get_0() { return wwise_AK_StreamMgr_Create(nullptr); }
// AK::SoundEngine::IsInitialized() -> bool
bool TRT_GUEST_ABI wwisecpp_SE_IsInitialized_0() { return wwise_AK_SoundEngine_IsInitialized() != 0; }
// AK::SoundEngine::Init(AkInitSettings *, AkPlatformInitSettings *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_Init_0(void* a0, void* a1) { return wwise_AK_SoundEngine_Init(a0, a1); }
// AK::SoundEngine::Init(const AkInitSettings *, const AkPlatformInitSettings *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_Init_1(const void* a0, const void* a1) { return wwise_AK_SoundEngine_Init(const_cast<void*>(a0), const_cast<void*>(a1)); }
// AK::SoundEngine::GetDefaultInitSettings(AkInitSettings &) -> void
void TRT_GUEST_ABI wwisecpp_SE_GetDefaultInitSettings_0(void* a0) { wwise_AK_SoundEngine_GetDefaultInitSettings(a0); }
// AK::SoundEngine::GetDefaultPlatformInitSettings(AkPlatformInitSettings &) -> void
void TRT_GUEST_ABI wwisecpp_SE_GetDefaultPlatformInitSettings_0(void* a0) { wwise_AK_SoundEngine_GetDefaultPlatformInitSettings(a0); }
// AK::SoundEngine::Term() -> void
void TRT_GUEST_ABI wwisecpp_SE_Term_0() { wwise_AK_SoundEngine_Term(); }
// AK::SoundEngine::RenderAudio(bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_RenderAudio_0(bool a0) { return wwise_AK_SoundEngine_RenderAudio(a0 ? 1 : 0); }
// AK::SoundEngine::GetIDFromString(const char *) -> unsigned int
u32 TRT_GUEST_ABI wwisecpp_SE_GetIDFromString_0(const char* a0) { return wwise_AK_SoundEngine_GetIDFromString(a0); }
// AK::SoundEngine::GetBankIDFromString(const char *) -> unsigned int
u32 TRT_GUEST_ABI wwisecpp_SE_GetBankIDFromString_0(const char* a0) { return wwise_AK_SoundEngine_GetIDFromString(a0); }
// AK::SoundEngine::RegisterGameObj(AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_RegisterGameObj_0(u64 a0) { return wwise_AK_SoundEngine_RegisterGameObj(fold_id(a0), nullptr); }
// AK::SoundEngine::RegisterGameObj(AkGameObjectID, const char *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_RegisterGameObj_1(u64 a0, const char* a1) { return wwise_AK_SoundEngine_RegisterGameObj(fold_id(a0), a1); }
// AK::SoundEngine::UnregisterGameObj(AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnregisterGameObj_0(u64 a0) { return wwise_AK_SoundEngine_UnregisterGameObj(fold_id(a0)); }
// AK::SoundEngine::UnregisterAllGameObj() -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnregisterAllGameObj_0() { return wwise_AK_SoundEngine_UnregisterAllGameObj(); }
// AK::SoundEngine::SetPosition(AkGameObjectID, const AkSoundPosition &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetPosition_0(u64 a0, const void* a1) { return se_set_position(a0, a1); }
// AK::SoundEngine::SetPosition(AkGameObjectID, const AkSoundPosition &, AkSetPositionFlags) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetPosition_1(u64 a0, const void* a1, int a2) { (void)a2; return se_set_position(a0, a1); }
// AK::SoundEngine::SetMultiplePositions(AkGameObjectID, const AkSoundPosition *, unsigned short, MultiPositionType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMultiplePositions_0(u64 a0, const void* a1, unsigned short a2, int a3) { (void)a3; return se_set_multiple_positions(a0, a1, a2); }
// AK::SoundEngine::SetMultiplePositions(AkGameObjectID, const AkSoundPosition *, unsigned short, MultiPositionType, AkSetPositionFlags) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMultiplePositions_1(u64 a0, const void* a1, unsigned short a2, int a3, int a4) { (void)a3; (void)a4; return se_set_multiple_positions(a0, a1, a2); }
// AK::SoundEngine::SetMultiplePositions(AkGameObjectID, const AkChannelEmitter *, unsigned short, MultiPositionType, AkSetPositionFlags) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMultiplePositions_2(u64 a0, const void* a1, unsigned short a2, int a3, int a4) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; log_named("SetMultiplePositions(ChannelEmitter) accepted; emitter array not stored (named)"); return AK_Success; }
// AK::SoundEngine::SetScalingFactor(AkGameObjectID, float) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetScalingFactor_0(u64 a0, float a1) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_scaling[fold_id(a0)] = a1; return AK_Success; }
// AK::SoundEngine::SetDistanceProbe(AkGameObjectID, AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetDistanceProbe_0(u64 a0, u64 a1) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_distance_probe[fold_id(a0)] = a1; return AK_Success; }
// AK::SoundEngine::SetListeners(AkGameObjectID, const AkGameObjectID *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetListeners_0(u64 a0, const u64* a1, u32 a2) { return se_set_listeners(a0, a1, a2); }
// AK::SoundEngine::AddListener(AkGameObjectID, AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_AddListener_0(u64 a0, u64 a1) { return se_add_listener(a0, a1, true); }
// AK::SoundEngine::RemoveListener(AkGameObjectID, AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_RemoveListener_0(u64 a0, u64 a1) { return se_add_listener(a0, a1, false); }
// AK::SoundEngine::SetDefaultListeners(const AkGameObjectID *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetDefaultListeners_0(const u64* a0, u32 a1) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_default_listeners.clear(); if (a0) g_default_listeners.assign(a0, a0 + a1); return AK_Success; }
// AK::SoundEngine::AddDefaultListener(AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_AddDefaultListener_0(u64 a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); if (std::find(g_default_listeners.begin(), g_default_listeners.end(), a0) == g_default_listeners.end()) g_default_listeners.push_back(a0); return AK_Success; }
// AK::SoundEngine::RemoveDefaultListener(AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_RemoveDefaultListener_0(u64 a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_default_listeners.erase(std::remove(g_default_listeners.begin(), g_default_listeners.end(), a0), g_default_listeners.end()); return AK_Success; }
// AK::SoundEngine::ResetListenersToDefault(AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_ResetListenersToDefault_0(u64 a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_listeners.erase(fold_id(a0)); return AK_Success; }
// AK::SoundEngine::SetListenerPosition(const AkListenerPosition &, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetListenerPosition_0(const void* a0, u32 a1) { return se_set_listener_position(a0, a1); }
// AK::SoundEngine::GetListenerPosition(AkListenerPosition &, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetListenerPosition_0(void* a0, u32 a1) { return se_get_listener_position(a0, a1); }
// AK::SoundEngine::SetListenerScalingFactor(unsigned int, float) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetListenerScalingFactor_0(u32 a0, float a1) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_listener_scaling[a0] = a1; return AK_Success; }
// AK::SoundEngine::SetRTPCValue(unsigned int, float, AkGameObjectID, AkTimeMs, AkCurveInterpolation, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetRTPCValue_0(u32 a0, float a1, u64 a2, int a3, int a4, bool a5) { (void)a5; return wwise_AK_SoundEngine_SetRTPCValueID(a0, a1, fold_id(a2), a3, a4); }
// AK::SoundEngine::SetRTPCValue(const char *, float, AkGameObjectID, AkTimeMs, AkCurveInterpolation, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetRTPCValue_1(const char* a0, float a1, u64 a2, int a3, int a4, bool a5) { (void)a5; return wwise_AK_SoundEngine_SetRTPCValue(a0, a1, fold_id(a2), a3, a4); }
// AK::SoundEngine::SetRTPCValue(unsigned int, float, AkGameObjectID, AkTimeMs, AkCurveInterpolation) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetRTPCValue_2(u32 a0, float a1, u64 a2, int a3, int a4) { return wwise_AK_SoundEngine_SetRTPCValueID(a0, a1, fold_id(a2), a3, a4); }
// AK::SoundEngine::SetRTPCValue(const char *, float, AkGameObjectID, AkTimeMs, AkCurveInterpolation) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetRTPCValue_3(const char* a0, float a1, u64 a2, int a3, int a4) { return wwise_AK_SoundEngine_SetRTPCValue(a0, a1, fold_id(a2), a3, a4); }
// AK::SoundEngine::SetRTPCValueByPlayingID(unsigned int, float, AkPlayingID, AkTimeMs, AkCurveInterpolation, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetRTPCValueByPlayingID_0(u32 a0, float a1, u32 a2, int a3, int a4, bool a5) { (void)a2; (void)a3; (void)a4; (void)a5; std::lock_guard<std::mutex> lk(g_wwise_mu); g_rtpcs[a0] = a1; return AK_Success; }
// AK::SoundEngine::SetRTPCValueByPlayingID(const char *, float, AkPlayingID, AkTimeMs, AkCurveInterpolation, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetRTPCValueByPlayingID_1(const char* a0, float a1, u32 a2, int a3, int a4, bool a5) { (void)a2; (void)a3; (void)a4; (void)a5; if (!a0) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); g_rtpcs[wwise_fnv1(a0)] = a1; return AK_Success; }
// AK::SoundEngine::ResetRTPCValue(unsigned int, AkGameObjectID, AkTimeMs, AkCurveInterpolation, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_ResetRTPCValue_0(u32 a0, u64 a1, int a2, int a3, bool a4) { (void)a1; (void)a2; (void)a3; (void)a4; std::lock_guard<std::mutex> lk(g_wwise_mu); g_rtpcs.erase(a0); return AK_Success; }
// AK::SoundEngine::ResetRTPCValue(const char *, AkGameObjectID, AkTimeMs, AkCurveInterpolation, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_ResetRTPCValue_1(const char* a0, u64 a1, int a2, int a3, bool a4) { (void)a1; (void)a2; (void)a3; (void)a4; if (!a0) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); g_rtpcs.erase(wwise_fnv1(a0)); return AK_Success; }
// AK::SoundEngine::SetSwitch(unsigned int, unsigned int, AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetSwitch_0(u32 a0, u32 a1, u64 a2) { return wwise_AK_SoundEngine_SetSwitchID(a0, a1, fold_id(a2)); }
// AK::SoundEngine::SetSwitch(const char *, const char *, AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetSwitch_1(const char* a0, const char* a1, u64 a2) { return wwise_AK_SoundEngine_SetSwitch(a0, a1, fold_id(a2)); }
// AK::SoundEngine::PostTrigger(unsigned int, AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PostTrigger_0(u32 a0, u64 a1) { (void)a0; (void)a1; log_named("PostTrigger accepted; trigger actions not in HIRC graph (named)"); return AK_Success; }
// AK::SoundEngine::PostTrigger(const char *, AkGameObjectID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PostTrigger_1(const char* a0, u64 a1) { (void)a0; (void)a1; log_named("PostTrigger accepted; trigger actions not in HIRC graph (named)"); return AK_Success; }
// AK::SoundEngine::SetState(unsigned int, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetState_0(u32 a0, u32 a1) { return wwise_AK_SoundEngine_SetStateID(a0, a1); }
// AK::SoundEngine::SetState(const char *, const char *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetState_1(const char* a0, const char* a1) { return wwise_AK_SoundEngine_SetState(a0, a1); }
// AK::SoundEngine::SetGameObjectAuxSendValues(AkGameObjectID, AkAuxSendValue *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetGameObjectAuxSendValues_0(u64 a0, void* a1, u32 a2) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_aux_send_count[fold_id(a0)] = a1 ? a2 : 0; return AK_Success; }
// AK::SoundEngine::SetGameObjectOutputBusVolume(AkGameObjectID, AkGameObjectID, float) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetGameObjectOutputBusVolume_0(u64 a0, u64 a1, float a2) { return wwise_AK_SoundEngine_SetGameObjectOutputBusVolume(fold_id(a0), fold_id(a1), a2); }
// AK::SoundEngine::SetActorMixerEffect(AkUniqueID, unsigned int, AkUniqueID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetActorMixerEffect_0(u32 a0, u32 a1, u32 a2) { (void)a0; (void)a1; (void)a2; log_named("SetActorMixerEffect accepted; effect/mixer not applied (named)"); return AK_Success; }
// AK::SoundEngine::SetBusEffect(AkUniqueID, unsigned int, AkUniqueID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetBusEffect_0(u32 a0, u32 a1, u32 a2) { (void)a0; (void)a1; (void)a2; log_named("SetBusEffect accepted; effect/mixer not applied (named)"); return AK_Success; }
// AK::SoundEngine::SetBusEffect(const char *, unsigned int, AkUniqueID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetBusEffect_1(const char* a0, u32 a1, u32 a2) { (void)a0; (void)a1; (void)a2; log_named("SetBusEffect accepted; effect/mixer not applied (named)"); return AK_Success; }
// AK::SoundEngine::SetMixer(AkUniqueID, AkUniqueID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMixer_0(u32 a0, u32 a1) { (void)a0; (void)a1; log_named("SetMixer accepted; effect/mixer not applied (named)"); return AK_Success; }
// AK::SoundEngine::SetMixer(const char *, AkUniqueID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMixer_1(const char* a0, u32 a1) { (void)a0; (void)a1; log_named("SetMixer accepted; effect/mixer not applied (named)"); return AK_Success; }
// AK::SoundEngine::SetObjectObstructionAndOcclusion(AkGameObjectID, AkGameObjectID, float, float) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetObjectObstructionAndOcclusion_0(u64 a0, u64 a1, float a2, float a3) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_obstruction[(static_cast<u64>(fold_id(a0)) << 32) | fold_id(a1)] = {a2, a3}; return AK_Success; }
// AK::SoundEngine::SetObjectObstructionAndOcclusion(AkGameObjectID, unsigned int, float, float) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetObjectObstructionAndOcclusion_1(u64 a0, u32 a1, float a2, float a3) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_obstruction[(static_cast<u64>(fold_id(a0)) << 32) | a1] = {a2, a3}; return AK_Success; }
// AK::SoundEngine::SetMultipleObstructionAndOcclusion(AkGameObjectID, AkGameObjectID, AkObstructionOcclusionValues *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMultipleObstructionAndOcclusion_0(u64 a0, u64 a1, void* a2, u32 a3) { (void)a2; std::lock_guard<std::mutex> lk(g_wwise_mu); g_obstruction_count[(static_cast<u64>(fold_id(a0)) << 32) | fold_id(a1)] = a3; return AK_Success; }
// AK::SoundEngine::GetSampleRate() -> unsigned int
u32 TRT_GUEST_ABI wwisecpp_SE_GetSampleRate_0() { return 44100; }
// AK::SoundEngine::SetVolumeThreshold(float) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetVolumeThreshold_0(float a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_volume_threshold = a0; return AK_Success; }
// AK::SoundEngine::SetMaxNumVoicesLimit(unsigned short) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMaxNumVoicesLimit_0(unsigned short a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_max_voices = a0; return AK_Success; }
// AK::SoundEngine::SetPanningRule(AkPanningRule, AkOutputDeviceID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetPanningRule_0(int a0, u64 a1) { (void)a1; std::lock_guard<std::mutex> lk(g_wwise_mu); g_panning_rule = a0; return AK_Success; }
// AK::SoundEngine::SetPanningRule(AkPanningRule, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetPanningRule_1(int a0, u32 a1) { (void)a1; std::lock_guard<std::mutex> lk(g_wwise_mu); g_panning_rule = a0; return AK_Success; }
// AK::SoundEngine::GetPanningRule(AkPanningRule &, AkOutputDeviceID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetPanningRule_0(int* a0, u64 a1) { (void)a1; if (!a0) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); *a0 = g_panning_rule; return AK_Success; }
// AK::SoundEngine::GetPanningRule(AkPanningRule &, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetPanningRule_1(int* a0, u32 a1) { (void)a1; if (!a0) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); *a0 = g_panning_rule; return AK_Success; }
// AK::SoundEngine::SetSpeakerAngles(const float *, unsigned int, float, AkOutputDeviceID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetSpeakerAngles_0(const float* a0, u32 a1, float a2, u64 a3) { (void)a3; std::lock_guard<std::mutex> lk(g_wwise_mu); g_speaker_angles.clear(); if (a0) g_speaker_angles.assign(a0, a0 + a1); g_height_angle = a2; return AK_Success; }
// AK::SoundEngine::GetSpeakerAngles(float *, unsigned int &, float &, AkOutputDeviceID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetSpeakerAngles_0(float* a0, u32* a1, float* a2, u64 a3) { (void)a3; if (!a1 || !a2) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); const u32 n = std::min<u32>(*a1, static_cast<u32>(g_speaker_angles.size())); if (a0) for (u32 i = 0; i < n; ++i) a0[i] = g_speaker_angles[i]; *a1 = static_cast<u32>(g_speaker_angles.size()); *a2 = g_height_angle; return AK_Success; }
// AK::SoundEngine::Suspend(bool, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_Suspend_0(bool a0, bool a1) { (void)a0; (void)a1; std::lock_guard<std::mutex> lk(g_wwise_mu); g_suspended = true; log_named("Suspend accepted; voices keep flushing on RenderAudio (named)"); return AK_Success; }
// AK::SoundEngine::WakeupFromSuspend(unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_WakeupFromSuspend_0(u32 a0) { (void)a0; std::lock_guard<std::mutex> lk(g_wwise_mu); g_suspended = false; return AK_Success; }
// AK::SoundEngine::WakeupFromSuspend() -> void
void TRT_GUEST_ABI wwisecpp_SE_WakeupFromSuspend_1() { std::lock_guard<std::mutex> lk(g_wwise_mu); g_suspended = false; }
// AK::SoundEngine::GetBufferTick() -> unsigned int
u32 TRT_GUEST_ABI wwisecpp_SE_GetBufferTick_0() { return g_buffer_tick.load(); }
// AK::SoundEngine::GetSampleTick() -> unsigned long long
u64 TRT_GUEST_ABI wwisecpp_SE_GetSampleTick_0() { return g_total_samples_submitted.load(); }
// AK::SoundEngine::PostEvent(AkUniqueID, AkGameObjectID, unsigned int, AkCallbackFunc, void *, unsigned int, AkExternalSourceInfo *, AkPlayingID) -> AkPlayingID
u32 TRT_GUEST_ABI wwisecpp_SE_PostEvent_0(u32 a0, u64 a1, u32 a2, void* a3, void* a4, u32 a5, void* a6, u32 a7) { (void)a5; (void)a6; return se_post_event(a0, a1, a2, a3, a4, a7); }
// AK::SoundEngine::PostEvent(const char *, AkGameObjectID, unsigned int, AkCallbackFunc, void *, unsigned int, AkExternalSourceInfo *, AkPlayingID) -> AkPlayingID
u32 TRT_GUEST_ABI wwisecpp_SE_PostEvent_1(const char* a0, u64 a1, u32 a2, void* a3, void* a4, u32 a5, void* a6, u32 a7) { (void)a5; (void)a6; return se_post_event(a0 ? wwise_fnv1(a0) : 0, a1, a2, a3, a4, a7); }
// AK::SoundEngine::ExecuteActionOnEvent(AkUniqueID, AkActionOnEventType, AkGameObjectID, AkTimeMs, AkCurveInterpolation, AkPlayingID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_ExecuteActionOnEvent_0(u32 a0, int a1, u64 a2, int a3, int a4, u32 a5) { (void)a3; (void)a4; return se_execute_action(a0, a1, a2, a5); }
// AK::SoundEngine::ExecuteActionOnEvent(const char *, AkActionOnEventType, AkGameObjectID, AkTimeMs, AkCurveInterpolation, AkPlayingID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_ExecuteActionOnEvent_1(const char* a0, int a1, u64 a2, int a3, int a4, u32 a5) { (void)a3; (void)a4; return se_execute_action(a0 ? wwise_fnv1(a0) : 0, a1, a2, a5); }
// AK::SoundEngine::PostMIDIOnEvent(AkUniqueID, AkGameObjectID, AkMIDIPost *, unsigned short, bool, unsigned int, AkCallbackFunc, void *, AkPlayingID) -> AkPlayingID
u32 TRT_GUEST_ABI wwisecpp_SE_PostMIDIOnEvent_0(u32 a0, u64 a1, void* a2, unsigned short a3, bool a4, u32 a5, void* a6, void* a7, u32 a8) { (void)a2; (void)a3; (void)a4; log_named("PostMIDIOnEvent: event posted, MIDI posts not applied (named)"); return se_post_event(a0, a1, a5, a6, a7, a8); }
// AK::SoundEngine::StopMIDIOnEvent(AkUniqueID, AkGameObjectID, AkPlayingID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_StopMIDIOnEvent_0(u32 a0, u64 a1, u32 a2) { (void)a0; if (a2) wwise_AK_SoundEngine_StopPlayingID(a2, 0, 0); else wwise_AK_SoundEngine_StopAll(fold_id(a1)); return AK_Success; }
// AK::SoundEngine::UnpinEventInStreamCache(AkUniqueID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnpinEventInStreamCache_0(u32 a0) { (void)a0; return AK_Success; }
// AK::SoundEngine::UnpinEventInStreamCache(const char *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnpinEventInStreamCache_1(const char* a0) { (void)a0; return AK_Success; }
// AK::SoundEngine::GetBufferStatusForPinnedEvent(AkUniqueID, float &, bool &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetBufferStatusForPinnedEvent_0(u32 a0, float* a1, bool* a2) { (void)a0; if (!a1 || !a2) return AK_Fail; *a1 = 1.0f; *a2 = false; return AK_Success; }
// AK::SoundEngine::GetBufferStatusForPinnedEvent(const char *, float &, bool &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetBufferStatusForPinnedEvent_1(const char* a0, float* a1, bool* a2) { (void)a0; if (!a1 || !a2) return AK_Fail; *a1 = 1.0f; *a2 = false; return AK_Success; }
// AK::SoundEngine::SeekOnEvent(AkUniqueID, AkGameObjectID, AkTimeMs, bool, AkPlayingID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SeekOnEvent_0(u32 a0, u64 a1, int a2, bool a3, u32 a4) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; log_named("SeekOnEvent not supported; pending voices are not seekable (named)"); return AK_Fail; }
// AK::SoundEngine::SeekOnEvent(const char *, AkGameObjectID, AkTimeMs, bool, AkPlayingID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SeekOnEvent_1(const char* a0, u64 a1, int a2, bool a3, u32 a4) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; log_named("SeekOnEvent not supported; pending voices are not seekable (named)"); return AK_Fail; }
// AK::SoundEngine::SeekOnEvent(AkUniqueID, AkGameObjectID, float, bool, AkPlayingID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SeekOnEvent_2(u32 a0, u64 a1, float a2, bool a3, u32 a4) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; log_named("SeekOnEvent not supported; pending voices are not seekable (named)"); return AK_Fail; }
// AK::SoundEngine::SeekOnEvent(const char *, AkGameObjectID, float, bool, AkPlayingID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SeekOnEvent_3(const char* a0, u64 a1, float a2, bool a3, u32 a4) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; log_named("SeekOnEvent not supported; pending voices are not seekable (named)"); return AK_Fail; }
// AK::SoundEngine::CancelEventCallbackCookie(void *) -> void
void TRT_GUEST_ABI wwisecpp_SE_CancelEventCallbackCookie_0(void* a0) { se_cancel_event_callbacks(a0, 0, 0, 1); }
// AK::SoundEngine::CancelEventCallbackGameObject(AkGameObjectID) -> void
void TRT_GUEST_ABI wwisecpp_SE_CancelEventCallbackGameObject_0(u64 a0) { se_cancel_event_callbacks(nullptr, a0, 0, 2); }
// AK::SoundEngine::CancelEventCallback(AkPlayingID) -> void
void TRT_GUEST_ABI wwisecpp_SE_CancelEventCallback_0(u32 a0) { se_cancel_event_callbacks(nullptr, 0, a0, 3); }
// AK::SoundEngine::CancelBankCallbackCookie(void *) -> void
void TRT_GUEST_ABI wwisecpp_SE_CancelBankCallbackCookie_0(void* a0) { (void)a0; /* bank callbacks complete synchronously; nothing pending */ }
// AK::SoundEngine::GetSourcePlayPosition(AkPlayingID, AkTimeMs *, bool) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetSourcePlayPosition_0(u32 a0, int* a1, bool a2) { (void)a2; if (!a1) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); if (!g_playing_event.count(a0)) return AK_Fail; *a1 = 0; return AK_Success; }
// AK::SoundEngine::GetSourceStreamBuffering(AkPlayingID, AkTimeMs &, bool &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetSourceStreamBuffering_0(u32 a0, int* a1, bool* a2) { if (!a1 || !a2) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); if (!g_playing_event.count(a0)) return AK_Fail; *a1 = 0; *a2 = false; return AK_Success; }
// AK::SoundEngine::StopAll(AkGameObjectID) -> void
void TRT_GUEST_ABI wwisecpp_SE_StopAll_0(u64 a0) { wwise_AK_SoundEngine_StopAll(fold_id(a0)); }
// AK::SoundEngine::StopPlayingID(AkPlayingID, AkTimeMs, AkCurveInterpolation) -> void
void TRT_GUEST_ABI wwisecpp_SE_StopPlayingID_0(u32 a0, int a1, int a2) { wwise_AK_SoundEngine_StopPlayingID(a0, a1, a2); }
// AK::SoundEngine::ExecuteActionOnPlayingID(AkActionOnEventType, AkPlayingID, AkTimeMs, AkCurveInterpolation) -> void
void TRT_GUEST_ABI wwisecpp_SE_ExecuteActionOnPlayingID_0(int a0, u32 a1, int a2, int a3) { (void)a2; (void)a3; if (a0 == 0 || a0 == 3) wwise_AK_SoundEngine_StopPlayingID(a1, 0, 0); else log_named("ExecuteActionOnPlayingID pause/resume accepted; voices not pausable (named)"); }
// AK::SoundEngine::SetRandomSeed(unsigned int) -> void
void TRT_GUEST_ABI wwisecpp_SE_SetRandomSeed_0(u32 a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_random_seed = a0; g_container_rr = a0; }
// AK::SoundEngine::MuteBackgroundMusic(bool) -> void
void TRT_GUEST_ABI wwisecpp_SE_MuteBackgroundMusic_0(bool a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_bg_muted = a0; }
// AK::SoundEngine::GetBackgroundMusicMute() -> bool
bool TRT_GUEST_ABI wwisecpp_SE_GetBackgroundMusicMute_0() { std::lock_guard<std::mutex> lk(g_wwise_mu); return g_bg_muted; }
// AK::SoundEngine::GetBackgroundMusicMute(bool &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_GetBackgroundMusicMute_1(bool* a0) { if (!a0) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); *a0 = g_bg_muted; return AK_Success; }
// AK::SoundEngine::ClearBanks() -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_ClearBanks_0() { return wwise_AK_SoundEngine_ClearBanks(); }
// AK::SoundEngine::LoadBank(const char *, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_0(const char* a0, u32* a1) { return wwise_AK_SoundEngine_LoadBank(a0, a1); }
// AK::SoundEngine::LoadBank(const char *, AkBankID &, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_1(const char* a0, u32* a1, int a2) { (void)a2; return wwise_AK_SoundEngine_LoadBank(a0, a1); }
// AK::SoundEngine::LoadBank(AkBankID) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_2(u32 a0) { return wwise_AK_SoundEngine_LoadBankID(a0); }
// AK::SoundEngine::LoadBank(AkBankID, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_3(u32 a0, int a1) { (void)a1; return wwise_AK_SoundEngine_LoadBankID(a0); }
// AK::SoundEngine::LoadBankMemoryView(const void *, unsigned int, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryView_0(const void* a0, u32 a1, u32* a2) { return wwise_AK_SoundEngine_LoadBankMemoryView(a0, a1, a2); }
// AK::SoundEngine::LoadBankMemoryView(const void *, unsigned int, AkBankID &, AkBankType &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryView_1(const void* a0, u32 a1, u32* a2, int* a3) { int r = wwise_AK_SoundEngine_LoadBankMemoryView(a0, a1, a2); if (a3) *a3 = 0; return r; }
// AK::SoundEngine::LoadBankMemoryCopy(const void *, unsigned int, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryCopy_0(const void* a0, u32 a1, u32* a2) { return wwise_AK_SoundEngine_LoadBankMemoryView(a0, a1, a2); }
// AK::SoundEngine::LoadBankMemoryCopy(const void *, unsigned int, AkBankID &, AkBankType &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryCopy_1(const void* a0, u32 a1, u32* a2, int* a3) { int r = wwise_AK_SoundEngine_LoadBankMemoryView(a0, a1, a2); if (a3) *a3 = 0; return r; }
// AK::SoundEngine::LoadBank(const char *, AkBankCbNew, void *, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_4(const char* a0, void* a1, void* a2, u32* a3) { return se_load_bank_name(a0, a1, false, a2, a3); }
// AK::SoundEngine::LoadBank(const char *, AkBankCbNew, void *, AkBankID &, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_5(const char* a0, void* a1, void* a2, u32* a3, int a4) { (void)a4; return se_load_bank_name(a0, a1, false, a2, a3); }
// AK::SoundEngine::LoadBank(AkBankID, AkBankCbNew, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_6(u32 a0, void* a1, void* a2) { return se_load_bank_id(a0, a1, false, a2); }
// AK::SoundEngine::LoadBank(AkBankID, AkBankCbNew, void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_7(u32 a0, void* a1, void* a2, int a3) { (void)a3; return se_load_bank_id(a0, a1, false, a2); }
// AK::SoundEngine::LoadBank(const char *, AkBankCbOld, void *, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_8(const char* a0, void* a1, void* a2, u32* a3) { return se_load_bank_name(a0, a1, true, a2, a3); }
// AK::SoundEngine::LoadBank(const char *, AkBankCbOld, void *, AkBankID &, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_9(const char* a0, void* a1, void* a2, u32* a3, int a4) { (void)a4; return se_load_bank_name(a0, a1, true, a2, a3); }
// AK::SoundEngine::LoadBank(AkBankID, AkBankCbOld, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_10(u32 a0, void* a1, void* a2) { return se_load_bank_id(a0, a1, true, a2); }
// AK::SoundEngine::LoadBank(AkBankID, AkBankCbOld, void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBank_11(u32 a0, void* a1, void* a2, int a3) { (void)a3; return se_load_bank_id(a0, a1, true, a2); }
// AK::SoundEngine::LoadBankMemoryView(const void *, unsigned int, AkBankCbNew, void *, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryView_2(const void* a0, u32 a1, void* a2, void* a3, u32* a4) { return se_load_bank_mem(a0, a1, a2, false, a3, a4, nullptr); }
// AK::SoundEngine::LoadBankMemoryView(const void *, unsigned int, AkBankCbNew, void *, AkBankID &, AkBankType &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryView_3(const void* a0, u32 a1, void* a2, void* a3, u32* a4, int* a5) { return se_load_bank_mem(a0, a1, a2, false, a3, a4, a5); }
// AK::SoundEngine::LoadBankMemoryCopy(const void *, unsigned int, AkBankCbNew, void *, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryCopy_2(const void* a0, u32 a1, void* a2, void* a3, u32* a4) { return se_load_bank_mem(a0, a1, a2, false, a3, a4, nullptr); }
// AK::SoundEngine::LoadBankMemoryCopy(const void *, unsigned int, AkBankCbNew, void *, AkBankID &, AkBankType &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryCopy_3(const void* a0, u32 a1, void* a2, void* a3, u32* a4, int* a5) { return se_load_bank_mem(a0, a1, a2, false, a3, a4, a5); }
// AK::SoundEngine::LoadBankMemoryView(const void *, unsigned int, AkBankCbOld, void *, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryView_4(const void* a0, u32 a1, void* a2, void* a3, u32* a4) { return se_load_bank_mem(a0, a1, a2, true, a3, a4, nullptr); }
// AK::SoundEngine::LoadBankMemoryView(const void *, unsigned int, AkBankCbOld, void *, AkBankID &, AkBankType &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryView_5(const void* a0, u32 a1, void* a2, void* a3, u32* a4, int* a5) { return se_load_bank_mem(a0, a1, a2, true, a3, a4, a5); }
// AK::SoundEngine::LoadBankMemoryCopy(const void *, unsigned int, AkBankCbOld, void *, AkBankID &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryCopy_4(const void* a0, u32 a1, void* a2, void* a3, u32* a4) { return se_load_bank_mem(a0, a1, a2, true, a3, a4, nullptr); }
// AK::SoundEngine::LoadBankMemoryCopy(const void *, unsigned int, AkBankCbOld, void *, AkBankID &, AkBankType &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_LoadBankMemoryCopy_5(const void* a0, u32 a1, void* a2, void* a3, u32* a4, int* a5) { return se_load_bank_mem(a0, a1, a2, true, a3, a4, a5); }
// AK::SoundEngine::UnloadBank(const char *, const void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_0(const char* a0, const void* a1) { return wwise_AK_SoundEngine_UnloadBank(a0, a1); }
// AK::SoundEngine::UnloadBank(AkBankID, const void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_1(u32 a0, const void* a1) { return wwise_AK_SoundEngine_UnloadBankID(a0, a1); }
// AK::SoundEngine::UnloadBank(const char *, const void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_2(const char* a0, const void* a1, int a2) { (void)a2; return wwise_AK_SoundEngine_UnloadBank(a0, a1); }
// AK::SoundEngine::UnloadBank(AkBankID, const void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_3(u32 a0, const void* a1, int a2) { (void)a2; return wwise_AK_SoundEngine_UnloadBankID(a0, a1); }
// AK::SoundEngine::UnloadBank(const char *, const void *, AkBankCbNew, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_4(const char* a0, const void* a1, void* a2, void* a3) { return se_unload_bank_name(a0, a1, a2, false, a3); }
// AK::SoundEngine::UnloadBank(AkBankID, const void *, AkBankCbNew, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_5(u32 a0, const void* a1, void* a2, void* a3) { return se_unload_bank_id(a0, a1, a2, false, a3); }
// AK::SoundEngine::UnloadBank(const char *, const void *, AkBankCbNew, void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_6(const char* a0, const void* a1, void* a2, void* a3, int a4) { (void)a4; return se_unload_bank_name(a0, a1, a2, false, a3); }
// AK::SoundEngine::UnloadBank(AkBankID, const void *, AkBankCbNew, void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_7(u32 a0, const void* a1, void* a2, void* a3, int a4) { (void)a4; return se_unload_bank_id(a0, a1, a2, false, a3); }
// AK::SoundEngine::UnloadBank(const char *, const void *, AkBankCbOld, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_8(const char* a0, const void* a1, void* a2, void* a3) { return se_unload_bank_name(a0, a1, a2, true, a3); }
// AK::SoundEngine::UnloadBank(AkBankID, const void *, AkBankCbOld, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_9(u32 a0, const void* a1, void* a2, void* a3) { return se_unload_bank_id(a0, a1, a2, true, a3); }
// AK::SoundEngine::UnloadBank(const char *, const void *, AkBankCbOld, void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_10(const char* a0, const void* a1, void* a2, void* a3, int a4) { (void)a4; return se_unload_bank_name(a0, a1, a2, true, a3); }
// AK::SoundEngine::UnloadBank(AkBankID, const void *, AkBankCbOld, void *, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnloadBank_11(u32 a0, const void* a1, void* a2, void* a3, int a4) { (void)a4; return se_unload_bank_id(a0, a1, a2, true, a3); }
// AK::SoundEngine::PrepareBank(PreparationType, const char *, AkBankContent) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_0(int a0, const char* a1, int a2) { (void)a2; return se_prepare_bank_name(a0, a1, nullptr, false, nullptr); }
// AK::SoundEngine::PrepareBank(PreparationType, AkBankID, AkBankContent) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_1(int a0, u32 a1, int a2) { (void)a2; return se_prepare_bank_id(a0, a1, nullptr, false, nullptr); }
// AK::SoundEngine::PrepareBank(PreparationType, const char *, AkBankContent, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_2(int a0, const char* a1, int a2, int a3) { (void)a2; (void)a3; return se_prepare_bank_name(a0, a1, nullptr, false, nullptr); }
// AK::SoundEngine::PrepareBank(PreparationType, AkBankID, AkBankContent, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_3(int a0, u32 a1, int a2, int a3) { (void)a2; (void)a3; return se_prepare_bank_id(a0, a1, nullptr, false, nullptr); }
// AK::SoundEngine::PrepareBank(PreparationType, const char *, AkBankCbNew, void *, AkBankContent, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_4(int a0, const char* a1, void* a2, void* a3, int a4, int a5) { (void)a4; (void)a5; return se_prepare_bank_name(a0, a1, a2, false, a3); }
// AK::SoundEngine::PrepareBank(PreparationType, AkBankID, AkBankCbNew, void *, AkBankContent, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_5(int a0, u32 a1, void* a2, void* a3, int a4, int a5) { (void)a4; (void)a5; return se_prepare_bank_id(a0, a1, a2, false, a3); }
// AK::SoundEngine::PrepareBank(PreparationType, const char *, AkBankCbOld, void *, AkBankContent, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_6(int a0, const char* a1, void* a2, void* a3, int a4, int a5) { (void)a4; (void)a5; return se_prepare_bank_name(a0, a1, a2, true, a3); }
// AK::SoundEngine::PrepareBank(PreparationType, AkBankID, AkBankCbOld, void *, AkBankContent, AkBankType) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareBank_7(int a0, u32 a1, void* a2, void* a3, int a4, int a5) { (void)a4; (void)a5; return se_prepare_bank_id(a0, a1, a2, true, a3); }
// AK::SoundEngine::PrepareEvent(PreparationType, const char **, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareEvent_0(int a0, const char** a1, u32 a2) { (void)a0; (void)a1; (void)a2; return AK_Success; }
// AK::SoundEngine::PrepareEvent(PreparationType, AkUniqueID *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareEvent_1(int a0, u32* a1, u32 a2) { (void)a0; (void)a1; (void)a2; return AK_Success; }
// AK::SoundEngine::PrepareEvent(PreparationType, const char **, unsigned int, AkBankCbNew, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareEvent_2(int a0, const char** a1, u32 a2, void* a3, void* a4) { (void)a0; (void)a1; (void)a2; fire_bank_callback(a3, false, 0, nullptr, AK_Success, a4); return AK_Success; }
// AK::SoundEngine::PrepareEvent(PreparationType, AkUniqueID *, unsigned int, AkBankCbNew, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareEvent_3(int a0, u32* a1, u32 a2, void* a3, void* a4) { (void)a0; (void)a1; (void)a2; fire_bank_callback(a3, false, 0, nullptr, AK_Success, a4); return AK_Success; }
// AK::SoundEngine::PrepareEvent(PreparationType, const char **, unsigned int, AkBankCbOld, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareEvent_4(int a0, const char** a1, u32 a2, void* a3, void* a4) { (void)a0; (void)a1; (void)a2; fire_bank_callback(a3, true, 0, nullptr, AK_Success, a4); return AK_Success; }
// AK::SoundEngine::PrepareEvent(PreparationType, AkUniqueID *, unsigned int, AkBankCbOld, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareEvent_5(int a0, u32* a1, u32 a2, void* a3, void* a4) { (void)a0; (void)a1; (void)a2; fire_bank_callback(a3, true, 0, nullptr, AK_Success, a4); return AK_Success; }
// AK::SoundEngine::ClearPreparedEvents() -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_ClearPreparedEvents_0() { return AK_Success; }
// AK::SoundEngine::SetMedia(AkSourceSettings *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_SetMedia_0(void* a0, u32 a1) { (void)a0; (void)a1; log_named("SetMedia not supported; external sources not parsed (named)"); return AK_Fail; }
// AK::SoundEngine::UnsetMedia(AkSourceSettings *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_UnsetMedia_0(void* a0, u32 a1) { (void)a0; (void)a1; return AK_Success; }
// AK::SoundEngine::TryUnsetMedia(AkSourceSettings *, unsigned int, AKRESULT *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_TryUnsetMedia_0(void* a0, u32 a1, int* a2) { (void)a0; if (a2) for (u32 i = 0; i < a1; ++i) a2[i] = AK_Success; return AK_Success; }
// AK::SoundEngine::PrepareGameSyncs(PreparationType, AkGroupType, const char *, const char **, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareGameSyncs_0(int a0, int a1, const char* a2, const char** a3, u32 a4) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; return AK_Success; }
// AK::SoundEngine::PrepareGameSyncs(PreparationType, AkGroupType, unsigned int, unsigned int *, unsigned int) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareGameSyncs_1(int a0, int a1, u32 a2, u32* a3, u32 a4) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; return AK_Success; }
// AK::SoundEngine::PrepareGameSyncs(PreparationType, AkGroupType, const char *, const char **, unsigned int, AkBankCbNew, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareGameSyncs_2(int a0, int a1, const char* a2, const char** a3, u32 a4, void* a5, void* a6) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; fire_bank_callback(a5, false, 0, nullptr, AK_Success, a6); return AK_Success; }
// AK::SoundEngine::PrepareGameSyncs(PreparationType, AkGroupType, unsigned int, unsigned int *, unsigned int, AkBankCbNew, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareGameSyncs_3(int a0, int a1, u32 a2, u32* a3, u32 a4, void* a5, void* a6) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; fire_bank_callback(a5, false, 0, nullptr, AK_Success, a6); return AK_Success; }
// AK::SoundEngine::PrepareGameSyncs(PreparationType, AkGroupType, const char *, const char **, unsigned int, AkBankCbOld, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareGameSyncs_4(int a0, int a1, const char* a2, const char** a3, u32 a4, void* a5, void* a6) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; fire_bank_callback(a5, true, 0, nullptr, AK_Success, a6); return AK_Success; }
// AK::SoundEngine::PrepareGameSyncs(PreparationType, AkGroupType, unsigned int, unsigned int *, unsigned int, AkBankCbOld, void *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_PrepareGameSyncs_5(int a0, int a1, u32 a2, u32* a3, u32 a4, void* a5, void* a6) { (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; fire_bank_callback(a5, true, 0, nullptr, AK_Success, a6); return AK_Success; }
// AK::SoundEngine::StartOutputCapture(const wchar_t *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_StartOutputCapture_0(const void* a0) { (void)a0; log_named("StartOutputCapture accepted; no capture file written (named)"); return AK_Success; }
// AK::SoundEngine::StopOutputCapture() -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_StopOutputCapture_0() { return AK_Success; }
// AK::SoundEngine::AddOutputCaptureMarker(const char *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SE_AddOutputCaptureMarker_0(const char* a0) { (void)a0; return AK_Success; }
// AK::SoundEngine::Query::GetRTPCValue(const char *, AkGameObjectID, AkPlayingID, float &, RTPCValue_type &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_Q_GetRTPCValue_0(const char* a0, u64 a1, u32 a2, float* a3, int* a4) { (void)a1; (void)a2; if (!a0 || !a3 || !a4) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); auto it = g_rtpcs.find(wwise_fnv1(a0)); if (it == g_rtpcs.end()) { *a3 = 0.0f; *a4 = 3; return AK_Fail; } *a3 = it->second; *a4 = 0; return AK_Success; }
// AK::SoundEngine::Query::GetState(unsigned int, unsigned int &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_Q_GetState_0(u32 a0, u32* a1) { if (!a1) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); auto it = g_states.find(a0); if (it == g_states.end()) { *a1 = 0; return AK_Fail; } *a1 = it->second; return AK_Success; }
// AK::SoundEngine::Query::GetSwitch(unsigned int, AkGameObjectID, unsigned int &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_Q_GetSwitch_0(u32 a0, u64 a1, u32* a2) { if (!a2) return AK_Fail; std::lock_guard<std::mutex> lk(g_wwise_mu); auto it = g_switches.find((static_cast<u64>(fold_id(a1)) << 32) | a0); if (it == g_switches.end()) { *a2 = 0; return AK_Fail; } *a2 = it->second; return AK_Success; }
// AK::SoundEngine::Query::GetPosition(AkGameObjectID, AkSoundPosition &) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_Q_GetPosition_0(u64 a0, void* a1) { return se_get_position(a0, a1); }
// AK::SoundEngine::Query::GetEventIDFromPlayingID(AkPlayingID) -> AkUniqueID
u32 TRT_GUEST_ABI wwisecpp_Q_GetEventIDFromPlayingID_0(u32 a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); auto it = g_playing_event.find(a0); return it == g_playing_event.end() ? 0 : it->second; }
// AK::MemoryMgr::Init(AkMemSettings *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_MM_Init_0(void* a0) { (void)a0; std::lock_guard<std::mutex> lk(g_wwise_mu); g_mem_init = true; return AK_Success; }
// AK::MemoryMgr::GetDefaultSettings(AkMemSettings &) -> void
void TRT_GUEST_ABI wwisecpp_MM_GetDefaultSettings_0(void* a0) { if (a0) memset(a0, 0, 64); }
// AK::MemoryMgr::Term() -> void
void TRT_GUEST_ABI wwisecpp_MM_Term_0() { std::lock_guard<std::mutex> lk(g_wwise_mu); g_mem_init = false; }
// AK::MemoryMgr::IsInitialized() -> bool
bool TRT_GUEST_ABI wwisecpp_MM_IsInitialized_0() { std::lock_guard<std::mutex> lk(g_wwise_mu); return g_mem_init; }
// AK::MemoryMgr::InitForThread() -> void
void TRT_GUEST_ABI wwisecpp_MM_InitForThread_0() {  }
// AK::MemoryMgr::TermForThread() -> void
void TRT_GUEST_ABI wwisecpp_MM_TermForThread_0() {  }
// AK::MemoryMgr::TrimForThread() -> void
void TRT_GUEST_ABI wwisecpp_MM_TrimForThread_0() {  }
// AK::MemoryMgr::Malloc(AkMemPoolId, unsigned long long) -> void *
void* TRT_GUEST_ABI wwisecpp_MM_Malloc_0(int a0, u64 a1) { (void)a0; return mm_alloc(a1, 1); }
// AK::MemoryMgr::Free(AkMemPoolId, void *) -> void
void TRT_GUEST_ABI wwisecpp_MM_Free_0(int a0, void* a1) { (void)a0; mm_free(a1); }
// AK::MemoryMgr::Realloc(AkMemPoolId, void *, unsigned long long) -> void *
void* TRT_GUEST_ABI wwisecpp_MM_Realloc_0(int a0, void* a1, u64 a2) { (void)a0; return mm_realloc(a1, a2); }
// AK::MemoryMgr::Malign(AkMemPoolId, unsigned long long, unsigned int) -> void *
void* TRT_GUEST_ABI wwisecpp_MM_Malign_0(int a0, u64 a1, u32 a2) { (void)a0; return mm_alloc(a1, a2); }
// AK::MemoryMgr::dMalloc(AkMemPoolId, unsigned long long, const char *, unsigned int) -> void *
void* TRT_GUEST_ABI wwisecpp_MM_dMalloc_0(int a0, u64 a1, const char* a2, u32 a3) { (void)a0; (void)a2; (void)a3; return mm_alloc(a1, 1); }
// AK::MemoryMgr::dRealloc(AkMemPoolId, void *, unsigned long long, const char *, unsigned int) -> void *
void* TRT_GUEST_ABI wwisecpp_MM_dRealloc_0(int a0, void* a1, u64 a2, const char* a3, u32 a4) { (void)a0; (void)a3; (void)a4; return mm_realloc(a1, a2); }
// AK::MemoryMgr::dMalign(AkMemPoolId, unsigned long long, unsigned int, const char *, unsigned int) -> void *
void* TRT_GUEST_ABI wwisecpp_MM_dMalign_0(int a0, u64 a1, u32 a2, const char* a3, u32 a4) { (void)a0; (void)a3; (void)a4; return mm_alloc(a1, a2); }
// AK::MemoryMgr::CreatePool(const char *, unsigned int, unsigned int, unsigned int, unsigned int) -> AkMemPoolId
int TRT_GUEST_ABI wwisecpp_MM_CreatePool_0(const char* a0, u32 a1, u32 a2, u32 a3, u32 a4) { (void)a1; (void)a2; (void)a3; (void)a4; std::lock_guard<std::mutex> lk(g_wwise_mu); const int id = g_next_pool_id++; g_pools[id] = std::make_unique<std::string>(a0 ? a0 : ""); return id; }
// AK::MemoryMgr::DestroyPool(AkMemPoolId) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_MM_DestroyPool_0(int a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); return g_pools.erase(a0) ? AK_Success : AK_Fail; }
// AK::MemoryMgr::GetMaxPools() -> unsigned int
u32 TRT_GUEST_ABI wwisecpp_MM_GetMaxPools_0() { return 256; }
// AK::MemoryMgr::GetNumPools() -> unsigned int
u32 TRT_GUEST_ABI wwisecpp_MM_GetNumPools_0() { std::lock_guard<std::mutex> lk(g_wwise_mu); return static_cast<u32>(g_pools.size()); }
// AK::MemoryMgr::SetPoolName(AkMemPoolId, const char *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_MM_SetPoolName_0(int a0, const char* a1) { std::lock_guard<std::mutex> lk(g_wwise_mu); auto it = g_pools.find(a0); if (it == g_pools.end()) return AK_Fail; *it->second = a1 ? a1 : ""; return AK_Success; }
// AK::MemoryMgr::GetPoolName(AkMemPoolId) -> const char *
const char* TRT_GUEST_ABI wwisecpp_MM_GetPoolName_0(int a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); auto it = g_pools.find(a0); return it == g_pools.end() ? "" : it->second->c_str(); }
// AK::MemoryMgr::DumpPoolInfo(AkMemPoolId) -> void
void TRT_GUEST_ABI wwisecpp_MM_DumpPoolInfo_0(int a0) { char buf[128]; snprintf(buf, sizeof(buf), "wwise: MemoryMgr pool %d dump (named)", a0); trt_core_log(buf); }
// AK::MemoryMgr::DumpPoolInfoAll() -> void
void TRT_GUEST_ABI wwisecpp_MM_DumpPoolInfoAll_0() { log_named("MemoryMgr::DumpPoolInfoAll (named)"); }
// AK::MemoryMgr::DumpToFile(const wchar_t *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_MM_DumpToFile_0(const void* a0) { return mm_dump_to_file(a0); }
// AK::StreamMgr::Create(const AkStreamMgrSettings &) -> IAkStreamMgr *
void* TRT_GUEST_ABI wwisecpp_SM_Create_0(const void* a0) { return wwise_AK_StreamMgr_Create(const_cast<void*>(a0)); }
// AK::StreamMgr::GetDefaultSettings(AkStreamMgrSettings &) -> void
void TRT_GUEST_ABI wwisecpp_SM_GetDefaultSettings_0(void* a0) { if (a0) memset(a0, 0, 64); }
// AK::StreamMgr::Destroy() -> void
void TRT_GUEST_ABI wwisecpp_SM_Destroy_0() { std::lock_guard<std::mutex> lk(g_wwise_mu); g_file_resolver = nullptr; g_current_language.clear(); }
// AK::StreamMgr::SetCurrentLanguage(const wchar_t *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SM_SetCurrentLanguage_0(const void* a0) { return se_set_current_language(a0); }
// AK::StreamMgr::SetFileLocationResolver(IAkFileLocationResolver *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_SM_SetFileLocationResolver_0(void* a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_file_resolver = a0; return AK_Success; }
// AK::StreamMgr::GetFileLocationResolver() -> IAkFileLocationResolver *
void* TRT_GUEST_ABI wwisecpp_SM_GetFileLocationResolver_0() { std::lock_guard<std::mutex> lk(g_wwise_mu); return g_file_resolver; }
// AK::MusicEngine::Init(const AkMusicSettings *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_ME_Init_0(const void* a0) { return wwise_AK_MusicEngine_Init(const_cast<void*>(a0)); }
// AK::MusicEngine::Init(AkMusicSettings *) -> AKRESULT
int TRT_GUEST_ABI wwisecpp_ME_Init_1(void* a0) { return wwise_AK_MusicEngine_Init(a0); }
// AK::MusicEngine::Term() -> void
void TRT_GUEST_ABI wwisecpp_ME_Term_0() { wwise_AK_MusicEngine_Term(); }
// AK::MusicEngine::GetDefaultInitSettings(AkMusicSettings &) -> void
void TRT_GUEST_ABI wwisecpp_ME_GetDefaultInitSettings_0(void* a0) { wwise_AK_MusicEngine_GetDefaultInitSettings(a0); }
// AK::SoundEngine::Suspend(bool, bool) -> void
void TRT_GUEST_ABI wwisecpp_SE_Suspend_1(bool a0, bool a1) { (void)a0; (void)a1; std::lock_guard<std::mutex> lk(g_wwise_mu); g_suspended = true; log_named("Suspend accepted; voices keep flushing on RenderAudio (named)"); }
// AK::StreamMgr::SetFileLocationResolver(IAkFileLocationResolver *) -> void
void TRT_GUEST_ABI wwisecpp_SM_SetFileLocationResolver_1(void* a0) { std::lock_guard<std::mutex> lk(g_wwise_mu); g_file_resolver = a0; }

static const trt_named_fn k_wwise_cpp_fns[] = {
  {"?Get@IAkStreamMgr@AK@@SAPEAV12@XZ", (void*)&wwisecpp_IAkStreamMgr_Get_0},  // AK::IAkStreamMgr::Get
  {"?IsInitialized@SoundEngine@AK@@YA_NXZ", (void*)&wwisecpp_SE_IsInitialized_0},  // AK::SoundEngine::IsInitialized
  {"?Init@SoundEngine@AK@@YA?AW4AKRESULT@@PEAUAkInitSettings@@PEAUAkPlatformInitSettings@@@Z", (void*)&wwisecpp_SE_Init_0},  // AK::SoundEngine::Init
  {"?Init@SoundEngine@AK@@YA?AW4AKRESULT@@PEBUAkInitSettings@@PEBUAkPlatformInitSettings@@@Z", (void*)&wwisecpp_SE_Init_1},  // AK::SoundEngine::Init
  {"?GetDefaultInitSettings@SoundEngine@AK@@YAXAEAUAkInitSettings@@@Z", (void*)&wwisecpp_SE_GetDefaultInitSettings_0},  // AK::SoundEngine::GetDefaultInitSettings
  {"?GetDefaultPlatformInitSettings@SoundEngine@AK@@YAXAEAUAkPlatformInitSettings@@@Z", (void*)&wwisecpp_SE_GetDefaultPlatformInitSettings_0},  // AK::SoundEngine::GetDefaultPlatformInitSettings
  {"?Term@SoundEngine@AK@@YAXXZ", (void*)&wwisecpp_SE_Term_0},  // AK::SoundEngine::Term
  {"?RenderAudio@SoundEngine@AK@@YA?AW4AKRESULT@@_N@Z", (void*)&wwisecpp_SE_RenderAudio_0},  // AK::SoundEngine::RenderAudio
  {"?GetIDFromString@SoundEngine@AK@@YAIPEBD@Z", (void*)&wwisecpp_SE_GetIDFromString_0},  // AK::SoundEngine::GetIDFromString
  {"?GetBankIDFromString@SoundEngine@AK@@YAIPEBD@Z", (void*)&wwisecpp_SE_GetBankIDFromString_0},  // AK::SoundEngine::GetBankIDFromString
  {"?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", (void*)&wwisecpp_SE_RegisterGameObj_0},  // AK::SoundEngine::RegisterGameObj
  {"?RegisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBD@Z", (void*)&wwisecpp_SE_RegisterGameObj_1},  // AK::SoundEngine::RegisterGameObj
  {"?UnregisterGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", (void*)&wwisecpp_SE_UnregisterGameObj_0},  // AK::SoundEngine::UnregisterGameObj
  {"?UnregisterAllGameObj@SoundEngine@AK@@YA?AW4AKRESULT@@XZ", (void*)&wwisecpp_SE_UnregisterAllGameObj_0},  // AK::SoundEngine::UnregisterAllGameObj
  {"?SetPosition@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEBUAkSoundPosition@@@Z", (void*)&wwisecpp_SE_SetPosition_0},  // AK::SoundEngine::SetPosition
  {"?SetPosition@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEBUAkSoundPosition@@W4AkSetPositionFlags@@@Z", (void*)&wwisecpp_SE_SetPosition_1},  // AK::SoundEngine::SetPosition
  {"?SetMultiplePositions@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBUAkSoundPosition@@GW4MultiPositionType@@@Z", (void*)&wwisecpp_SE_SetMultiplePositions_0},  // AK::SoundEngine::SetMultiplePositions
  {"?SetMultiplePositions@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBUAkSoundPosition@@GW4MultiPositionType@@W4AkSetPositionFlags@@@Z", (void*)&wwisecpp_SE_SetMultiplePositions_1},  // AK::SoundEngine::SetMultiplePositions
  {"?SetMultiplePositions@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEBUAkChannelEmitter@@GW4MultiPositionType@@W4AkSetPositionFlags@@@Z", (void*)&wwisecpp_SE_SetMultiplePositions_2},  // AK::SoundEngine::SetMultiplePositions
  {"?SetScalingFactor@SoundEngine@AK@@YA?AW4AKRESULT@@_KM@Z", (void*)&wwisecpp_SE_SetScalingFactor_0},  // AK::SoundEngine::SetScalingFactor
  {"?SetDistanceProbe@SoundEngine@AK@@YA?AW4AKRESULT@@_K0@Z", (void*)&wwisecpp_SE_SetDistanceProbe_0},  // AK::SoundEngine::SetDistanceProbe
  {"?SetListeners@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEB_KI@Z", (void*)&wwisecpp_SE_SetListeners_0},  // AK::SoundEngine::SetListeners
  {"?AddListener@SoundEngine@AK@@YA?AW4AKRESULT@@_K0@Z", (void*)&wwisecpp_SE_AddListener_0},  // AK::SoundEngine::AddListener
  {"?RemoveListener@SoundEngine@AK@@YA?AW4AKRESULT@@_K0@Z", (void*)&wwisecpp_SE_RemoveListener_0},  // AK::SoundEngine::RemoveListener
  {"?SetDefaultListeners@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_KI@Z", (void*)&wwisecpp_SE_SetDefaultListeners_0},  // AK::SoundEngine::SetDefaultListeners
  {"?AddDefaultListener@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", (void*)&wwisecpp_SE_AddDefaultListener_0},  // AK::SoundEngine::AddDefaultListener
  {"?RemoveDefaultListener@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", (void*)&wwisecpp_SE_RemoveDefaultListener_0},  // AK::SoundEngine::RemoveDefaultListener
  {"?ResetListenersToDefault@SoundEngine@AK@@YA?AW4AKRESULT@@_K@Z", (void*)&wwisecpp_SE_ResetListenersToDefault_0},  // AK::SoundEngine::ResetListenersToDefault
  {"?SetListenerPosition@SoundEngine@AK@@YA?AW4AKRESULT@@AEBUAkListenerPosition@@I@Z", (void*)&wwisecpp_SE_SetListenerPosition_0},  // AK::SoundEngine::SetListenerPosition
  {"?GetListenerPosition@SoundEngine@AK@@YA?AW4AKRESULT@@AEAUAkListenerPosition@@I@Z", (void*)&wwisecpp_SE_GetListenerPosition_0},  // AK::SoundEngine::GetListenerPosition
  {"?SetListenerScalingFactor@SoundEngine@AK@@YA?AW4AKRESULT@@IM@Z", (void*)&wwisecpp_SE_SetListenerScalingFactor_0},  // AK::SoundEngine::SetListenerScalingFactor
  {"?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@IM_KHW4AkCurveInterpolation@@_N@Z", (void*)&wwisecpp_SE_SetRTPCValue_0},  // AK::SoundEngine::SetRTPCValue
  {"?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_KHW4AkCurveInterpolation@@_N@Z", (void*)&wwisecpp_SE_SetRTPCValue_1},  // AK::SoundEngine::SetRTPCValue
  {"?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@IM_KHW4AkCurveInterpolation@@@Z", (void*)&wwisecpp_SE_SetRTPCValue_2},  // AK::SoundEngine::SetRTPCValue
  {"?SetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDM_KHW4AkCurveInterpolation@@@Z", (void*)&wwisecpp_SE_SetRTPCValue_3},  // AK::SoundEngine::SetRTPCValue
  {"?SetRTPCValueByPlayingID@SoundEngine@AK@@YA?AW4AKRESULT@@IMIHW4AkCurveInterpolation@@_N@Z", (void*)&wwisecpp_SE_SetRTPCValueByPlayingID_0},  // AK::SoundEngine::SetRTPCValueByPlayingID
  {"?SetRTPCValueByPlayingID@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDMIHW4AkCurveInterpolation@@_N@Z", (void*)&wwisecpp_SE_SetRTPCValueByPlayingID_1},  // AK::SoundEngine::SetRTPCValueByPlayingID
  {"?ResetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@I_KHW4AkCurveInterpolation@@_N@Z", (void*)&wwisecpp_SE_ResetRTPCValue_0},  // AK::SoundEngine::ResetRTPCValue
  {"?ResetRTPCValue@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD_KHW4AkCurveInterpolation@@_N@Z", (void*)&wwisecpp_SE_ResetRTPCValue_1},  // AK::SoundEngine::ResetRTPCValue
  {"?SetSwitch@SoundEngine@AK@@YA?AW4AKRESULT@@II_K@Z", (void*)&wwisecpp_SE_SetSwitch_0},  // AK::SoundEngine::SetSwitch
  {"?SetSwitch@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0_K@Z", (void*)&wwisecpp_SE_SetSwitch_1},  // AK::SoundEngine::SetSwitch
  {"?PostTrigger@SoundEngine@AK@@YA?AW4AKRESULT@@I_K@Z", (void*)&wwisecpp_SE_PostTrigger_0},  // AK::SoundEngine::PostTrigger
  {"?PostTrigger@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD_K@Z", (void*)&wwisecpp_SE_PostTrigger_1},  // AK::SoundEngine::PostTrigger
  {"?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@II@Z", (void*)&wwisecpp_SE_SetState_0},  // AK::SoundEngine::SetState
  {"?SetState@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD0@Z", (void*)&wwisecpp_SE_SetState_1},  // AK::SoundEngine::SetState
  {"?SetGameObjectAuxSendValues@SoundEngine@AK@@YA?AW4AKRESULT@@_KPEAUAkAuxSendValue@@I@Z", (void*)&wwisecpp_SE_SetGameObjectAuxSendValues_0},  // AK::SoundEngine::SetGameObjectAuxSendValues
  {"?SetGameObjectOutputBusVolume@SoundEngine@AK@@YA?AW4AKRESULT@@_K0M@Z", (void*)&wwisecpp_SE_SetGameObjectOutputBusVolume_0},  // AK::SoundEngine::SetGameObjectOutputBusVolume
  {"?SetActorMixerEffect@SoundEngine@AK@@YA?AW4AKRESULT@@III@Z", (void*)&wwisecpp_SE_SetActorMixerEffect_0},  // AK::SoundEngine::SetActorMixerEffect
  {"?SetBusEffect@SoundEngine@AK@@YA?AW4AKRESULT@@III@Z", (void*)&wwisecpp_SE_SetBusEffect_0},  // AK::SoundEngine::SetBusEffect
  {"?SetBusEffect@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDII@Z", (void*)&wwisecpp_SE_SetBusEffect_1},  // AK::SoundEngine::SetBusEffect
  {"?SetMixer@SoundEngine@AK@@YA?AW4AKRESULT@@II@Z", (void*)&wwisecpp_SE_SetMixer_0},  // AK::SoundEngine::SetMixer
  {"?SetMixer@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDI@Z", (void*)&wwisecpp_SE_SetMixer_1},  // AK::SoundEngine::SetMixer
  {"?SetObjectObstructionAndOcclusion@SoundEngine@AK@@YA?AW4AKRESULT@@_K0MM@Z", (void*)&wwisecpp_SE_SetObjectObstructionAndOcclusion_0},  // AK::SoundEngine::SetObjectObstructionAndOcclusion
  {"?SetObjectObstructionAndOcclusion@SoundEngine@AK@@YA?AW4AKRESULT@@_KIMM@Z", (void*)&wwisecpp_SE_SetObjectObstructionAndOcclusion_1},  // AK::SoundEngine::SetObjectObstructionAndOcclusion
  {"?SetMultipleObstructionAndOcclusion@SoundEngine@AK@@YA?AW4AKRESULT@@_K0PEAUAkObstructionOcclusionValues@@I@Z", (void*)&wwisecpp_SE_SetMultipleObstructionAndOcclusion_0},  // AK::SoundEngine::SetMultipleObstructionAndOcclusion
  {"?GetSampleRate@SoundEngine@AK@@YAIXZ", (void*)&wwisecpp_SE_GetSampleRate_0},  // AK::SoundEngine::GetSampleRate
  {"?SetVolumeThreshold@SoundEngine@AK@@YA?AW4AKRESULT@@M@Z", (void*)&wwisecpp_SE_SetVolumeThreshold_0},  // AK::SoundEngine::SetVolumeThreshold
  {"?SetMaxNumVoicesLimit@SoundEngine@AK@@YA?AW4AKRESULT@@G@Z", (void*)&wwisecpp_SE_SetMaxNumVoicesLimit_0},  // AK::SoundEngine::SetMaxNumVoicesLimit
  {"?SetPanningRule@SoundEngine@AK@@YA?AW4AKRESULT@@W4AkPanningRule@@_K@Z", (void*)&wwisecpp_SE_SetPanningRule_0},  // AK::SoundEngine::SetPanningRule
  {"?SetPanningRule@SoundEngine@AK@@YA?AW4AKRESULT@@W4AkPanningRule@@I@Z", (void*)&wwisecpp_SE_SetPanningRule_1},  // AK::SoundEngine::SetPanningRule
  {"?GetPanningRule@SoundEngine@AK@@YA?AW4AKRESULT@@AEAW4AkPanningRule@@_K@Z", (void*)&wwisecpp_SE_GetPanningRule_0},  // AK::SoundEngine::GetPanningRule
  {"?GetPanningRule@SoundEngine@AK@@YA?AW4AKRESULT@@AEAW4AkPanningRule@@I@Z", (void*)&wwisecpp_SE_GetPanningRule_1},  // AK::SoundEngine::GetPanningRule
  {"?SetSpeakerAngles@SoundEngine@AK@@YA?AW4AKRESULT@@PEBMIM_K@Z", (void*)&wwisecpp_SE_SetSpeakerAngles_0},  // AK::SoundEngine::SetSpeakerAngles
  {"?GetSpeakerAngles@SoundEngine@AK@@YA?AW4AKRESULT@@PEAMAEAIAEAM_K@Z", (void*)&wwisecpp_SE_GetSpeakerAngles_0},  // AK::SoundEngine::GetSpeakerAngles
  {"?Suspend@SoundEngine@AK@@YA?AW4AKRESULT@@_N0@Z", (void*)&wwisecpp_SE_Suspend_0},  // AK::SoundEngine::Suspend
  {"?WakeupFromSuspend@SoundEngine@AK@@YA?AW4AKRESULT@@I@Z", (void*)&wwisecpp_SE_WakeupFromSuspend_0},  // AK::SoundEngine::WakeupFromSuspend
  {"?WakeupFromSuspend@SoundEngine@AK@@YAXXZ", (void*)&wwisecpp_SE_WakeupFromSuspend_1},  // AK::SoundEngine::WakeupFromSuspend
  {"?GetBufferTick@SoundEngine@AK@@YAIXZ", (void*)&wwisecpp_SE_GetBufferTick_0},  // AK::SoundEngine::GetBufferTick
  {"?GetSampleTick@SoundEngine@AK@@YA_KXZ", (void*)&wwisecpp_SE_GetSampleTick_0},  // AK::SoundEngine::GetSampleTick
  {"?PostEvent@SoundEngine@AK@@YAII_KIP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXIPEAUAkExternalSourceInfo@@I@Z", (void*)&wwisecpp_SE_PostEvent_0},  // AK::SoundEngine::PostEvent
  {"?PostEvent@SoundEngine@AK@@YAIPEBD_KIP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXIPEAUAkExternalSourceInfo@@I@Z", (void*)&wwisecpp_SE_PostEvent_1},  // AK::SoundEngine::PostEvent
  {"?ExecuteActionOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@IW4AkActionOnEventType@12@_KHW4AkCurveInterpolation@@I@Z", (void*)&wwisecpp_SE_ExecuteActionOnEvent_0},  // AK::SoundEngine::ExecuteActionOnEvent
  {"?ExecuteActionOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDW4AkActionOnEventType@12@_KHW4AkCurveInterpolation@@I@Z", (void*)&wwisecpp_SE_ExecuteActionOnEvent_1},  // AK::SoundEngine::ExecuteActionOnEvent
  {"?PostMIDIOnEvent@SoundEngine@AK@@YAII_KPEAUAkMIDIPost@@G_NIP6AXW4AkCallbackType@@PEAUAkCallbackInfo@@@ZPEAXI@Z", (void*)&wwisecpp_SE_PostMIDIOnEvent_0},  // AK::SoundEngine::PostMIDIOnEvent
  {"?StopMIDIOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@I_KI@Z", (void*)&wwisecpp_SE_StopMIDIOnEvent_0},  // AK::SoundEngine::StopMIDIOnEvent
  {"?UnpinEventInStreamCache@SoundEngine@AK@@YA?AW4AKRESULT@@I@Z", (void*)&wwisecpp_SE_UnpinEventInStreamCache_0},  // AK::SoundEngine::UnpinEventInStreamCache
  {"?UnpinEventInStreamCache@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD@Z", (void*)&wwisecpp_SE_UnpinEventInStreamCache_1},  // AK::SoundEngine::UnpinEventInStreamCache
  {"?GetBufferStatusForPinnedEvent@SoundEngine@AK@@YA?AW4AKRESULT@@IAEAMAEA_N@Z", (void*)&wwisecpp_SE_GetBufferStatusForPinnedEvent_0},  // AK::SoundEngine::GetBufferStatusForPinnedEvent
  {"?GetBufferStatusForPinnedEvent@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDAEAMAEA_N@Z", (void*)&wwisecpp_SE_GetBufferStatusForPinnedEvent_1},  // AK::SoundEngine::GetBufferStatusForPinnedEvent
  {"?SeekOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@I_KH_NI@Z", (void*)&wwisecpp_SE_SeekOnEvent_0},  // AK::SoundEngine::SeekOnEvent
  {"?SeekOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD_KH_NI@Z", (void*)&wwisecpp_SE_SeekOnEvent_1},  // AK::SoundEngine::SeekOnEvent
  {"?SeekOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@I_KM_NI@Z", (void*)&wwisecpp_SE_SeekOnEvent_2},  // AK::SoundEngine::SeekOnEvent
  {"?SeekOnEvent@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD_KM_NI@Z", (void*)&wwisecpp_SE_SeekOnEvent_3},  // AK::SoundEngine::SeekOnEvent
  {"?CancelEventCallbackCookie@SoundEngine@AK@@YAXPEAX@Z", (void*)&wwisecpp_SE_CancelEventCallbackCookie_0},  // AK::SoundEngine::CancelEventCallbackCookie
  {"?CancelEventCallbackGameObject@SoundEngine@AK@@YAX_K@Z", (void*)&wwisecpp_SE_CancelEventCallbackGameObject_0},  // AK::SoundEngine::CancelEventCallbackGameObject
  {"?CancelEventCallback@SoundEngine@AK@@YAXI@Z", (void*)&wwisecpp_SE_CancelEventCallback_0},  // AK::SoundEngine::CancelEventCallback
  {"?CancelBankCallbackCookie@SoundEngine@AK@@YAXPEAX@Z", (void*)&wwisecpp_SE_CancelBankCallbackCookie_0},  // AK::SoundEngine::CancelBankCallbackCookie
  {"?GetSourcePlayPosition@SoundEngine@AK@@YA?AW4AKRESULT@@IPEAH_N@Z", (void*)&wwisecpp_SE_GetSourcePlayPosition_0},  // AK::SoundEngine::GetSourcePlayPosition
  {"?GetSourceStreamBuffering@SoundEngine@AK@@YA?AW4AKRESULT@@IAEAHAEA_N@Z", (void*)&wwisecpp_SE_GetSourceStreamBuffering_0},  // AK::SoundEngine::GetSourceStreamBuffering
  {"?StopAll@SoundEngine@AK@@YAX_K@Z", (void*)&wwisecpp_SE_StopAll_0},  // AK::SoundEngine::StopAll
  {"?StopPlayingID@SoundEngine@AK@@YAXIHW4AkCurveInterpolation@@@Z", (void*)&wwisecpp_SE_StopPlayingID_0},  // AK::SoundEngine::StopPlayingID
  {"?ExecuteActionOnPlayingID@SoundEngine@AK@@YAXW4AkActionOnEventType@12@IHW4AkCurveInterpolation@@@Z", (void*)&wwisecpp_SE_ExecuteActionOnPlayingID_0},  // AK::SoundEngine::ExecuteActionOnPlayingID
  {"?SetRandomSeed@SoundEngine@AK@@YAXI@Z", (void*)&wwisecpp_SE_SetRandomSeed_0},  // AK::SoundEngine::SetRandomSeed
  {"?MuteBackgroundMusic@SoundEngine@AK@@YAX_N@Z", (void*)&wwisecpp_SE_MuteBackgroundMusic_0},  // AK::SoundEngine::MuteBackgroundMusic
  {"?GetBackgroundMusicMute@SoundEngine@AK@@YA_NXZ", (void*)&wwisecpp_SE_GetBackgroundMusicMute_0},  // AK::SoundEngine::GetBackgroundMusicMute
  {"?GetBackgroundMusicMute@SoundEngine@AK@@YA?AW4AKRESULT@@AEA_N@Z", (void*)&wwisecpp_SE_GetBackgroundMusicMute_1},  // AK::SoundEngine::GetBackgroundMusicMute
  {"?ClearBanks@SoundEngine@AK@@YA?AW4AKRESULT@@XZ", (void*)&wwisecpp_SE_ClearBanks_0},  // AK::SoundEngine::ClearBanks
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDAEAI@Z", (void*)&wwisecpp_SE_LoadBank_0},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDAEAIW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBank_1},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@I@Z", (void*)&wwisecpp_SE_LoadBank_2},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBank_3},  // AK::SoundEngine::LoadBank
  {"?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIAEAI@Z", (void*)&wwisecpp_SE_LoadBankMemoryView_0},  // AK::SoundEngine::LoadBankMemoryView
  {"?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIAEAIAEAW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBankMemoryView_1},  // AK::SoundEngine::LoadBankMemoryView
  {"?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIAEAI@Z", (void*)&wwisecpp_SE_LoadBankMemoryCopy_0},  // AK::SoundEngine::LoadBankMemoryCopy
  {"?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIAEAIAEAW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBankMemoryCopy_1},  // AK::SoundEngine::LoadBankMemoryCopy
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@PEAX@Z3AEAI@Z", (void*)&wwisecpp_SE_LoadBank_4},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@PEAX@Z3AEAIW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBank_5},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IP6AXIPEBXW43@PEAX@Z2@Z", (void*)&wwisecpp_SE_LoadBank_6},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IP6AXIPEBXW43@PEAX@Z2W4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBank_7},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@HPEAX@Z3AEAI@Z", (void*)&wwisecpp_SE_LoadBank_8},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDP6AXIPEBXW43@HPEAX@Z3AEAIW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBank_9},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IP6AXIPEBXW43@HPEAX@Z2@Z", (void*)&wwisecpp_SE_LoadBank_10},  // AK::SoundEngine::LoadBank
  {"?LoadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IP6AXIPEBXW43@HPEAX@Z2W4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBank_11},  // AK::SoundEngine::LoadBank
  {"?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@PEAX@Z2AEAI@Z", (void*)&wwisecpp_SE_LoadBankMemoryView_2},  // AK::SoundEngine::LoadBankMemoryView
  {"?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@PEAX@Z2AEAIAEAW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBankMemoryView_3},  // AK::SoundEngine::LoadBankMemoryView
  {"?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@PEAX@Z2AEAI@Z", (void*)&wwisecpp_SE_LoadBankMemoryCopy_2},  // AK::SoundEngine::LoadBankMemoryCopy
  {"?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@PEAX@Z2AEAIAEAW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBankMemoryCopy_3},  // AK::SoundEngine::LoadBankMemoryCopy
  {"?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@HPEAX@Z2AEAI@Z", (void*)&wwisecpp_SE_LoadBankMemoryView_4},  // AK::SoundEngine::LoadBankMemoryView
  {"?LoadBankMemoryView@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@HPEAX@Z2AEAIAEAW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBankMemoryView_5},  // AK::SoundEngine::LoadBankMemoryView
  {"?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@HPEAX@Z2AEAI@Z", (void*)&wwisecpp_SE_LoadBankMemoryCopy_4},  // AK::SoundEngine::LoadBankMemoryCopy
  {"?LoadBankMemoryCopy@SoundEngine@AK@@YA?AW4AKRESULT@@PEBXIP6AXI0W43@HPEAX@Z2AEAIAEAW4AkBankType@@@Z", (void*)&wwisecpp_SE_LoadBankMemoryCopy_5},  // AK::SoundEngine::LoadBankMemoryCopy
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDPEBX@Z", (void*)&wwisecpp_SE_UnloadBank_0},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IPEBX@Z", (void*)&wwisecpp_SE_UnloadBank_1},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDPEBXW4AkBankType@@@Z", (void*)&wwisecpp_SE_UnloadBank_2},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IPEBXW4AkBankType@@@Z", (void*)&wwisecpp_SE_UnloadBank_3},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDPEBXP6AXI1W43@PEAX@Z3@Z", (void*)&wwisecpp_SE_UnloadBank_4},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IPEBXP6AXI0W43@PEAX@Z2@Z", (void*)&wwisecpp_SE_UnloadBank_5},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDPEBXP6AXI1W43@PEAX@Z3W4AkBankType@@@Z", (void*)&wwisecpp_SE_UnloadBank_6},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IPEBXP6AXI0W43@PEAX@Z2W4AkBankType@@@Z", (void*)&wwisecpp_SE_UnloadBank_7},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDPEBXP6AXI1W43@HPEAX@Z3@Z", (void*)&wwisecpp_SE_UnloadBank_8},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IPEBXP6AXI0W43@HPEAX@Z2@Z", (void*)&wwisecpp_SE_UnloadBank_9},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@PEBDPEBXP6AXI1W43@HPEAX@Z3W4AkBankType@@@Z", (void*)&wwisecpp_SE_UnloadBank_10},  // AK::SoundEngine::UnloadBank
  {"?UnloadBank@SoundEngine@AK@@YA?AW4AKRESULT@@IPEBXP6AXI0W43@HPEAX@Z2W4AkBankType@@@Z", (void*)&wwisecpp_SE_UnloadBank_11},  // AK::SoundEngine::UnloadBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEBDW4AkBankContent@12@@Z", (void*)&wwisecpp_SE_PrepareBank_0},  // AK::SoundEngine::PrepareBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@IW4AkBankContent@12@@Z", (void*)&wwisecpp_SE_PrepareBank_1},  // AK::SoundEngine::PrepareBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEBDW4AkBankContent@12@W4AkBankType@@@Z", (void*)&wwisecpp_SE_PrepareBank_2},  // AK::SoundEngine::PrepareBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@IW4AkBankContent@12@W4AkBankType@@@Z", (void*)&wwisecpp_SE_PrepareBank_3},  // AK::SoundEngine::PrepareBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEBDP6AXIPEBXW43@PEAX@Z4W4AkBankContent@12@W4AkBankType@@@Z", (void*)&wwisecpp_SE_PrepareBank_4},  // AK::SoundEngine::PrepareBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@IP6AXIPEBXW43@PEAX@Z3W4AkBankContent@12@W4AkBankType@@@Z", (void*)&wwisecpp_SE_PrepareBank_5},  // AK::SoundEngine::PrepareBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEBDP6AXIPEBXW43@HPEAX@Z4W4AkBankContent@12@W4AkBankType@@@Z", (void*)&wwisecpp_SE_PrepareBank_6},  // AK::SoundEngine::PrepareBank
  {"?PrepareBank@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@IP6AXIPEBXW43@HPEAX@Z3W4AkBankContent@12@W4AkBankType@@@Z", (void*)&wwisecpp_SE_PrepareBank_7},  // AK::SoundEngine::PrepareBank
  {"?PrepareEvent@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEAPEBDI@Z", (void*)&wwisecpp_SE_PrepareEvent_0},  // AK::SoundEngine::PrepareEvent
  {"?PrepareEvent@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEAII@Z", (void*)&wwisecpp_SE_PrepareEvent_1},  // AK::SoundEngine::PrepareEvent
  {"?PrepareEvent@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEAPEBDIP6AXIPEBXW43@PEAX@Z4@Z", (void*)&wwisecpp_SE_PrepareEvent_2},  // AK::SoundEngine::PrepareEvent
  {"?PrepareEvent@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEAIIP6AXIPEBXW43@PEAX@Z4@Z", (void*)&wwisecpp_SE_PrepareEvent_3},  // AK::SoundEngine::PrepareEvent
  {"?PrepareEvent@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEAPEBDIP6AXIPEBXW43@HPEAX@Z4@Z", (void*)&wwisecpp_SE_PrepareEvent_4},  // AK::SoundEngine::PrepareEvent
  {"?PrepareEvent@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@PEAIIP6AXIPEBXW43@HPEAX@Z4@Z", (void*)&wwisecpp_SE_PrepareEvent_5},  // AK::SoundEngine::PrepareEvent
  {"?ClearPreparedEvents@SoundEngine@AK@@YA?AW4AKRESULT@@XZ", (void*)&wwisecpp_SE_ClearPreparedEvents_0},  // AK::SoundEngine::ClearPreparedEvents
  {"?SetMedia@SoundEngine@AK@@YA?AW4AKRESULT@@PEAUAkSourceSettings@@I@Z", (void*)&wwisecpp_SE_SetMedia_0},  // AK::SoundEngine::SetMedia
  {"?UnsetMedia@SoundEngine@AK@@YA?AW4AKRESULT@@PEAUAkSourceSettings@@I@Z", (void*)&wwisecpp_SE_UnsetMedia_0},  // AK::SoundEngine::UnsetMedia
  {"?TryUnsetMedia@SoundEngine@AK@@YA?AW4AKRESULT@@PEAUAkSourceSettings@@IPEAW43@@Z", (void*)&wwisecpp_SE_TryUnsetMedia_0},  // AK::SoundEngine::TryUnsetMedia
  {"?PrepareGameSyncs@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@W4AkGroupType@@PEBDPEAPEBDI@Z", (void*)&wwisecpp_SE_PrepareGameSyncs_0},  // AK::SoundEngine::PrepareGameSyncs
  {"?PrepareGameSyncs@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@W4AkGroupType@@IPEAII@Z", (void*)&wwisecpp_SE_PrepareGameSyncs_1},  // AK::SoundEngine::PrepareGameSyncs
  {"?PrepareGameSyncs@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@W4AkGroupType@@PEBDPEAPEBDIP6AXIPEBXW43@PEAX@Z6@Z", (void*)&wwisecpp_SE_PrepareGameSyncs_2},  // AK::SoundEngine::PrepareGameSyncs
  {"?PrepareGameSyncs@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@W4AkGroupType@@IPEAIIP6AXIPEBXW43@PEAX@Z5@Z", (void*)&wwisecpp_SE_PrepareGameSyncs_3},  // AK::SoundEngine::PrepareGameSyncs
  {"?PrepareGameSyncs@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@W4AkGroupType@@PEBDPEAPEBDIP6AXIPEBXW43@HPEAX@Z6@Z", (void*)&wwisecpp_SE_PrepareGameSyncs_4},  // AK::SoundEngine::PrepareGameSyncs
  {"?PrepareGameSyncs@SoundEngine@AK@@YA?AW4AKRESULT@@W4PreparationType@12@W4AkGroupType@@IPEAIIP6AXIPEBXW43@HPEAX@Z5@Z", (void*)&wwisecpp_SE_PrepareGameSyncs_5},  // AK::SoundEngine::PrepareGameSyncs
  {"?StartOutputCapture@SoundEngine@AK@@YA?AW4AKRESULT@@PEB_W@Z", (void*)&wwisecpp_SE_StartOutputCapture_0},  // AK::SoundEngine::StartOutputCapture
  {"?StopOutputCapture@SoundEngine@AK@@YA?AW4AKRESULT@@XZ", (void*)&wwisecpp_SE_StopOutputCapture_0},  // AK::SoundEngine::StopOutputCapture
  {"?AddOutputCaptureMarker@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD@Z", (void*)&wwisecpp_SE_AddOutputCaptureMarker_0},  // AK::SoundEngine::AddOutputCaptureMarker
  {"?GetRTPCValue@Query@SoundEngine@AK@@YA?AW4AKRESULT@@PEBD_KIAEAMAEAW4RTPCValue_type@123@@Z", (void*)&wwisecpp_Q_GetRTPCValue_0},  // AK::SoundEngine::Query::GetRTPCValue
  {"?GetState@Query@SoundEngine@AK@@YA?AW4AKRESULT@@IAEAI@Z", (void*)&wwisecpp_Q_GetState_0},  // AK::SoundEngine::Query::GetState
  {"?GetSwitch@Query@SoundEngine@AK@@YA?AW4AKRESULT@@I_KAEAI@Z", (void*)&wwisecpp_Q_GetSwitch_0},  // AK::SoundEngine::Query::GetSwitch
  {"?GetPosition@Query@SoundEngine@AK@@YA?AW4AKRESULT@@_KAEAUAkSoundPosition@@@Z", (void*)&wwisecpp_Q_GetPosition_0},  // AK::SoundEngine::Query::GetPosition
  {"?GetEventIDFromPlayingID@Query@SoundEngine@AK@@YAII@Z", (void*)&wwisecpp_Q_GetEventIDFromPlayingID_0},  // AK::SoundEngine::Query::GetEventIDFromPlayingID
  {"?Init@MemoryMgr@AK@@YA?AW4AKRESULT@@PEAUAkMemSettings@@@Z", (void*)&wwisecpp_MM_Init_0},  // AK::MemoryMgr::Init
  {"?GetDefaultSettings@MemoryMgr@AK@@YAXAEAUAkMemSettings@@@Z", (void*)&wwisecpp_MM_GetDefaultSettings_0},  // AK::MemoryMgr::GetDefaultSettings
  {"?Term@MemoryMgr@AK@@YAXXZ", (void*)&wwisecpp_MM_Term_0},  // AK::MemoryMgr::Term
  {"?IsInitialized@MemoryMgr@AK@@YA_NXZ", (void*)&wwisecpp_MM_IsInitialized_0},  // AK::MemoryMgr::IsInitialized
  {"?InitForThread@MemoryMgr@AK@@YAXXZ", (void*)&wwisecpp_MM_InitForThread_0},  // AK::MemoryMgr::InitForThread
  {"?TermForThread@MemoryMgr@AK@@YAXXZ", (void*)&wwisecpp_MM_TermForThread_0},  // AK::MemoryMgr::TermForThread
  {"?TrimForThread@MemoryMgr@AK@@YAXXZ", (void*)&wwisecpp_MM_TrimForThread_0},  // AK::MemoryMgr::TrimForThread
  {"?Malloc@MemoryMgr@AK@@YAPEAXH_K@Z", (void*)&wwisecpp_MM_Malloc_0},  // AK::MemoryMgr::Malloc
  {"?Free@MemoryMgr@AK@@YAXHPEAX@Z", (void*)&wwisecpp_MM_Free_0},  // AK::MemoryMgr::Free
  {"?Realloc@MemoryMgr@AK@@YAPEAXHPEAX_K@Z", (void*)&wwisecpp_MM_Realloc_0},  // AK::MemoryMgr::Realloc
  {"?Malign@MemoryMgr@AK@@YAPEAXH_KI@Z", (void*)&wwisecpp_MM_Malign_0},  // AK::MemoryMgr::Malign
  {"?dMalloc@MemoryMgr@AK@@YAPEAXH_KPEBDI@Z", (void*)&wwisecpp_MM_dMalloc_0},  // AK::MemoryMgr::dMalloc
  {"?dRealloc@MemoryMgr@AK@@YAPEAXHPEAX_KPEBDI@Z", (void*)&wwisecpp_MM_dRealloc_0},  // AK::MemoryMgr::dRealloc
  {"?dMalign@MemoryMgr@AK@@YAPEAXH_KIPEBDI@Z", (void*)&wwisecpp_MM_dMalign_0},  // AK::MemoryMgr::dMalign
  {"?CreatePool@MemoryMgr@AK@@YAHPEBDIIII@Z", (void*)&wwisecpp_MM_CreatePool_0},  // AK::MemoryMgr::CreatePool
  {"?DestroyPool@MemoryMgr@AK@@YA?AW4AKRESULT@@H@Z", (void*)&wwisecpp_MM_DestroyPool_0},  // AK::MemoryMgr::DestroyPool
  {"?GetMaxPools@MemoryMgr@AK@@YAIXZ", (void*)&wwisecpp_MM_GetMaxPools_0},  // AK::MemoryMgr::GetMaxPools
  {"?GetNumPools@MemoryMgr@AK@@YAIXZ", (void*)&wwisecpp_MM_GetNumPools_0},  // AK::MemoryMgr::GetNumPools
  {"?SetPoolName@MemoryMgr@AK@@YA?AW4AKRESULT@@HPEBD@Z", (void*)&wwisecpp_MM_SetPoolName_0},  // AK::MemoryMgr::SetPoolName
  {"?GetPoolName@MemoryMgr@AK@@YAPEBDH@Z", (void*)&wwisecpp_MM_GetPoolName_0},  // AK::MemoryMgr::GetPoolName
  {"?DumpPoolInfo@MemoryMgr@AK@@YAXH@Z", (void*)&wwisecpp_MM_DumpPoolInfo_0},  // AK::MemoryMgr::DumpPoolInfo
  {"?DumpPoolInfoAll@MemoryMgr@AK@@YAXXZ", (void*)&wwisecpp_MM_DumpPoolInfoAll_0},  // AK::MemoryMgr::DumpPoolInfoAll
  {"?DumpToFile@MemoryMgr@AK@@YA?AW4AKRESULT@@PEB_W@Z", (void*)&wwisecpp_MM_DumpToFile_0},  // AK::MemoryMgr::DumpToFile
  {"?Create@StreamMgr@AK@@YAPEAVIAkStreamMgr@2@AEBUAkStreamMgrSettings@@@Z", (void*)&wwisecpp_SM_Create_0},  // AK::StreamMgr::Create
  {"?GetDefaultSettings@StreamMgr@AK@@YAXAEAUAkStreamMgrSettings@@@Z", (void*)&wwisecpp_SM_GetDefaultSettings_0},  // AK::StreamMgr::GetDefaultSettings
  {"?Destroy@StreamMgr@AK@@YAXXZ", (void*)&wwisecpp_SM_Destroy_0},  // AK::StreamMgr::Destroy
  {"?SetCurrentLanguage@StreamMgr@AK@@YA?AW4AKRESULT@@PEB_W@Z", (void*)&wwisecpp_SM_SetCurrentLanguage_0},  // AK::StreamMgr::SetCurrentLanguage
  {"?SetFileLocationResolver@StreamMgr@AK@@YA?AW4AKRESULT@@PEAVIAkFileLocationResolver@12@@Z", (void*)&wwisecpp_SM_SetFileLocationResolver_0},  // AK::StreamMgr::SetFileLocationResolver
  {"?GetFileLocationResolver@StreamMgr@AK@@YAPEAVIAkFileLocationResolver@12@XZ", (void*)&wwisecpp_SM_GetFileLocationResolver_0},  // AK::StreamMgr::GetFileLocationResolver
  {"?Init@MusicEngine@AK@@YA?AW4AKRESULT@@PEBUAkMusicSettings@@@Z", (void*)&wwisecpp_ME_Init_0},  // AK::MusicEngine::Init
  {"?Init@MusicEngine@AK@@YA?AW4AKRESULT@@PEAUAkMusicSettings@@@Z", (void*)&wwisecpp_ME_Init_1},  // AK::MusicEngine::Init
  {"?Term@MusicEngine@AK@@YAXXZ", (void*)&wwisecpp_ME_Term_0},  // AK::MusicEngine::Term
  {"?GetDefaultInitSettings@MusicEngine@AK@@YAXAEAUAkMusicSettings@@@Z", (void*)&wwisecpp_ME_GetDefaultInitSettings_0},  // AK::MusicEngine::GetDefaultInitSettings
  {"?Suspend@SoundEngine@AK@@YAX_N0@Z", (void*)&wwisecpp_SE_Suspend_1},  // AK::SoundEngine::Suspend
  {"?SetFileLocationResolver@StreamMgr@AK@@YAXPEAVIAkFileLocationResolver@12@@Z", (void*)&wwisecpp_SM_SetFileLocationResolver_1},  // AK::StreamMgr::SetFileLocationResolver
};

static const trt_named_fn k_wwise_fns[] = {
  {"AK_MemoryMgr_Init", (void*)&wwise_AK_MemoryMgr_Init},
  {"AK_MemoryMgr_Term", (void*)&wwise_AK_MemoryMgr_Term},
  {"AK_MemoryMgr_Malloc", (void*)&wwise_AK_MemoryMgr_Malloc},
  {"AK_MemoryMgr_Free", (void*)&wwise_AK_MemoryMgr_Free},
  {"AK_StreamMgr_Create", (void*)&wwise_AK_StreamMgr_Create},
  {"AK_StreamMgr_SetCurrentLanguage", (void*)&wwise_AK_StreamMgr_SetCurrentLanguage},
  {"AK_StreamMgr_SetBasePath", (void*)&wwise_AK_StreamMgr_SetBasePath},
  {"AK_SoundEngine_Init", (void*)&wwise_AK_SoundEngine_Init},
  {"AK_SoundEngine_Term", (void*)&wwise_AK_SoundEngine_Term},
  {"AK_SoundEngine_IsInitialized", (void*)&wwise_AK_SoundEngine_IsInitialized},
  {"AK_SoundEngine_RenderAudio", (void*)&wwise_AK_SoundEngine_RenderAudio},
  {"AK_SoundEngine_GetDefaultInitSettings", (void*)&wwise_AK_SoundEngine_GetDefaultInitSettings},
  {"AK_SoundEngine_GetDefaultPlatformInitSettings", (void*)&wwise_AK_SoundEngine_GetDefaultPlatformInitSettings},
  {"AK_SoundEngine_RegisterGameObj", (void*)&wwise_AK_SoundEngine_RegisterGameObj},
  {"AK_SoundEngine_UnregisterGameObj", (void*)&wwise_AK_SoundEngine_UnregisterGameObj},
  {"AK_SoundEngine_UnregisterAllGameObj", (void*)&wwise_AK_SoundEngine_UnregisterAllGameObj},
  {"AK_SoundEngine_SetPosition", (void*)&wwise_AK_SoundEngine_SetPosition},
  {"AK_SoundEngine_SetDefaultListeners", (void*)&wwise_AK_SoundEngine_SetDefaultListeners},
  {"AK_SoundEngine_LoadBank", (void*)&wwise_AK_SoundEngine_LoadBank},
  {"AK_SoundEngine_LoadBankMemoryView", (void*)&wwise_AK_SoundEngine_LoadBankMemoryView},
  {"AK_SoundEngine_LoadBankMemoryCopy", (void*)&wwise_AK_SoundEngine_LoadBankMemoryView},
  {"AK_SoundEngine_LoadBankID", (void*)&wwise_AK_SoundEngine_LoadBankID},
  {"AK_SoundEngine_UnloadBank", (void*)&wwise_AK_SoundEngine_UnloadBank},
  {"AK_SoundEngine_UnloadBankID", (void*)&wwise_AK_SoundEngine_UnloadBankID},
  {"AK_SoundEngine_ClearBanks", (void*)&wwise_AK_SoundEngine_ClearBanks},
  {"AK_SoundEngine_PostEvent", (void*)&wwise_AK_SoundEngine_PostEvent},
  {"AK_SoundEngine_PostEventID", (void*)&wwise_AK_SoundEngine_PostEventID},
  {"AK_SoundEngine_StopAll", (void*)&wwise_AK_SoundEngine_StopAll},
  {"AK_SoundEngine_StopPlayingID", (void*)&wwise_AK_SoundEngine_StopPlayingID},
  {"AK_SoundEngine_SetRTPCValue", (void*)&wwise_AK_SoundEngine_SetRTPCValue},
  {"AK_SoundEngine_SetRTPCValueID", (void*)&wwise_AK_SoundEngine_SetRTPCValueID},
  {"AK_SoundEngine_SetState", (void*)&wwise_AK_SoundEngine_SetState},
  {"AK_SoundEngine_SetStateID", (void*)&wwise_AK_SoundEngine_SetStateID},
  {"AK_SoundEngine_SetSwitch", (void*)&wwise_AK_SoundEngine_SetSwitch},
  {"AK_SoundEngine_SetSwitchID", (void*)&wwise_AK_SoundEngine_SetSwitchID},
  {"AK_SoundEngine_SetGameObjectOutputBusVolume", (void*)&wwise_AK_SoundEngine_SetGameObjectOutputBusVolume},
  {"AK_MusicEngine_Init", (void*)&wwise_AK_MusicEngine_Init},
  {"AK_MusicEngine_Term", (void*)&wwise_AK_MusicEngine_Term},
  {"AK_MusicEngine_GetDefaultInitSettings", (void*)&wwise_AK_MusicEngine_GetDefaultInitSettings},
  {"AK_SoundEngine_GetIDFromString", (void*)&wwise_AK_SoundEngine_GetIDFromString},
  // Unity Wwise integration P/Invoke surface. The managed AkSoundEngine
  // binding imports these C entry points by name (EntryPoint = "CSharp_*")
  // rather than the MSVC-mangled AK::SoundEngine::* names, so every
  // high-frequency game-facing call is mirrored onto the same C impls above.
  // String-keyed and ID-keyed variants are both present because the managed
  // API exposes both spellings (e.g. PostEvent(string)/PostEvent(AkUniqueID)).
  {"CSharp_Init", (void*)&wwise_AK_SoundEngine_Init},
  {"CSharp_Term", (void*)&wwise_AK_SoundEngine_Term},
  {"CSharp_IsInitialized", (void*)&wwise_AK_SoundEngine_IsInitialized},
  {"CSharp_RenderAudio", (void*)&wwise_AK_SoundEngine_RenderAudio},
  {"CSharp_GetDefaultInitSettings", (void*)&wwise_AK_SoundEngine_GetDefaultInitSettings},
  {"CSharp_GetDefaultPlatformInitSettings", (void*)&wwise_AK_SoundEngine_GetDefaultPlatformInitSettings},
  {"CSharp_GetIDFromString", (void*)&wwise_AK_SoundEngine_GetIDFromString},
  {"CSharp_GetBankIDFromString", (void*)&wwise_AK_SoundEngine_GetIDFromString},
  {"CSharp_RegisterGameObj", (void*)&wwise_AK_SoundEngine_RegisterGameObj},
  {"CSharp_UnregisterGameObj", (void*)&wwise_AK_SoundEngine_UnregisterGameObj},
  {"CSharp_UnregisterAllGameObj", (void*)&wwise_AK_SoundEngine_UnregisterAllGameObj},
  {"CSharp_SetPosition", (void*)&wwise_AK_SoundEngine_SetPosition},
  {"CSharp_SetDefaultListeners", (void*)&wwise_AK_SoundEngine_SetDefaultListeners},
  {"CSharp_LoadBank", (void*)&wwise_AK_SoundEngine_LoadBank},
  {"CSharp_LoadBankID", (void*)&wwise_AK_SoundEngine_LoadBankID},
  {"CSharp_LoadBankMemoryView", (void*)&wwise_AK_SoundEngine_LoadBankMemoryView},
  {"CSharp_LoadBankMemoryCopy", (void*)&wwise_AK_SoundEngine_LoadBankMemoryView},
  {"CSharp_UnloadBank", (void*)&wwise_AK_SoundEngine_UnloadBank},
  {"CSharp_UnloadBankID", (void*)&wwise_AK_SoundEngine_UnloadBankID},
  {"CSharp_ClearBanks", (void*)&wwise_AK_SoundEngine_ClearBanks},
  {"CSharp_PostEvent", (void*)&wwise_AK_SoundEngine_PostEvent},
  {"CSharp_PostEventID", (void*)&wwise_AK_SoundEngine_PostEventID},
  {"CSharp_StopAll", (void*)&wwise_CSharp_StopAll},
  {"CSharp_StopPlayingID", (void*)&wwise_AK_SoundEngine_StopPlayingID},
  {"CSharp_SetRTPCValue", (void*)&wwise_AK_SoundEngine_SetRTPCValue},
  {"CSharp_SetRTPCValueID", (void*)&wwise_AK_SoundEngine_SetRTPCValueID},
  {"CSharp_SetState", (void*)&wwise_AK_SoundEngine_SetState},
  {"CSharp_SetStateID", (void*)&wwise_AK_SoundEngine_SetStateID},
  {"CSharp_SetSwitch", (void*)&wwise_AK_SoundEngine_SetSwitch},
  {"CSharp_SetSwitchID", (void*)&wwise_AK_SoundEngine_SetSwitchID},
  {"CSharp_SetGameObjectOutputBusVolume", (void*)&wwise_AK_SoundEngine_SetGameObjectOutputBusVolume},
};

int trt_bridge_register_wwise(void) {
  static const char* const k_dlls[] = {
    "AkSoundEngine.dll",
    "AkSoundEngineP.dll",
    "AkMemoryMgr.dll",
    "AkStreamMgr.dll",
    "AkMusicEngine.dll",
    "AK::SoundEngine.dll",
  };
  for (size_t i = 0; i < sizeof(k_dlls) / sizeof(k_dlls[0]); ++i) {
    trt_module_register(k_dlls[i], TRT_ROUTE_BUILTIN, k_wwise_fns,
                        static_cast<u32>(sizeof(k_wwise_fns) / sizeof(k_wwise_fns[0])));
    trt_module_register(k_dlls[i], TRT_ROUTE_BUILTIN, k_wwise_cpp_fns,
                        static_cast<u32>(sizeof(k_wwise_cpp_fns) /
                                         sizeof(k_wwise_cpp_fns[0])));
  }
  char line[192];
  snprintf(line, sizeof(line),
           "wwise: registered %u C/CSharp + %u C++ mangled names on %u "
           "module names",
           static_cast<u32>(sizeof(k_wwise_fns) / sizeof(k_wwise_fns[0])),
           static_cast<u32>(sizeof(k_wwise_cpp_fns) /
                            sizeof(k_wwise_cpp_fns[0])),
           static_cast<u32>(sizeof(k_dlls) / sizeof(k_dlls[0])));
  trt_core_log(line);
  return 0;
}

}  // extern "C"
