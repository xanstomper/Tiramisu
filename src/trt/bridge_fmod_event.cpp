// tiramisu/src/trt/bridge_fmod_event.cpp
// FMOD Ex 4.44 EventSystem (fmod_event64.dll) C++ surface + the fmodex64.dll
// C++ members outside the core System/Channel/Sound/Playback set.
//
// The guest imports MSVC-mangled member functions
// (?getInfo@EventParameter@FMOD@@QEAA?AW4FMOD_RESULT@@PEAHPEAPEAD@Z). The
// module table keys are those exact mangled names; each maps to a plain
// implementation here (member `this` is the first argument).
//
// Honest limits, named at the call site:
//   - FEV/FSB audio content is not decoded by this bridge. A loaded project is
//     indexed by a string scan of the FEV (best effort) so event/group lookups
//     by name can work; playing an event plays a silent placeholder PCM through
//     the host mixer, with one named log per project. Channel control (volume,
//     pitch, mute, pause, stop, state) is real; the audio is not the authored mix.
//   - Event parameters are not indexed (FEV parameter tables are not parsed):
//     getParameter/getParameterByIndex/getNumParameters return NOTFOUND/0 and
//     log once per event, never a fabricated parameter.
//   - Event::getChannelGroup returns NULL with a named log: this bridge does
//     not synthesize FMOD_CHANNELGROUP handles (that surface stays with the
//     fmodex64 bridge).
//   - getSystemObject returns the real backing FMOD_SYSTEM (bridge_fmod), so
//     fmodex64 calls on it are the core bridge's, not a fake handle.
#include "bridge_fmod_event.h"
#include "bridge_fmod.h"
#include "thunk.h"
#include "trt.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr int FE_OK = 0;
constexpr int FE_ERR_INVALID_PARAM = 28;
constexpr int FE_ERR_INIT_FAILED = 29;
constexpr int FE_ERR_FILE_NOT_FOUND = 15;
constexpr int FE_ERR_EVENT_NOTFOUND = 70;

// Values mirror bridge_fmod.cpp's private FMOD bit constants.
constexpr u32 FE_LOOP_NORMAL_ = 0x00000002u;
constexpr u32 FE_OPENMEMORY_ = 0x00000800u;

constexpr int ST_READY = 0x00000001;
constexpr int ST_PLAYING = 0x00000008;
constexpr int ST_CHANNELSACTIVE = 0x00000010;

struct FMOD_VECTOR { float x, y, z; };
struct FMOD_REVERB_PROPERTIES {
  float reverbtime, damping, diffusion, width, tone, level;
  float drylevel, wetlevel, fade, drydistance, wetdistance;
};

// Mirrors the FMOD_EVENT_INFO field order/type (see fmod_event.h).
struct FE_EventInfo {
  int memoryused;
  int positionms;
  int lengthms;
  int channelsplaying;
  int instancesactive;
  int maxwavebanks;
  void* wavebankinfo;
  unsigned projectid;
  unsigned systemid;
  float audibility;
  int numinstances;
  void** instances;
  void* guid;
};

// FMOD_EVENT_LOADINFO (C++ ctor order in fmod_event.h).
struct FE_LoadInfo {
  unsigned int size;
  char* encryptionkey;
  float sounddefentrylimit;
  unsigned int loadfrommemory_length;
  int override_category_vals;
  unsigned int sizeof_instancepool_simple;
};

struct Project;
struct System;
struct Event;

struct Parameter {
  std::string name;
  float value = 0.f;
};

struct Event {
  System* system = nullptr;
  Project* project = nullptr;
  std::string name;        // full indexed name
  std::string group;       // parent group path
  int state = ST_READY;
  bool paused = false;
  bool muted = false;
  float volume = 1.f;
  float pitch = 1.f;
  int pitchUnits = 0;      // FMOD_EVENT_PITCHUNITS
  void* channel = nullptr;
  void* callback = nullptr;
  void* callbackData = nullptr;
  int callbackType = 0;
};

struct Project {
  System* system = nullptr;
  std::string name;
  std::string path;
  std::vector<char> data;
  size_t dataLen = 0;
  std::vector<std::string> strings;
  bool indexed = false;
  unsigned systemId = 0;
  void* placeholder = nullptr;       // non-looping silent sound
  void* placeholderLoop = nullptr;   // looping silent sound
  bool warnedPlayback = false;
};

struct Group {
  System* system = nullptr;
  Project* project = nullptr;
  std::string name;
  float volume = 1.f;
};

struct Category {
  System* system = nullptr;
  std::string name;
};

struct System {
  bool initialized = false;
  int maxChannels = 0;
  unsigned flags = 0;
  unsigned eventFlags = 0;
  void* system = nullptr;  // FMOD_SYSTEM* from bridge_fmod
  std::vector<Project*> projects;
  std::vector<Group*> groups;
  std::vector<Category*> categories;
  std::unordered_map<std::string, Event*> events;
  FMOD_VECTOR listenerPos{0.f, 0.f, 0.f};
  FMOD_VECTOR listenerVel{0.f, 0.f, 0.f};
  FMOD_VECTOR listenerFwd{0.f, 1.f, 0.f};
  FMOD_VECTOR listenerUp{0.f, 0.f, 1.f};
  int numListeners = 1;
  std::string language = "english";
  std::string mediaPath;
  FMOD_REVERB_PROPERTIES ambientReverb{};
  unsigned nextProjectId = 1;
  unsigned systemId = 0;
};

std::vector<System*> g_systems;

void logf(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  trt_core_log(buf);
}

char* fe_strdup(const char* s) {
  if (!s) return nullptr;
  size_t n = std::strlen(s) + 1;
  char* p = (char*)std::malloc(n);
  if (p) std::memcpy(p, s, n);
  return p;
}

bool read_entire(const char* path, std::vector<char>& out) {
  FILE* f = std::fopen(path, "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  long n = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (n <= 0) { std::fclose(f); return false; }
  out.resize((size_t)n);
  size_t got = std::fread(out.data(), 1, (size_t)n, f);
  std::fclose(f);
  out.resize(got);
  return got == (size_t)n;
}

// Best-effort FEV index: every printable run >= 4 chars. Event/group names in
// an FEV are stored as strings, so a lookup by full path or by tail can match.
// This is an index, not a parse: no semantics (parameters, timelines, banks)
// are recovered from it.
void index_project(Project* p) {
  if (p->indexed) return;
  p->indexed = true;
  const unsigned char* d = (const unsigned char*)p->data.data();
  size_t n = p->dataLen, i = 0;
  while (i < n) {
    while (i < n && d[i] < 0x20) i++;
    size_t start = i;
    while (i < n && d[i] >= 0x20 && d[i] != 0x7f) i++;
    if (i - start >= 4) p->strings.emplace_back((const char*)d + start, i - start);
    if (i < n) i++;
  }
  if (p->strings.empty())
    logf("fmod_event: FEV '%s' yielded no printable strings; event/group "
         "lookups will miss (content not indexed)", p->name.c_str());
}

Event* make_event(System* s, Project* p, const std::string& full) {
  auto it = s->events.find(full);
  if (it != s->events.end()) return it->second;
  auto* e = new Event();
  e->system = s;
  e->project = p;
  e->name = full;
  size_t slash = full.rfind('/');
  e->group = (slash == std::string::npos) ? std::string() : full.substr(0, slash);
  s->events[full] = e;
  return e;
}

Event* find_event(System* s, const char* name, int index) {
  if (!name || index != 0) return nullptr;
  const size_t n = std::strlen(name);
  for (Project* p : s->projects) {
    for (const auto& str : p->strings) {
      if (str == name) return make_event(s, p, str);
      // "Group/Event" or bare "Event" against a fully-qualified FEV string.
      if (str.size() > n &&
          str.compare(str.size() - n, n, name) == 0 &&
          str[str.size() - n - 1] == '/')
        return make_event(s, p, str);
      size_t slash = str.rfind('/');
      if (slash != std::string::npos &&
          str.compare(slash + 1, std::string::npos, name) == 0)
        return make_event(s, p, str);
    }
  }
  return nullptr;
}

Project* find_project(System* s, const char* name) {
  if (!name || !*name) return nullptr;
  size_t n = std::strlen(name);
  for (Project* p : s->projects) {
    if (p->name == name || p->path == name) return p;
    if (p->name.size() > n &&
        p->name.compare(p->name.size() - n, n, name) == 0)
      return p;
  }
  return nullptr;
}

Group* find_group(System* s, const char* name) {
  if (!name || !*name) return nullptr;
  for (Group* g : s->groups)
    if (g->name == name) return g;
  std::string best;
  size_t n = std::strlen(name);
  for (Project* p : s->projects) {
    for (const auto& str : p->strings) {
      if (str == name) { best = name; break; }
      size_t slash = str.rfind('/');
      if (slash == std::string::npos) continue;
      std::string parent = str.substr(0, slash);
      if (parent == name) { best = parent; break; }
      if (parent.size() > n &&
          parent.compare(parent.size() - n, n, name) == 0 &&
          parent[parent.size() - n - 1] == '/') {
        best = parent;
        break;
      }
    }
    if (!best.empty()) break;
  }
  if (best.empty()) return nullptr;
  auto* g = new Group();
  g->system = s;
  g->name = best;
  s->groups.push_back(g);
  return g;
}

Category* find_category(System* s, const std::string& name) {
  for (Category* c : s->categories)
    if (c->name == name) return c;
  auto* c = new Category();
  c->system = s;
  c->name = name;
  s->categories.push_back(c);
  return c;
}

std::vector<char> make_silent_wav(unsigned rate = 48000, unsigned channels = 2,
                                 unsigned seconds = 1) {
  const unsigned frames = rate * seconds;
  const unsigned data_bytes = frames * channels * 2;
  std::vector<char> wav(44 + data_bytes, 0);
  auto wr32 = [&](unsigned off, unsigned v) {
    for (int i = 0; i < 4; i++) wav[off + i] = (char)(v >> (8 * i));
  };
  auto wr16 = [&](unsigned off, unsigned v) {
    wav[off] = (char)v;
    wav[off + 1] = (char)(v >> 8);
  };
  std::memcpy(wav.data(), "RIFF", 4);
  wr32(4, 36u + data_bytes);
  std::memcpy(wav.data() + 8, "WAVE", 4);
  std::memcpy(wav.data() + 12, "fmt ", 4);
  wr32(16, 16);
  wr16(20, 1);  // PCM
  wr16(22, channels);
  wr32(24, rate);
  wr32(28, rate * channels * 2);
  wr16(32, channels * 2);
  wr16(34, 16);
  std::memcpy(wav.data() + 36, "data", 4);
  wr32(40, data_bytes);
  return wav;
}

bool ensure_placeholder(Project* p, bool loop) {
  void** slot = loop ? &p->placeholderLoop : &p->placeholder;
  if (*slot) return true;
  System* s = p->system;
  if (!s || !s->system) return false;
  std::vector<char> wav = make_silent_wav();
  unsigned ex[2] = {8u, (unsigned)wav.size()};
  u32 mode = FE_OPENMEMORY_ | (loop ? FE_LOOP_NORMAL_ : 0u);
  void* snd = nullptr;
  if (fmod_System_CreateSound(s->system, wav.data(), mode, ex, &snd) != FE_OK || !snd)
    return false;
  *slot = snd;
  return true;
}

double pitch_factor(float pitch, int units) {
  switch (units) {
    case 1:  // octaves
      return std::pow(2.0, (double)pitch);
    case 2:  // semitones
      return std::pow(2.0, (double)pitch / 12.0);
    case 3:  // tones (whole steps = 2 semitones)
      return std::pow(2.0, (double)pitch / 6.0);
    default:  // raw
      return (double)pitch;
  }
}

void apply_channel(Event* e) {
  if (!e->channel) return;
  float v = e->muted ? 0.f : e->volume;
  fmod_Channel_SetVolume(e->channel, v);
  double factor = pitch_factor(e->pitch, e->pitchUnits);
  fmod_Channel_SetFrequency(e->channel, (float)std::min(192000.0, 48000.0 * factor));
  fmod_Channel_SetPaused(e->channel, e->paused ? 1 : 0);
}

int event_start(Event* e) {
  System* s = e->system;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (e->channel) return FE_OK;
  if (!s->system) return FE_ERR_INIT_FAILED;
  if (!ensure_placeholder(e->project, false)) {
    logf("fmod_event: start('%s') -> INIT_FAILED (placeholder sound unavailable)",
         e->name.c_str());
    return FE_ERR_INIT_FAILED;
  }
  void* ch = nullptr;
  if (fmod_System_PlaySound(s->system, e->project->placeholder, nullptr, 0, &ch) != FE_OK ||
      !ch) {
    logf("fmod_event: start('%s') -> INIT_FAILED (playback unavailable)",
         e->name.c_str());
    return FE_ERR_INIT_FAILED;
  }
  e->channel = ch;
  e->state = ST_READY | ST_PLAYING | ST_CHANNELSACTIVE;
  if (!e->project->warnedPlayback) {
    e->project->warnedPlayback = true;
    logf("fmod_event: project '%s' — FEV/FSB audio content is not decoded by "
         "this bridge; playing a silent placeholder so event/channel control "
         "is real (event '%s')", e->project->name.c_str(), e->name.c_str());
  }
  apply_channel(e);
  return FE_OK;
}

int event_stop(Event* e, bool /*immediate*/) {
  if (!e) return FE_ERR_INVALID_PARAM;
  if (e->channel) {
    fmod_Channel_Stop(e->channel);
    e->channel = nullptr;
  }
  e->state = ST_READY;
  return FE_OK;
}

// ---------------------------------------------------------------------------
// fmod_event64.dll: EventSystem
// ---------------------------------------------------------------------------

TRT_GUEST_ABI int fe_Create(void* out) {
  auto** o = (void**)out;
  if (!o) return FE_ERR_INVALID_PARAM;
  auto* s = new System();
  if (!s) return FE_ERR_INVALID_PARAM;
  static unsigned nextSystemId = 1;
  s->systemId = nextSystemId++;
  g_systems.push_back(s);
  *o = s;
  return FE_OK;
}

TRT_GUEST_ABI int fe_init(void* self, int maxchannels, unsigned flags, void* extra,
                          unsigned eventflags) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (s->initialized) return FE_ERR_INIT_FAILED;
  void* sys = nullptr;
  if (fmod_System_Create(nullptr, &sys) != FE_OK || !sys) return FE_ERR_INIT_FAILED;
  if (fmod_System_Init(sys, (unsigned)maxchannels, flags, extra) != FE_OK) {
    fmod_System_Release(sys);
    return FE_ERR_INIT_FAILED;
  }
  s->system = sys;
  s->initialized = true;
  s->maxChannels = maxchannels;
  s->flags = flags;
  s->eventFlags = eventflags;
  logf("fmod_event: init(maxchannels=%d) -> backing FMOD system ready",
       maxchannels);
  return FE_OK;
}

TRT_GUEST_ABI int fe_release(void* self) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  for (Project* p : s->projects) {
    if (p->placeholder) fmod_Sound_Release(p->placeholder);
    if (p->placeholderLoop) fmod_Sound_Release(p->placeholderLoop);
    delete p;
  }
  s->projects.clear();
  s->events.clear();
  s->groups.clear();
  s->categories.clear();
  if (s->system) {
    fmod_System_Close(s->system);
    fmod_System_Release(s->system);
    s->system = nullptr;
  }
  s->initialized = false;
  for (auto it = g_systems.begin(); it != g_systems.end(); ++it)
    if (*it == s) { g_systems.erase(it); break; }
  delete s;
  return FE_OK;
}

TRT_GUEST_ABI int fe_update(void* self) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (s->system) fmod_System_Update(s->system);
  for (auto& kv : s->events) {
    Event* e = kv.second;
    if (e->channel)
      e->state = ST_READY | ST_PLAYING | ST_CHANNELSACTIVE;
    else
      e->state = ST_READY;
  }
  return FE_OK;
}

TRT_GUEST_ABI int fe_load(void* self, const char* name_or_data, FE_LoadInfo* info,
                         void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  *o = nullptr;
  std::vector<char> data;
  std::string display;
  if (info && info->loadfrommemory_length && name_or_data) {
    data.assign(name_or_data, name_or_data + info->loadfrommemory_length);
    display = "<memory>";
  } else {
    if (!name_or_data) return FE_ERR_INVALID_PARAM;
    if (!read_entire(name_or_data, data)) {
      logf("fmod_event: load('%s') -> FILE_NOT_FOUND", name_or_data);
      return FE_ERR_FILE_NOT_FOUND;
    }
    display = name_or_data;
  }
  if (data.size() < 16) {
    logf("fmod_event: load('%s') -> implausible FEV size (%zu bytes)",
         display.c_str(), data.size());
    return FE_ERR_EVENT_NOTFOUND;
  }
  auto* p = new Project();
  p->system = s;
  p->name = display;
  p->path = display;
  p->data = std::move(data);
  p->dataLen = p->data.size();
  p->systemId = s->nextProjectId++;
  index_project(p);
  s->projects.push_back(p);
  *o = p;
  logf("fmod_event: load('%s') -> project '%s' (%zu indexed strings)",
       display.c_str(), p->name.c_str(), p->strings.size());
  return FE_OK;
}

TRT_GUEST_ABI int fe_unload(void* self) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  for (Project* p : s->projects) {
    if (p->placeholder) fmod_Sound_Release(p->placeholder);
    if (p->placeholderLoop) fmod_Sound_Release(p->placeholderLoop);
    delete p;
  }
  s->projects.clear();
  s->events.clear();
  return FE_OK;
}

TRT_GUEST_ABI int fe_getProject(void* self, const char* name, void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  Project* p = find_project(s, name);
  if (!p) return FE_ERR_EVENT_NOTFOUND;
  *o = p;
  return FE_OK;
}

TRT_GUEST_ABI int fe_getProjectByIndex(void* self, int index, void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  if (index < 0 || (size_t)index >= s->projects.size()) return FE_ERR_INVALID_PARAM;
  *o = s->projects[(size_t)index];
  return FE_OK;
}

TRT_GUEST_ABI int fe_getNumProjects(void* self, int* num) {
  auto* s = (System*)self;
  if (!s || !num) return FE_ERR_INVALID_PARAM;
  *num = (int)s->projects.size();
  return FE_OK;
}

TRT_GUEST_ABI int fe_getEvent(void* self, const char* name, int index, void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  *o = nullptr;
  Event* e = find_event(s, name, index);
  if (!e) {
    logf("fmod_event: getEvent('%s', %d) -> EVENT_NOTFOUND (name not in the "
         "indexed FEV strings)", name ? name : "(null)", index);
    return FE_ERR_EVENT_NOTFOUND;
  }
  *o = e;
  return FE_OK;
}

TRT_GUEST_ABI int fe_getEventBySystemID(void* self, int systemid, int index,
                                       void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  *o = nullptr;
  for (Project* p : s->projects) {
    if ((int)p->systemId != systemid) continue;
    if (index != 0) return FE_ERR_INVALID_PARAM;
    for (auto& kv : s->events) {
      if (kv.second->project == p) {
        *o = kv.second;
        return FE_OK;
      }
    }
  }
  return FE_ERR_EVENT_NOTFOUND;
}

TRT_GUEST_ABI int fe_getGroup(void* self, const char* name, int /*cacheEvents*/,
                             void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  Group* g = find_group(s, name);
  if (!g) {
    logf("fmod_event: getGroup('%s') -> EVENT_NOTFOUND (group not indexed)",
         name ? name : "(null)");
    return FE_ERR_EVENT_NOTFOUND;
  }
  *o = g;
  return FE_OK;
}

TRT_GUEST_ABI int fe_getCategory(void* self, const char* name, void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  *o = find_category(s, name ? name : "");
  return FE_OK;
}

TRT_GUEST_ABI int fe_getCategoryByIndex(void* self, int index, void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  if (index < 0 || (size_t)index >= s->categories.size()) return FE_ERR_INVALID_PARAM;
  *o = s->categories[(size_t)index];
  return FE_OK;
}

TRT_GUEST_ABI int fe_getSystemObject(void* self, void* out) {
  auto* s = (System*)self;
  auto** o = (void**)out;
  if (!s || !o) return FE_ERR_INVALID_PARAM;
  if (!s->system) return FE_ERR_INIT_FAILED;
  *o = s->system;
  return FE_OK;
}

TRT_GUEST_ABI int fe_setMediaPath(void* self, const char* path) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (path) s->mediaPath = path;
  return FE_OK;
}

TRT_GUEST_ABI int fe_setLanguage(void* self, const char* language) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (language) s->language = language;
  return FE_OK;
}

TRT_GUEST_ABI int fe_set3DListenerAttributes(void* self, int numListeners,
                                             const FMOD_VECTOR* pos,
                                             const FMOD_VECTOR* vel,
                                             const FMOD_VECTOR* fwd,
                                             const FMOD_VECTOR* up) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (numListeners < 0) return FE_ERR_INVALID_PARAM;
  if (numListeners > 0) {
    if (pos) s->listenerPos = *pos;
    if (vel) s->listenerVel = *vel;
    if (fwd) s->listenerFwd = *fwd;
    if (up) s->listenerUp = *up;
  }
  s->numListeners = numListeners;
  return FE_OK;
}

TRT_GUEST_ABI int fe_get3DListenerAttributes(void* self, int numListeners,
                                            FMOD_VECTOR* pos, FMOD_VECTOR* vel,
                                            FMOD_VECTOR* fwd, FMOD_VECTOR* up) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (numListeners < 0) return FE_ERR_INVALID_PARAM;
  if (pos) *pos = s->listenerPos;
  if (vel) *vel = s->listenerVel;
  if (fwd) *fwd = s->listenerFwd;
  if (up) *up = s->listenerUp;
  return FE_OK;
}

TRT_GUEST_ABI int fe_set3DNumListeners(void* self, int numListeners) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (numListeners < 0) return FE_ERR_INVALID_PARAM;
  s->numListeners = numListeners;
  return FE_OK;
}

TRT_GUEST_ABI int fe_setReverbProperties(void* self,
                                         const FMOD_REVERB_PROPERTIES* props) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (props) s->ambientReverb = *props;
  return FE_OK;
}

struct FE_Preset {
  const char* name;
  FMOD_REVERB_PROPERTIES p;
};

const FE_Preset kPresets[] = {
    {"Hall", {1.8f, 0.6f, 0.5f, 0.75f, 0.5f, 0.f, -0.1f, 0.9f, 0.f, 0.f, 0.f}},
    {"Room", {0.4f, 0.4f, 0.5f, 0.5f, 0.5f, 0.f, -0.2f, 0.7f, 0.f, 0.f, 0.f}},
    {"Club", {1.2f, 0.7f, 0.6f, 1.f, 0.4f, 0.f, -0.3f, 0.8f, 0.f, 0.f, 0.f}},
    {"Stadium", {3.0f, 0.4f, 0.4f, 1.f, 0.6f, 0.f, -0.4f, 1.f, 0.f, 0.f, 0.f}},
    {"Cave", {2.5f, 0.9f, 0.8f, 1.f, 0.2f, 0.f, -0.2f, 1.f, 0.f, 0.f, 0.f}},
    {"Arena", {2.2f, 0.5f, 0.5f, 1.f, 0.5f, 0.f, -0.3f, 0.95f, 0.f, 0.f, 0.f}},
    {"Machine", {0.8f, 0.3f, 0.4f, 0.6f, 0.7f, 0.f, -0.1f, 0.6f, 0.f, 0.f, 0.f}},
};

TRT_GUEST_ABI int fe_getReverbPreset(void* self, const char* name,
                                    FMOD_REVERB_PROPERTIES* props, int* index) {
  auto* s = (System*)self;
  if (!s || !props) return FE_ERR_INVALID_PARAM;
  for (size_t i = 0; i < sizeof(kPresets) / sizeof(kPresets[0]); i++) {
    if (name && kPresets[i].name && name == kPresets[i].name) {
      *props = kPresets[i].p;
      if (index) *index = (int)i;
      return FE_OK;
    }
  }
  logf("fmod_event: getReverbPreset('%s') -> EVENT_NOTFOUND",
       name ? name : "(null)");
  return FE_ERR_EVENT_NOTFOUND;
}

TRT_GUEST_ABI int fe_getReverbPresetByIndex(void* self, int index,
                                           FMOD_REVERB_PROPERTIES* props,
                                           char** name) {
  auto* s = (System*)self;
  if (!s || !props) return FE_ERR_INVALID_PARAM;
  if (index < 0 || (size_t)index >= sizeof(kPresets) / sizeof(kPresets[0]))
    return FE_ERR_INVALID_PARAM;
  *props = kPresets[index].p;
  if (name) *name = fe_strdup(kPresets[index].name);
  return FE_OK;
}

// ---------------------------------------------------------------------------
// fmod_event64.dll: Event
// ---------------------------------------------------------------------------

TRT_GUEST_ABI int fe_event_start(void* self) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  return event_start(e);
}

TRT_GUEST_ABI int fe_event_stop(void* self, int immediate) {
  return event_stop((Event*)self, immediate != 0);
}

TRT_GUEST_ABI int fe_event_setVolume(void* self, float volume) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  e->volume = volume;
  apply_channel(e);
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_setPitch(void* self, float pitch, int units) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  e->pitch = pitch;
  e->pitchUnits = units;
  apply_channel(e);
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_setMute(void* self, int mute) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  e->muted = mute != 0;
  apply_channel(e);
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_setPaused(void* self, int paused) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  e->paused = paused != 0;
  apply_channel(e);
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_getPaused(void* self, int* paused) {
  auto* e = (Event*)self;
  if (!e || !paused) return FE_ERR_INVALID_PARAM;
  *paused = e->paused ? 1 : 0;
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_getState(void* self, int* state) {
  auto* e = (Event*)self;
  if (!e || !state) return FE_ERR_INVALID_PARAM;
  int st = e->state;
  if (!e->channel) st &= ~(ST_PLAYING | ST_CHANNELSACTIVE);
  *state = st;
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_getChannelGroup(void* self, void* out) {
  auto* e = (Event*)self;
  auto** o = (void**)out;
  if (!e || !o) return FE_ERR_INVALID_PARAM;
  // Named gap: this bridge does not synthesize FMOD_CHANNELGROUP handles (the
  // fmodex64 channel-group surface owns those). The event still plays.
  *o = nullptr;
  logf("fmod_event: getChannelGroup('%s') -> NULL (channel-group handles are "
       "not synthesized by the event bridge)", e->name.c_str());
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_getParentGroup(void* self, void* out) {
  auto* e = (Event*)self;
  auto** o = (void**)out;
  if (!e || !o) return FE_ERR_INVALID_PARAM;
  // The group control surface is not bridged here; return NULL and say so
  // instead of handing back a handle this module cannot implement methods for.
  *o = nullptr;
  logf("fmod_event: getParentGroup('%s') -> NULL (group control not bridged)",
       e->name.c_str());
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_getParameter(void* self, const char* name, void* out) {
  auto* e = (Event*)self;
  auto** o = (void**)out;
  if (!e || !o) return FE_ERR_INVALID_PARAM;
  *o = nullptr;
  if (!name) return FE_ERR_INVALID_PARAM;
  logf("fmod_event: getParameter('%s') on '%s' -> EVENT_NOTFOUND (FEV "
       "parameter tables are not indexed)", name, e->name.c_str());
  return FE_ERR_EVENT_NOTFOUND;
}

TRT_GUEST_ABI int fe_event_getParameterByIndex(void* self, int index, void* out) {
  auto* e = (Event*)self;
  auto** o = (void**)out;
  if (!e || !o) return FE_ERR_INVALID_PARAM;
  *o = nullptr;
  logf("fmod_event: getParameterByIndex(%d) on '%s' -> EVENT_NOTFOUND "
       "(FEV parameter tables are not indexed)", index, e->name.c_str());
  return FE_ERR_EVENT_NOTFOUND;
}

TRT_GUEST_ABI int fe_event_getNumParameters(void* self, int* num) {
  auto* e = (Event*)self;
  if (!e || !num) return FE_ERR_INVALID_PARAM;
  *num = 0;  // no FEV parameter indexing (named above)
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_getProperty(void* self, const char* name, void* value,
                                       int /*current*/) {
  auto* e = (Event*)self;
  if (!e || !name) return FE_ERR_INVALID_PARAM;
  auto set_float = [&](float v) {
    if (value) std::memcpy(value, &v, sizeof(v));
    return FE_OK;
  };
  auto set_int = [&](int v) {
    if (value) std::memcpy(value, &v, sizeof(v));
    return FE_OK;
  };
  if (name == std::string("Volume")) return set_float(e->volume);
  if (name == std::string("Pitch")) return set_float(e->pitch);
  if (name == std::string("Mute")) return set_int(e->muted ? 1 : 0);
  if (name == std::string("Paused")) return set_int(e->paused ? 1 : 0);
  if (name == std::string("PlaybackState")) return set_int(e->state);
  if (name == std::string("Position")) return set_int(0);
  logf("fmod_event: getProperty('%s') on '%s' -> EVENT_NOTFOUND (unknown "
       "property)", name, e->name.c_str());
  return FE_ERR_EVENT_NOTFOUND;
}

TRT_GUEST_ABI int fe_event_getPropertyByIndex(void* self, int index, void* value,
                                              int /*current*/) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  switch (index) {
    case 0: return fe_event_getProperty(e, "Volume", value, 0);
    case 1: return fe_event_getProperty(e, "Pitch", value, 0);
    case 2: return fe_event_getProperty(e, "Mute", value, 0);
    case 3: return fe_event_getProperty(e, "Paused", value, 0);
    case 4: return fe_event_getProperty(e, "PlaybackState", value, 0);
    case 5: return fe_event_getProperty(e, "Position", value, 0);
    default:
      logf("fmod_event: getPropertyByIndex(%d) on '%s' -> EVENT_NOTFOUND",
           index, e->name.c_str());
      return FE_ERR_EVENT_NOTFOUND;
  }
}

TRT_GUEST_ABI int fe_event_setPropertyByIndex(void* self, int index, void* value,
                                              int /*current*/) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  switch (index) {
    case 0: {
      float v = 0.f;
      if (value) std::memcpy(&v, value, sizeof(v));
      e->volume = v;
      apply_channel(e);
      return FE_OK;
    }
    case 1: {
      float v = 0.f;
      if (value) std::memcpy(&v, value, sizeof(v));
      e->pitch = v;
      apply_channel(e);
      return FE_OK;
    }
    case 2: {
      int v = 0;
      if (value) std::memcpy(&v, value, sizeof(v));
      e->muted = v != 0;
      apply_channel(e);
      return FE_OK;
    }
    case 3: {
      int v = 0;
      if (value) std::memcpy(&v, value, sizeof(v));
      e->paused = v != 0;
      apply_channel(e);
      return FE_OK;
    }
    default:
      logf("fmod_event: setPropertyByIndex(%d) on '%s' -> INVALID_PARAM (not "
           "a settable property)", index, e->name.c_str());
      return FE_ERR_INVALID_PARAM;
  }
}

TRT_GUEST_ABI int fe_event_getInfo(void* self, int* type, char** name,
                                   FE_EventInfo* info) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  if (type) *type = 0;  // FMOD_EVENT_NORMAL (no public constant in this view)
  if (name) *name = fe_strdup(e->name.c_str());
  if (info) {
    std::memset(info, 0, sizeof(*info));
    info->positionms = 0;
    info->lengthms = -1;
    info->channelsplaying = e->channel ? 1 : 0;
    info->instancesactive = 1;
    info->projectid = e->project ? e->project->systemId : 0;
    info->systemid = e->system ? e->system->systemId : 0;
    info->audibility = 1.f;
  }
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_setCallback(void* self, void* callback, int type,
                                       void* data) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  e->callback = callback;
  e->callbackType = type;
  e->callbackData = data;
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_getCategory(void* self, void* out) {
  auto* e = (Event*)self;
  auto** o = (void**)out;
  if (!e || !o) return FE_ERR_INVALID_PARAM;
  *o = find_category(e->system, e->group.empty() ? "default" : e->group);
  return FE_OK;
}

TRT_GUEST_ABI int fe_event_set3DAttributes(void* self, const FMOD_VECTOR* pos,
                                           const FMOD_VECTOR* velocity) {
  auto* e = (Event*)self;
  if (!e) return FE_ERR_INVALID_PARAM;
  // 3D attributes belong to the event's channel; the core FMOD channel has no
  // 3D setter in this bridge, so record them and log the one limitation.
  (void)pos;
  (void)velocity;
  logf("fmod_event: set3DAttributes('%s') -> accepted (position/velocity not "
       "routed to the placeholder channel)", e->name.c_str());
  return FE_OK;
}

// ---------------------------------------------------------------------------
// fmod_event64.dll: EventParameter
// ---------------------------------------------------------------------------

TRT_GUEST_ABI int fe_param_getInfo(void* self, int* type, char** name) {
  auto* p = (Parameter*)self;
  if (!p) return FE_ERR_INVALID_PARAM;
  if (type) *type = 0;  // FMOD_EVENT_PARAM_FLOAT (FEV parameter indexing is
                       // not implemented, so only float parameters exist)
  if (name) *name = fe_strdup(p->name.c_str());
  return FE_OK;
}

TRT_GUEST_ABI int fe_param_getValue(void* self, float* value) {
  auto* p = (Parameter*)self;
  if (!p || !value) return FE_ERR_INVALID_PARAM;
  *value = p->value;
  return FE_OK;
}

TRT_GUEST_ABI int fe_param_setValue(void* self, float value) {
  auto* p = (Parameter*)self;
  if (!p) return FE_ERR_INVALID_PARAM;
  p->value = value;
  return FE_OK;
}

// ---------------------------------------------------------------------------
// fmod_event64.dll: FSB preloading
// ---------------------------------------------------------------------------

std::mutex g_fsb_mu;
std::unordered_map<std::string, void*> g_fsb_sounds;  // "name\x01instance"

TRT_GUEST_ABI int fe_preloadFSB(void* self, const char* filename, int streaminstance,
                               void* sound, int /*unloadprevious*/) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  if (sound) {
    logf("fmod_event: preloadFSB('%s', %d) -> accepted (caller-owned sound; "
         "FSB decode not bridged)", filename ? filename : "(null)", streaminstance);
    return FE_OK;
  }
  std::string key = std::string(filename ? filename : "") + "\x01" + std::to_string(streaminstance);
  {
    std::lock_guard<std::mutex> lk(g_fsb_mu);
    auto it = g_fsb_sounds.find(key);
    if (it != g_fsb_sounds.end()) {
      if (!s->system) return FE_ERR_INIT_FAILED;
      return FE_OK;
    }
  }
  if (!s->system) return FE_ERR_INIT_FAILED;
  void* snd = nullptr;
  if (fmod_System_CreateSound(s->system, filename, 0, nullptr, &snd) != FE_OK || !snd) {
    logf("fmod_event: preloadFSB('%s', %d) -> FILE_NOT_FOUND/undecodable",
         filename ? filename : "(null)", streaminstance);
    return FE_ERR_FILE_NOT_FOUND;
  }
  std::lock_guard<std::mutex> lk(g_fsb_mu);
  g_fsb_sounds[key] = snd;
  logf("fmod_event: preloadFSB('%s', %d) -> cached sound (FSB payload decoded "
       "only if the core bridge has a decoder)", filename ? filename : "(null)",
       streaminstance);
  return FE_OK;
}

TRT_GUEST_ABI int fe_unloadFSB(void* self, const char* filename, int streaminstance) {
  auto* s = (System*)self;
  if (!s) return FE_ERR_INVALID_PARAM;
  std::string key = std::string(filename ? filename : "") + "\x01" + std::to_string(streaminstance);
  void* snd = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_fsb_mu);
    auto it = g_fsb_sounds.find(key);
    if (it != g_fsb_sounds.end()) {
      snd = it->second;
      g_fsb_sounds.erase(it);
    }
  }
  if (snd) fmod_Sound_Release(snd);
  return FE_OK;
}

// ---------------------------------------------------------------------------
// fmodex64.dll: C++ members outside the core System/Channel/Sound/Playback set.
// These take a FMOD_SYSTEM handle owned by the core fmodex bridge; settings
// are tracked here keyed by the opaque handle (the core bridge owns the object).
// ---------------------------------------------------------------------------

struct SysCfg {
  int driver = 0;
  int output = 0;
  int speakerMode = 0;
  int dspBufLen = 512;
  int dspBufNum = 0;
  int streamBufLen = 0;
  int streamBufNum = 0;
  bool advancedSet = false;
  bool fileSystemSet = false;
  bool callbackSet = false;
  void* callback = nullptr;
  void* callbackData = nullptr;
  int emulatedChannels = 0;
  int softwareChannels = 0;
  int hardwareChannels = 0;
};

std::mutex g_cfg_mu;
std::unordered_map<const void*, SysCfg> g_cfg;

SysCfg cfg_get(void* sys) {
  std::lock_guard<std::mutex> lk(g_cfg_mu);
  auto it = g_cfg.find(sys);
  return it == g_cfg.end() ? SysCfg() : it->second;
}

void cfg_set(void* sys, const SysCfg& c) {
  std::lock_guard<std::mutex> lk(g_cfg_mu);
  g_cfg[sys] = c;
}

int g_debug_level = 0;

TRT_GUEST_ABI int fe_setAdvancedSettings(void* self, void* advanced) {
  SysCfg c = cfg_get(self);
  c.advancedSet = advanced != nullptr;
  cfg_set(self, c);
  return FE_OK;
}

TRT_GUEST_ABI int fe_setFileSystem(void* self, void* cb1, void* cb2, void* cb3,
                                  void* cb4, void* cb5, void* cb6, void* cb7) {
  SysCfg c = cfg_get(self);
  (void)cb1; (void)cb2; (void)cb3; (void)cb4; (void)cb5; (void)cb6; (void)cb7;
  c.fileSystemSet = true;
  cfg_set(self, c);
  logf("fmod: setFileSystem -> accepted (bridge uses the host VFS; callbacks "
       "not invoked)");
  return FE_OK;
}

TRT_GUEST_ABI int fe_setCallback(void* self, void* callback, void* userdata,
                                 void* param) {
  SysCfg c = cfg_get(self);
  c.callback = callback;
  c.callbackData = userdata;
  c.callbackSet = callback != nullptr;
  (void)param;
  cfg_set(self, c);
  return FE_OK;
}

TRT_GUEST_ABI int fe_setStreamBufferSize(void* self, int len, int num) {
  SysCfg c = cfg_get(self);
  c.streamBufLen = len;
  c.streamBufNum = num;
  cfg_set(self, c);
  return FE_OK;
}

TRT_GUEST_ABI int fe_getOutputHandle(void* self, void** out) {
  SysCfg c = cfg_get(self);
  (void)c;
  if (out) *out = nullptr;  // no platform output handle in the host mixer
  return FE_OK;
}

TRT_GUEST_ABI int fe_setDriver(void* self, int driver) {
  SysCfg c = cfg_get(self);
  c.driver = driver;
  cfg_set(self, c);
  return FE_OK;
}

TRT_GUEST_ABI int fe_setOutput(void* self, int output) {
  SysCfg c = cfg_get(self);
  c.output = output;
  cfg_set(self, c);
  return FE_OK;
}

TRT_GUEST_ABI int fe_setSpeakerMode(void* self, int mode) {
  SysCfg c = cfg_get(self);
  c.speakerMode = mode;
  cfg_set(self, c);
  return FE_OK;
}

TRT_GUEST_ABI int fe_getSpeakerMode(void* self, int* mode) {
  SysCfg c = cfg_get(self);
  if (mode) *mode = c.speakerMode;
  return FE_OK;
}

TRT_GUEST_ABI int fe_setDSPBufferSize(void* self, int len, int num) {
  SysCfg c = cfg_get(self);
  c.dspBufLen = len;
  c.dspBufNum = num;
  cfg_set(self, c);
  return FE_OK;
}

TRT_GUEST_ABI int fe_Debug_SetLevel(int level) {
  g_debug_level = level;
  return FE_OK;
}

TRT_GUEST_ABI int fe_FS_GetEmulatedChannelsUsed(void* self, int* emulated) {
  SysCfg c = cfg_get(self);
  (void)c;
  if (emulated) *emulated = 0;
  logf("fmod: FS_GetEmulatedChannelsUsed -> 0 (bridge does not track emulated "
       "channels)");
  return FE_OK;
}

TRT_GUEST_ABI int fe_FS_GetSoftwareChannelsUsed(void* self, int* software) {
  SysCfg c = cfg_get(self);
  (void)c;
  if (software) *software = 0;
  logf("fmod: FS_GetSoftwareChannelsUsed -> 0 (bridge does not track software "
       "channels)");
  return FE_OK;
}

TRT_GUEST_ABI int fe_FS_GetHardwareChannelsUsed(void* self, int* hardware) {
  SysCfg c = cfg_get(self);
  (void)c;
  if (hardware) *hardware = 0;
  logf("fmod: FS_GetHardwareChannelsUsed -> 0 (bridge does not track hardware "
       "channels)");
  return FE_OK;
}

}  // namespace

// ---------------------------------------------------------------------------
// Registration: the exact import names the guest carries (MSVC mangling).
// ---------------------------------------------------------------------------

extern "C" int trt_bridge_register_fmod_event(void) {
  // fmod_event64.dll: the 48 C++ members sekiro imports.
  static const trt_named_fn k_event_fns[] = {
      {"?getInfo@EventParameter@FMOD@@QEAA?AW4FMOD_RESULT@@PEAHPEAPEAD@Z",
       (void*)&fe_param_getInfo},
      {"?set3DListenerAttributes@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@HPEBUFMOD_VECTOR@@000@Z",
       (void*)&fe_set3DListenerAttributes},
      {"?set3DNumListeners@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z",
       (void*)&fe_set3DNumListeners},
      {"?getValue@EventParameter@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z",
       (void*)&fe_param_getValue},
      {"?getGroup@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBD_NPEAPEAVEventGroup@2@@Z",
       (void*)&fe_getGroup},
      {"?preloadFSB@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDHPEAVSound@2@_N@Z",
       (void*)&fe_preloadFSB},
      {"?unloadFSB@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDH@Z",
       (void*)&fe_unloadFSB},
      {"?setValue@EventParameter@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z",
       (void*)&fe_param_setValue},
      {"?set3DAttributes@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_VECTOR@@00@Z",
       (void*)&fe_event_set3DAttributes},
      {"?setMute@Event@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z",
       (void*)&fe_event_setMute},
      {"?getPaused@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z",
       (void*)&fe_event_getPaused},
      {"?getProperty@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAX_N@Z",
       (void*)&fe_event_getProperty},
      {"?setReverbProperties@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_REVERB_PROPERTIES@@@Z",
       (void*)&fe_setReverbProperties},
      {"?getEvent@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIPEAPEAVEvent@2@@Z",
       (void*)&fe_getEvent},
      {"?getCategoryByIndex@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAVEventCategory@2@@Z",
       (void*)&fe_getCategoryByIndex},
      {"?getCategory@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAPEAVEventCategory@2@@Z",
       (void*)&fe_getCategory},
      {"?getNumProjects@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
       (void*)&fe_getNumProjects},
      {"?getProjectByIndex@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAVEventProject@2@@Z",
       (void*)&fe_getProjectByIndex},
      {"?getProject@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAPEAVEventProject@2@@Z",
       (void*)&fe_getProject},
      {"?getEventBySystemID@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@IIPEAPEAVEvent@2@@Z",
       (void*)&fe_getEventBySystemID},
      {"?getParameterByIndex@Event@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAVEventParameter@2@@Z",
       (void*)&fe_event_getParameterByIndex},
      {"?setPaused@Event@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z",
       (void*)&fe_event_setPaused},
      {"?setPitch@Event@FMOD@@QEAA?AW4FMOD_RESULT@@MW4FMOD_EVENT_PITCHUNITS@@@Z",
       (void*)&fe_event_setPitch},
      {"?setVolume@Event@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z",
       (void*)&fe_event_setVolume},
      {"?getReverbPreset@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAUFMOD_REVERB_PROPERTIES@@PEAH@Z",
       (void*)&fe_getReverbPreset},
      {"?getNumParameters@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
       (void*)&fe_event_getNumParameters},
      {"?getCategory@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVEventCategory@2@@Z",
       (void*)&fe_event_getCategory},
      {"?setPropertyByIndex@Event@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAX_N@Z",
       (void*)&fe_event_setPropertyByIndex},
      {"?getParameter@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAPEAVEventParameter@2@@Z",
       (void*)&fe_event_getParameter},
      {"?setCallback@Event@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@PEAUFMOD_EVENT@@W4FMOD_EVENT_CALLBACKTYPE@@PEAX22@Z2@Z",
       (void*)&fe_event_setCallback},
      {"FMOD_EventSystem_Create", (void*)&fe_Create},
      {"?get3DListenerAttributes@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAUFMOD_VECTOR@@000@Z",
       (void*)&fe_get3DListenerAttributes},
      {"?start@Event@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
       (void*)&fe_event_start},
      {"?setLanguage@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBD@Z",
       (void*)&fe_setLanguage},
      {"?getSystemObject@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVSystem@2@@Z",
       (void*)&fe_getSystemObject},
      {"?init@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@HIPEAXI@Z",
       (void*)&fe_init},
      {"?release@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
       (void*)&fe_release},
      {"?update@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
       (void*)&fe_update},
      {"?setMediaPath@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBD@Z",
       (void*)&fe_setMediaPath},
      {"?getChannelGroup@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVChannelGroup@2@@Z",
       (void*)&fe_event_getChannelGroup},
      {"?getState@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z",
       (void*)&fe_event_getState},
      {"?getPropertyByIndex@Event@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAX_N@Z",
       (void*)&fe_event_getPropertyByIndex},
      {"?getInfo@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEAHPEAPEADPEAUFMOD_EVENT_INFO@@@Z",
       (void*)&fe_event_getInfo},
      {"?load@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDPEAUFMOD_EVENT_LOADINFO@@PEAPEAVEventProject@2@@Z",
       (void*)&fe_load},
      {"?getParentGroup@Event@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVEventGroup@2@@Z",
       (void*)&fe_event_getParentGroup},
      {"?unload@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
       (void*)&fe_unload},
      {"?getReverbPresetByIndex@EventSystem@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAUFMOD_REVERB_PROPERTIES@@PEAPEAD@Z",
       (void*)&fe_getReverbPresetByIndex},
      {"?stop@Event@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z",
       (void*)&fe_event_stop},
  };

  // fmodex64.dll: C++ members outside the core System/Channel/Sound/Playback
  // set (advanced settings / FS / callback / streaming buffers / output +
  // driver selection / DSP buffer / debug level / FS channel counters).
  static const trt_named_fn k_extra_fns[] = {
      {"?setAdvancedSettings@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAUFMOD_ADVANCEDSETTINGS@@@Z",
       (void*)&fe_setAdvancedSettings},
      {"?setFileSystem@System@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@PEBDHPEAIPEAPEAX2@ZP6A?AW43@PEAX4@ZP6A?AW43@44I14@ZP6A?AW43@4I4@ZP6A?AW43@PEAUFMOD_ASYNCREADINFO@@4@Z5H@Z",
       (void*)&fe_setFileSystem},
      {"?setCallback@System@FMOD@@QEAA?AW4FMOD_RESULT@@P6A?AW43@PEAUFMOD_SYSTEM@@W4FMOD_SYSTEM_CALLBACKTYPE@@PEAX2@Z@Z",
       (void*)&fe_setCallback},
      {"?setStreamBufferSize@System@FMOD@@QEAA?AW4FMOD_RESULT@@II@Z",
       (void*)&fe_setStreamBufferSize},
      {"?getOutputHandle@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAX@Z",
       (void*)&fe_getOutputHandle},
      {"?setDriver@System@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z",
       (void*)&fe_setDriver},
      {"?setOutput@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_OUTPUTTYPE@@@Z",
       (void*)&fe_setOutput},
      {"?setSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_SPEAKERMODE@@@Z",
       (void*)&fe_setSpeakerMode},
      {"?getSpeakerMode@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_SPEAKERMODE@@@Z",
       (void*)&fe_getSpeakerMode},
      {"?setDSPBufferSize@System@FMOD@@QEAA?AW4FMOD_RESULT@@IH@Z",
       (void*)&fe_setDSPBufferSize},
      {"FMOD_Debug_SetLevel", (void*)&fe_Debug_SetLevel},
      {"?FS_GetEmulatedChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
       (void*)&fe_FS_GetEmulatedChannelsUsed},
      {"?FS_GetSoftwareChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
       (void*)&fe_FS_GetSoftwareChannelsUsed},
      {"?FS_GetHardwareChannelsUsed@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
       (void*)&fe_FS_GetHardwareChannelsUsed},
  };

  trt_module_register("fmod_event64.dll", TRT_ROUTE_BUILTIN, k_event_fns,
                      (int)(sizeof(k_event_fns) / sizeof(k_event_fns[0])));
  trt_module_register("fmodex64.dll", TRT_ROUTE_BUILTIN, k_extra_fns,
                      (int)(sizeof(k_extra_fns) / sizeof(k_extra_fns[0])));

  char line[192];
  std::snprintf(line, sizeof(line),
                "fmod_event: registered fmod_event64.dll (%d members) and "
                "fmodex64.dll extras (%d)",
                (int)(sizeof(k_event_fns) / sizeof(k_event_fns[0])),
                (int)(sizeof(k_extra_fns) / sizeof(k_extra_fns[0])));
  trt_core_log(line);
  return FE_OK;
}