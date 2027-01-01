// tiramisu/src/trt/bridge_mmedia.cpp
// Small-gap bridges: msacm32, msvfw32, winspool.drv (M6 coverage).
// See bridge_mmedia.h for the design notes.
#include "bridge_mmedia.h"
#include "acm_codec.h"
#include "trt.h"
#include "thunk.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#ifdef _WIN32
#include <windows.h>
#endif

namespace {

constexpr int ACMERR_NOTPOSSIBLE_ = (int)0x80006001;  // ACMERR_NOTPOSSIBLE
constexpr int ACMERR_UNPREPARED_ = (int)0x80006002;    // ACMERR_UNPREPARED
constexpr int MMSYSERR_ERROR_ = 1;                    // generic mm error
constexpr int MMSYSERR_NOERROR_ = 0;
constexpr int MMSYSERR_INVALHANDLE_ = 5;
constexpr int MMSYSERR_INVALPARAM_ = 11;

void log_line(const char* s) { trt_core_log(s); }

}  // namespace


// ---- run392: SDL.dll (1.2) + pthreadVC2.dll + libresample.dll (MUGEN) ---
// MUGEN imports all three modules and none existed, so the title failed
// to bind at all (returned code19). SDL 1.2: pure/state entry points are
// real (string/env helpers, MapRGB, key names, cursor/key-repeat/
// joystick state, audio lock, no-event PollEvent); there is no SDL1
// video driver here, so Init(VIDEO) fails and surface creation returns
// NULL honestly instead of handing out a fake SDL_Surface the guest
// would dereference. pthreadVC2: real mutex/cond/attr state in a side
// table keyed by the guest pointer VALUE (x86 VAs and x64 host pointers
// both work as keys; guest object layouts are never guessed, and a
// zeroed PTHREAD_MUTEX_INITIALIZER auto-creates on first lock).
// pthread_create cannot run a guest x86 start routine on a host thread,
// so it answers EAGAIN honestly. libresample: a real linear-interp
// resampler behind small-integer handle ids (pointer returns truncate
// to 32 bits for x86 guests, so host pointers are never handed out).
namespace {

struct sdl1_state {
  u32 init_flags = 0;
  int show_cursor = 1;
  int key_repeat_delay = 0;
  int key_repeat_interval = 0;
  int joystick_event_state = 1;
  void* module_handle = nullptr;
  std::unordered_map<int, int> gl_attrs;
  std::recursive_mutex audio_lock;
};
sdl1_state& sdl1() {
  static sdl1_state s;
  return s;
}
constexpr u32 kSdlInitVideo = 0x20u;
constexpr u32 kSdlInitEventThread = 0x01000000u;

i32 TRT_GUEST_ABI sdl1_Init(u32 flags) {
  if (flags & (kSdlInitVideo | kSdlInitEventThread)) {
    log_line("sdl1: SDL_Init(VIDEO) -> -1 (no SDL 1.2 video driver here)");
    return -1;
  }
  sdl1().init_flags |= flags;
  return 0;
}
void TRT_GUEST_ABI sdl1_Quit(void) { sdl1().init_flags = 0; }
void* TRT_GUEST_ABI sdl1_SetVideoMode(int w, int h, int bpp, u32 flags) {
  (void)w; (void)h; (void)bpp; (void)flags;
  log_line("sdl1: SDL_SetVideoMode -> NULL (no SDL 1.2 video driver here)");
  return nullptr;
}
void* TRT_GUEST_ABI sdl1_CreateRGBSurface(u32 flags, int w, int h, int depth,
                                          u32 rmask, u32 gmask, u32 bmask,
                                          u32 amask) {
  (void)flags; (void)w; (void)h; (void)depth;
  (void)rmask; (void)gmask; (void)bmask; (void)amask;
  log_line("sdl1: SDL_CreateRGBSurface -> NULL (no SDL1 surfaces here)");
  return nullptr;
}
void TRT_GUEST_ABI sdl1_FreeSurface(void* surface) { (void)surface; }
i32 TRT_GUEST_ABI sdl1_Flip(void* surface) {
  (void)surface;
  return -1;  // no screen surface exists to flip
}
i32 TRT_GUEST_ABI sdl1_UpperBlit(void* src, void* srcrect, void* dst,
                                 void* dstrect) {
  (void)src; (void)srcrect; (void)dst; (void)dstrect;
  return -1;  // no SDL1 surfaces exist to blit between
}
i32 TRT_GUEST_ABI sdl1_PollEvent(void* event) {
  (void)event;
  return 0;  // no SDL1 event queue: honestly no events pending
}
i32 TRT_GUEST_ABI sdl1_GetWMInfo(void* info) {
  (void)info;
  return 0;  // SDL_GetWMInfo failure: no window manager info here
}
i32 TRT_GUEST_ABI sdl1_EnableKeyRepeat(int delay, int interval) {
  sdl1().key_repeat_delay = delay;
  sdl1().key_repeat_interval = interval;
  return 0;
}
const char* TRT_GUEST_ABI sdl1_GetKeyName(int key) {
  // SDL 1.2 keysym names for the common range; unknown keys get the
  // documented "unknown key" shape instead of a fabricated name.
  static const char* const kNames[] = {
      "unknown key", "backspace", "tab", "clear", "return", "pause",
      "escape", "space", "exclaim", "quotedbl", "hash", "dollar",
      "percent", "ampersand", "quote", "left parenthesis", "right parenthesis",
      "asterisk", "plus", "comma", "minus", "period", "slash",
      "0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
      "colon", "semicolon", "less", "equals", "greater", "question",
      "at", "left bracket", "backslash", "right bracket", "caret",
      "underscore", "backquote",
      "a", "b", "c", "d", "e", "f", "g", "h", "i", "j", "k", "l", "m",
      "n", "o", "p", "q", "r", "s", "t", "u", "v", "w", "x", "y", "z",
      "delete",
  };
  // Dense blocks: 32..64 punctuation/digits, 91..96 brackets, 97..122
  // lowercase letters (SDL keysyms are lowercase regardless of shift).
  if (key >= 32 && key <= 64) return kNames[key - 25];
  if (key >= 91 && key <= 96) return kNames[key - 51];
  if (key >= 97 && key <= 122) return kNames[46 + key - 97];
  switch (key) {
    case 8: return "backspace";
    case 9: return "tab";
    case 13: return "return";
    case 27: return "escape";
    case 127: return "delete";
    case 273: return "up";
    case 274: return "down";
    case 275: return "right";
    case 276: return "left";
    case 278: return "home";
    case 279: return "end";
    case 280: return "page up";
    case 281: return "page down";
    case 282: return "f1";
    case 283: return "f2";
    case 284: return "f3";
    case 285: return "f4";
    case 286: return "f5";
    case 287: return "f6";
    case 288: return "f7";
    case 289: return "f8";
    case 290: return "f9";
    case 291: return "f10";
    case 292: return "f11";
    case 293: return "f12";
    case 303: return "right shift";
    case 304: return "left shift";
    case 305: return "right ctrl";
    case 306: return "left ctrl";
    case 307: return "right alt";
    case 308: return "left alt";
    default: return "unknown key";
  }
}
i32 TRT_GUEST_ABI sdl1_ShowCursor(int toggle) {
  int prev = sdl1().show_cursor;
  if (toggle >= 0) sdl1().show_cursor = toggle ? 1 : 0;
  return prev;
}
i32 TRT_GUEST_ABI sdl1_JoystickEventState(int state) {
  if (state >= 0) sdl1().joystick_event_state = state ? 1 : 0;
  return sdl1().joystick_event_state;
}
i32 TRT_GUEST_ABI sdl1_JoystickNumAxes(void* joy) {
  (void)joy;
  return 0;  // no SDL1 joystick is open
}
i32 TRT_GUEST_ABI sdl1_JoystickNumButtons(void* joy) {
  (void)joy;
  return 0;
}
void TRT_GUEST_ABI sdl1_LockAudio(void) { sdl1().audio_lock.lock(); }
void TRT_GUEST_ABI sdl1_UnlockAudio(void) { sdl1().audio_lock.unlock(); }
i32 TRT_GUEST_ABI sdl1_GL_SetAttribute(int attr, int value) {
  sdl1().gl_attrs[attr] = value;
  return 0;
}
void TRT_GUEST_ABI sdl1_GL_SwapBuffers(void) {}
u32 TRT_GUEST_ABI sdl1_MapRGB(void* format, u8 r, u8 g, u8 b) {
  (void)format;  // no SDL1 surfaces exist; pack the 32bpp ARGB shape
  return 0xFF000000u | ((u32)r << 16) | ((u32)g << 8) | (u32)b;
}
void* TRT_GUEST_ABI sdl1_AllocRW(void) {
  log_line("sdl1: SDL_AllocRW -> NULL (no SDL1 RWops here)");
  return nullptr;
}
void TRT_GUEST_ABI sdl1_FreeRW(void* area) { (void)area; }
void* TRT_GUEST_ABI sdl1_RWFromMem(void* mem, int size) {
  (void)mem; (void)size;
  log_line("sdl1: SDL_RWFromMem -> NULL (no SDL1 RWops here)");
  return nullptr;
}
void* TRT_GUEST_ABI sdl1_RWFromFP(void* fp, int autoclose) {
  (void)fp; (void)autoclose;
  log_line("sdl1: SDL_RWFromFP -> NULL (no SDL1 RWops here)");
  return nullptr;
}
void TRT_GUEST_ABI sdl1_SetModuleHandle(void* handle) {
  sdl1().module_handle = handle;
}
char* TRT_GUEST_ABI sdl1_getenv(const char* name) {
  if (!name) return nullptr;
  return getenv(name);
}
i32 TRT_GUEST_ABI sdl1_putenv(const char* assignment) {
  if (!assignment) return -1;
  const char* eq = strchr(assignment, '=');
  if (!eq || eq == assignment) return -1;
  std::string name(assignment, (size_t)(eq - assignment));
#ifdef _WIN32
  // UWP CRT has no setenv; SetEnvironmentVariableA is the APP-partition API.
  return SetEnvironmentVariableA(name.c_str(), eq + 1) ? 0 : -1;
#else
  return setenv(name.c_str(), eq + 1, 1) == 0 ? 0 : -1;
#endif
}
size_t TRT_GUEST_ABI sdl1_strlcpy(char* dst, const char* src, size_t size) {
  if (!src) return 0;
  size_t len = strlen(src);
  if (dst && size > 0) {
    size_t copy = len < size - 1 ? len : size - 1;
    memcpy(dst, src, copy);
    dst[copy] = 0;
  }
  return len;
}
size_t TRT_GUEST_ABI sdl1_strlcat(char* dst, const char* src, size_t size) {
  if (!dst || !src) return 0;
  size_t dlen = 0;
  while (dlen < size && dst[dlen]) ++dlen;
  size_t slen = strlen(src);
  if (dlen < size) {
    size_t room = size - dlen - 1;
    size_t copy = slen < room ? slen : room;
    memcpy(dst + dlen, src, copy);
    dst[dlen + copy] = 0;
  }
  return dlen + slen;
}

// ---- pthreadVC2 ----
constexpr i32 kEinval = 22, kEagain = 11, kEsrch = 3, kEbusy = 16,
              kEperm = 1;
struct pt_mutex {
  std::recursive_mutex m;
  std::thread::id owner{};
  int depth = 0;
};
struct pt_cond {
  std::mutex m;
  std::condition_variable cv;
  int waiters = 0;
};
struct pt_registry {
  std::mutex lock;
  std::unordered_map<uintptr_t, std::shared_ptr<pt_mutex>> mutexes;
  std::unordered_map<uintptr_t, std::shared_ptr<pt_cond>> conds;
  std::unordered_set<uintptr_t> attrs;
};
pt_registry& pt() {
  static pt_registry r;
  return r;
}
std::shared_ptr<pt_mutex> pt_mutex_for(void* key, bool create) {
  if (!key) return nullptr;
  std::lock_guard<std::mutex> g(pt().lock);
  auto it = pt().mutexes.find((uintptr_t)key);
  if (it != pt().mutexes.end()) return it->second;
  if (!create) return nullptr;
  auto m = std::make_shared<pt_mutex>();
  pt().mutexes[(uintptr_t)key] = m;
  return m;
}
std::shared_ptr<pt_cond> pt_cond_for(void* key, bool create) {
  if (!key) return nullptr;
  std::lock_guard<std::mutex> g(pt().lock);
  auto it = pt().conds.find((uintptr_t)key);
  if (it != pt().conds.end()) return it->second;
  if (!create) return nullptr;
  auto c = std::make_shared<pt_cond>();
  pt().conds[(uintptr_t)key] = c;
  return c;
}
i32 TRT_GUEST_ABI pt_attr_init(void* attr) {
  if (!attr) return kEinval;
  std::lock_guard<std::mutex> g(pt().lock);
  pt().attrs.insert((uintptr_t)attr);
  return 0;
}
i32 TRT_GUEST_ABI pt_attr_destroy(void* attr) {
  if (!attr) return kEinval;
  std::lock_guard<std::mutex> g(pt().lock);
  return pt().attrs.erase((uintptr_t)attr) ? 0 : kEinval;
}
i32 TRT_GUEST_ABI pt_attr_setschedparam(void* attr, const void* param) {
  (void)param;  // guest sched_param layout is not guessed; nothing reads
                // it back through the imported surface
  if (!attr) return kEinval;
  std::lock_guard<std::mutex> g(pt().lock);
  return pt().attrs.count((uintptr_t)attr) ? 0 : kEinval;
}
i32 TRT_GUEST_ABI pt_mutex_init(void* mutex, const void* attr) {
  (void)attr;
  if (!mutex) return kEinval;
  std::lock_guard<std::mutex> g(pt().lock);
  pt().mutexes[(uintptr_t)mutex] = std::make_shared<pt_mutex>();
  return 0;
}
i32 TRT_GUEST_ABI pt_mutex_destroy(void* mutex) {
  auto m = pt_mutex_for(mutex, false);
  if (!m) return kEinval;
  if (m->depth > 0) return kEbusy;
  std::lock_guard<std::mutex> g(pt().lock);
  pt().mutexes.erase((uintptr_t)mutex);
  return 0;
}
i32 TRT_GUEST_ABI pt_mutex_lock(void* mutex) {
  auto m = pt_mutex_for(mutex, true);  // static initializer auto-creates
  if (!m) return kEinval;
  m->m.lock();
  m->owner = std::this_thread::get_id();
  ++m->depth;
  return 0;
}
i32 TRT_GUEST_ABI pt_mutex_unlock(void* mutex) {
  auto m = pt_mutex_for(mutex, false);
  if (!m) return kEinval;
  if (m->depth <= 0 || m->owner != std::this_thread::get_id()) return kEperm;
  if (--m->depth == 0) m->owner = std::thread::id{};
  m->m.unlock();
  return 0;
}
i32 TRT_GUEST_ABI pt_cond_init(void* cond, const void* attr) {
  (void)attr;
  if (!cond) return kEinval;
  std::lock_guard<std::mutex> g(pt().lock);
  pt().conds[(uintptr_t)cond] = std::make_shared<pt_cond>();
  return 0;
}
i32 TRT_GUEST_ABI pt_cond_destroy(void* cond) {
  auto c = pt_cond_for(cond, false);
  if (!c) return kEinval;
  {
    std::lock_guard<std::mutex> g(c->m);
    if (c->waiters > 0) return kEbusy;
  }
  std::lock_guard<std::mutex> g(pt().lock);
  pt().conds.erase((uintptr_t)cond);
  return 0;
}
i32 TRT_GUEST_ABI pt_cond_signal(void* cond) {
  auto c = pt_cond_for(cond, true);
  if (!c) return kEinval;
  c->cv.notify_one();
  return 0;
}
i32 TRT_GUEST_ABI pt_cond_wait(void* cond, void* mutex) {
  auto c = pt_cond_for(cond, true);
  auto m = pt_mutex_for(mutex, false);
  if (!c || !m) return kEinval;
  if (m->depth <= 0 || m->owner != std::this_thread::get_id()) return kEperm;
  int depth = m->depth;
  m->depth = 0;
  m->owner = std::thread::id{};
  for (int i = 0; i < depth; ++i) m->m.unlock();
  {
    std::unique_lock<std::mutex> g(c->m);
    ++c->waiters;
    c->cv.wait(g);
    --c->waiters;
  }
  for (int i = 0; i < depth; ++i) m->m.lock();
  m->owner = std::this_thread::get_id();
  m->depth = depth;
  return 0;
}
i32 TRT_GUEST_ABI pt_create(void* thread, const void* attr,
                            void* start_routine, void* arg) {
  (void)thread; (void)attr; (void)start_routine; (void)arg;
  log_line("pthreadVC2: pthread_create -> EAGAIN (guest start routine "
           "cannot run on a host thread here)");
  return kEagain;
}
i32 TRT_GUEST_ABI pt_join(uintptr_t thread, void** retval) {
  (void)thread; (void)retval;
  return kEsrch;  // no pthreadVC2 thread was ever created here
}

// ---- libresample ----
struct resample_state {
  double min_factor = 0.0;
  double max_factor = 0.0;
  double phase = 0.0;      // fractional input position of next output
  float last = 0.0f;       // last input sample of the previous block
  bool have_last = false;
};
struct resample_registry {
  std::mutex lock;
  std::unordered_map<uintptr_t, std::shared_ptr<resample_state>> states;
  uintptr_t next_id = 0x1000;
};
resample_registry& rs() {
  static resample_registry r;
  return r;
}
std::shared_ptr<resample_state> rs_for(void* handle) {
  std::lock_guard<std::mutex> g(rs().lock);
  auto it = rs().states.find((uintptr_t)handle);
  return it == rs().states.end() ? nullptr : it->second;
}
void* TRT_GUEST_ABI rs_open(int high_quality, double min_factor,
                            double max_factor) {
  (void)high_quality;  // linear interpolation either way; documented
  if (!(min_factor > 0.0) || !(max_factor >= min_factor)) return nullptr;
  auto s = std::make_shared<resample_state>();
  s->min_factor = min_factor;
  s->max_factor = max_factor;
  std::lock_guard<std::mutex> g(rs().lock);
  uintptr_t id = rs().next_id++;
  rs().states[id] = s;
  return (void*)id;
}
i32 TRT_GUEST_ABI rs_process(void* handle, double factor, const float* in,
                             int in_len, int last_flag, int* in_used,
                             float* out, int out_len) {
  auto s = rs_for(handle);
  if (!s || !in || !out || in_len < 0 || out_len < 0 || !(factor > 0.0))
    return -1;
  int written = 0;
  while (written < out_len) {
    double pos = s->phase;
    int idx = (int)pos;
    if (idx >= in_len) break;
    if (idx + 1 >= in_len && !last_flag) break;  // need the next sample
    float a = in[idx];
    float b = idx + 1 < in_len ? in[idx + 1] : in[idx];
    double frac = pos - idx;
    out[written++] = (float)(a + (b - a) * frac);
    s->phase += 1.0 / factor;
  }
  int used = (int)s->phase;
  if (used > in_len) used = in_len;
  if (used < 0) used = 0;
  s->phase -= used;
  if (in_len > 0) {
    s->last = in[in_len - 1];
    s->have_last = true;
  }
  if (in_used) *in_used = used;
  return written;
}
i32 TRT_GUEST_ABI rs_reset(void* handle) {
  auto s = rs_for(handle);
  if (!s) return -1;
  s->phase = 0.0;
  s->have_last = false;
  return 0;
}
i32 TRT_GUEST_ABI rs_init(void* handle) {
  auto s = rs_for(handle);
  if (s) {
    s->phase = 0.0;
    s->have_last = false;
  }
  return 0;
}
void TRT_GUEST_ABI rs_close(void* handle) {
  std::lock_guard<std::mutex> g(rs().lock);
  rs().states.erase((uintptr_t)handle);
}
void TRT_GUEST_ABI rs_deinit(void* handle) { rs_close(handle); }

}  // namespace

extern "C" {

// ===================== msacm32 =====================
namespace {

// One open conversion stream. The handle is a real pointer to this object;
// closing it marks the magic dead so a stale handle is rejected instead of
// silently converting into freed memory.
constexpr u32 kAcmStreamMagic = 0x41434D53u;  // 'ACMS'
constexpr u32 kAcmStreamDead = 0x44454144u;

struct acm_stream {
  u32 magic = kAcmStreamMagic;
  trt_acm_fmt src;
  trt_acm_fmt dst;
};

// ACMSTREAMHEADER (64-bit): cbStruct@0, fdwStatus@4, dwUser@8, pbSrc@16,
// cbSrcLength@24, cbSrcLengthUsed@28, dwSrcUser@32, pbDst@40, cbDstLength@48,
// cbDstLengthUsed@52, dwDstUser@56, dwReservedDriver@64.
constexpr u32 kAcmHdrBytes = 144;
constexpr u32 kAcmStatusDone = 0x00010000;
constexpr u32 kAcmStatusPrepared = 0x00020000;
constexpr u32 kAcmStatusInQueue = 0x00040000;
constexpr u32 kAcmOpenQuery = 0x00000001;     // ACM_STREAMOPENF_QUERY
constexpr u32 kAcmSizeFromDest = 0x20000000;  // ACM_STREAMSIZEF_DESTINATION

std::mutex g_acm_mu;
std::unordered_set<acm_stream*> g_acm_streams;

acm_stream* acm_stream_of(void* h) {
  if (!h) return nullptr;
  auto* s = static_cast<acm_stream*>(h);
  std::lock_guard<std::mutex> lk(g_acm_mu);
  if (g_acm_streams.find(s) == g_acm_streams.end()) return nullptr;
  return s->magic == kAcmStreamMagic ? s : nullptr;
}

bool acm_stream_fmts(void* h, trt_acm_fmt* src_out, trt_acm_fmt* dst_out) {
  if (!h) return false;
  auto* s = static_cast<acm_stream*>(h);
  std::lock_guard<std::mutex> lk(g_acm_mu);
  if (g_acm_streams.find(s) == g_acm_streams.end() ||
      s->magic != kAcmStreamMagic)
    return false;
  if (src_out) *src_out = s->src;
  if (dst_out) *dst_out = s->dst;
  return true;
}

u32* acm_hdr_u32(void* hdr, u32 off) { return (u32*)((u8*)hdr + off); }

bool acm_hdr_ok(const void* hdr, u32 cb) {
  if (!hdr || cb < kAcmHdrBytes) return false;
  return *(const u32*)hdr >= kAcmHdrBytes;
}

void acm_log_refused(const char* what, const trt_acm_fmt& src,
                     const trt_acm_fmt& dst) {
  char line[144];
  snprintf(line, sizeof(line),
           "msacm32: %s tag %u->%u NOTPOSSIBLE (no decoder for that pair)", what,
           src.tag, dst.tag);
  log_line(line);
}

}  // namespace

u32 TRT_GUEST_ABI acm_GetVersion(void) {
  return 0x02200000;  // ACM 2.2 (the Win7-era version every game accepts)
}

u32 TRT_GUEST_ABI acm_StreamOpen(void** has_h, void* had, const void* wfx_src,
                                 const void* wfx_dst, void* filter, u64 cb,
                                 u64 inst, u32 flags) {
  (void)filter; (void)cb; (void)inst;
  if (has_h) *has_h = nullptr;
  // A driver handle only admits that driver's codecs and we install none; the
  // documented answer is INVALHANDLE rather than a stream that cannot convert.
  if (had) return MMSYSERR_INVALHANDLE_;
  trt_acm_fmt src, dst;
  if (!trt_acm_parse(wfx_src, &src) || !trt_acm_parse(wfx_dst, &dst))
    return MMSYSERR_INVALPARAM_;
  if (!trt_acm_supported(src.tag) || !trt_acm_dst_supported(dst)) {
    acm_log_refused("StreamOpen", src, dst);
    return (u32)ACMERR_NOTPOSSIBLE_;
  }
  if (flags & kAcmOpenQuery) return MMSYSERR_NOERROR_;  // validate only
  if (!has_h) return MMSYSERR_INVALPARAM_;
  auto* s = new acm_stream();
  s->src = src;
  s->dst = dst;
  {
    std::lock_guard<std::mutex> lk(g_acm_mu);
    g_acm_streams.insert(s);
  }
  *has_h = (void*)s;
  return MMSYSERR_NOERROR_;
}
u32 TRT_GUEST_ABI acm_StreamPrepareHeader(void* h, void* hdr, u32 cb) {
  if (!acm_stream_of(h)) return MMSYSERR_INVALHANDLE_;
  if (!acm_hdr_ok(hdr, cb)) return MMSYSERR_INVALPARAM_;
  const u32 src_len = *acm_hdr_u32(hdr, 24);
  const u32 dst_len = *acm_hdr_u32(hdr, 48);
  if (!src_len || !dst_len) return MMSYSERR_INVALPARAM_;
  if (!*(const void* const*)((u8*)hdr + 16) || !*(void**)((u8*)hdr + 40))
    return MMSYSERR_INVALPARAM_;
  *acm_hdr_u32(hdr, 28) = 0;
  *acm_hdr_u32(hdr, 52) = 0;
  // M-22: PrepareHeader sets PREPARED only. DONE means the conversion
  // finished (StreamConvert sets it) — the old code marked the header DONE
  // at prepare time, so a game polling for completion believed an
  // unconverted buffer was ready.
  *acm_hdr_u32(hdr, 4) =
      (*acm_hdr_u32(hdr, 4) | kAcmStatusPrepared) & ~kAcmStatusDone;
  return MMSYSERR_NOERROR_;
}
u32 TRT_GUEST_ABI acm_StreamUnprepareHeader(void* h, void* hdr, u32 cb) {
  if (!acm_stream_of(h)) return MMSYSERR_INVALHANDLE_;
  if (!acm_hdr_ok(hdr, cb)) return MMSYSERR_INVALPARAM_;
  *acm_hdr_u32(hdr, 4) &=
      ~(kAcmStatusPrepared | kAcmStatusDone | kAcmStatusInQueue);
  return MMSYSERR_NOERROR_;
}
u32 TRT_GUEST_ABI acm_StreamConvert(void* h, void* hdr, u32 cb) {
  trt_acm_fmt src{}, dst{};
  if (!acm_stream_fmts(h, &src, &dst)) return MMSYSERR_INVALHANDLE_;
  if (!acm_hdr_ok(hdr, cb)) return MMSYSERR_INVALPARAM_;
  const u32 status = *acm_hdr_u32(hdr, 4);
  if (!(status & kAcmStatusPrepared)) return (u32)ACMERR_UNPREPARED_;
  const void* src_p = *(const void* const*)((u8*)hdr + 16);
  void* dst_p = *(void**)((u8*)hdr + 40);
  const u32 src_len = *acm_hdr_u32(hdr, 24);
  const u32 dst_len = *acm_hdr_u32(hdr, 48);
  u32 used_in = 0, used_out = 0;
  if (trt_acm_convert(src, dst, src_p, src_len, dst_p, dst_len, &used_in,
                      &used_out) != 0) {
    acm_log_refused("StreamConvert", src, dst);
    return (u32)ACMERR_NOTPOSSIBLE_;
  }
  *acm_hdr_u32(hdr, 28) = used_in;
  *acm_hdr_u32(hdr, 52) = used_out;
  *acm_hdr_u32(hdr, 4) = (status | kAcmStatusDone) & ~kAcmStatusInQueue;
  return MMSYSERR_NOERROR_;
}
u32 TRT_GUEST_ABI acm_StreamReset(void* h, u64 flags) {
  (void)flags;
  return acm_stream_of(h) ? MMSYSERR_NOERROR_ : MMSYSERR_INVALHANDLE_;
}
u32 TRT_GUEST_ABI acm_StreamClose(void* h, u32) {
  acm_stream* s = nullptr;
  {
    if (!h) return MMSYSERR_INVALHANDLE_;
    auto* cand = static_cast<acm_stream*>(h);
    std::lock_guard<std::mutex> lk(g_acm_mu);
    auto it = g_acm_streams.find(cand);
    if (it == g_acm_streams.end()) return MMSYSERR_INVALHANDLE_;  // double close is refused, not ignored
    s = *it;
    g_acm_streams.erase(it);
    if (s->magic != kAcmStreamMagic) s = nullptr;
    else s->magic = kAcmStreamDead;
  }
  delete s;
  return MMSYSERR_NOERROR_;
}
u32 TRT_GUEST_ABI acm_StreamSize(void* h, u32 in_bytes, u32* out_bytes,
                                u32 flags) {
  trt_acm_fmt src{}, dst{};
  if (!acm_stream_fmts(h, &src, &dst)) return MMSYSERR_INVALHANDLE_;
  if (!out_bytes) return MMSYSERR_INVALPARAM_;
  *out_bytes = (flags & kAcmSizeFromDest)
                   ? trt_acm_in_size(src, dst, in_bytes)
                   : trt_acm_out_size(src, dst, in_bytes);
  return *out_bytes ? MMSYSERR_NOERROR_ : (u32)ACMERR_NOTPOSSIBLE_;
}
u32 TRT_GUEST_ABI acm_FormatSuggest(void* had, const void* src, void* dst,
                                   u32 cb, u32 flags) {
  (void)had; (void)flags;
  trt_acm_fmt s;
  if (!src || !dst || cb < 18 || !trt_acm_parse(src, &s))
    return MMSYSERR_INVALPARAM_;
  // PCM at the source's channel count and rate: the shape the sink accepts.
  u8* p = (u8*)dst;
  memset(p, 0, cb);
  *(u16*)(p + 0) = TRT_ACM_TAG_PCM;
  *(u16*)(p + 2) = s.channels;
  *(u32*)(p + 4) = s.rate;
  *(u16*)(p + 14) = 16;
  *(u16*)(p + 12) = (u16)(s.channels * 2);
  *(u32*)(p + 8) = s.rate * s.channels * 2;
  return MMSYSERR_NOERROR_;
}
u32 TRT_GUEST_ABI acm_FormatTagEnum(void*, void* out, u32* size, u32) {
  // ACMFORMATTAGDETAILS: cbStruct(+0), dwFormatTagIndex(+4),
  // dwFormatTag(+8), cbFormatSize(+12), szFormatTag(+16...).
  // The list is exactly what the codec engine can decode; advertising more
  // would send a title into acmStreamOpen for a tag that must then fail.
  static const u16 k_tags[] = {TRT_ACM_TAG_PCM,     TRT_ACM_TAG_MS_ADPCM,
                               TRT_ACM_TAG_IMA_ADPCM, TRT_ACM_TAG_MULAW,
                               TRT_ACM_TAG_ALAW,    TRT_ACM_TAG_FLOAT};
  if (!out || !size || *size < 16) return MMSYSERR_ERROR_;
  u32* p = (u32*)out;
  const u32 idx = p[1];
  if (idx >= sizeof(k_tags) / sizeof(k_tags[0])) return MMSYSERR_ERROR_;
  p[2] = k_tags[idx];
  p[3] = 18;  // cbFormatSize of WAVEFORMATEX
  return MMSYSERR_NOERROR_;
}
u32 TRT_GUEST_ABI acm_FormatEnum(void*, void* out, u32* size, u32, u32) {
  // one PCM 44.1kHz stereo 16-bit format
  if (!out || !size || *size < 16) return MMSYSERR_ERROR_;
  u32* p = (u32*)out;
  u32 idx = p[1];
  if (idx == 0) {
    p[2] = 1;      // WAVE_FORMAT_PCM
    p[3] = 18;     // cbFormatSize
    return MMSYSERR_NOERROR_;
  }
  return MMSYSERR_ERROR_;
}
u32 TRT_GUEST_ABI acm_GetDriverHandle(void**, u32) {
  return MMSYSERR_ERROR_;  // no codecs installed
}
u32 TRT_GUEST_ABI acm_DriverEnum(void*, u32, u32) {
  return MMSYSERR_NOERROR_;  // zero drivers: engines stop probing
}
u32 TRT_GUEST_ABI acm_DriverID(void*, void**, u32) {
  return MMSYSERR_ERROR_;
}

// ===================== msvfw32 =====================
u32 TRT_GUEST_ABI msvfw_ICOpen(u32, u32, u32) {
  char line[80];
  snprintf(line, sizeof(line), "msvfw32: ICOpen (no AVI codecs)");
  log_line(line);
  return 0;  // NULL handle -> engine skips AVI logos
}
u32 TRT_GUEST_ABI msvfw_ICSendMessage(void*, u32, u32, u32) {
  return MMSYSERR_ERROR_;
}
u32 TRT_GUEST_ABI msvfw_ICInfo(u32, u32, void*) {
  return 0;  // no codec found
}
u32 TRT_GUEST_ABI msvfw_DrawDibOpen(void) {
  return 0;  // NULL -> engine falls back to D3D blits
}
u32 TRT_GUEST_ABI msvfw_AVISendMessage(void*, u32, u32, u32) {
  return MMSYSERR_ERROR_;
}
u32 TRT_GUEST_ABI msvfw_MCIWndRegisterClass(void) { return 0; }

// ===================== winspool.drv =====================
u32 TRT_GUEST_ABI wsp_OpenPrinterW(const void*, void** h, void*) {
  if (h) *h = nullptr;
  return 0;  // FALSE: no printer
}
u32 TRT_GUEST_ABI wsp_OpenPrinterA(const void*, void** h, void*) {
  if (h) *h = nullptr;
  return 0;
}
u32 TRT_GUEST_ABI wsp_ClosePrinterW(void*) { return 1; }
u32 TRT_GUEST_ABI wsp_EnumPrintersW(u32, const void*, u32, u8* buf, u32 buf_len,
                                    u32* needed, u32* returned) {
  if (needed) *needed = 0;
  if (returned) *returned = 0;
  (void)buf; (void)buf_len;
  char line[64];
  snprintf(line, sizeof(line), "winspool: EnumPrintersW (0 printers)");
  log_line(line);
  return 0;  // FALSE: no printers, engines skip print features
}
u32 TRT_GUEST_ABI wsp_EnumPrintersA(u32, const void*, u32, u8* buf, u32 buf_len,
                                    u32* needed, u32* returned) {
  return wsp_EnumPrintersW(0, nullptr, 0, buf, buf_len, needed, returned);
}
u32 TRT_GUEST_ABI wsp_GetDefaultPrinterW(void* /*buf*/, u32* size) {
  if (size) *size = 0;
  return 0;  // ERROR_FILE_NOT_FOUND by GetLastError semantics; FALSE
}
u32 TRT_GUEST_ABI wsp_GetPrinterW(void*, u32, u8*, u32, u32* needed) {
  if (needed) *needed = 0;
  return 0;
}
u32 TRT_GUEST_ABI wsp_GetJobA(void*, u32, u32, u8*, u32, u32* needed) {
  if (needed) *needed = 0;
  return 0;
}
u32 TRT_GUEST_ABI wsp_GetJobW(void*, u32, u32, u8*, u32, u32* needed) {
  if (needed) *needed = 0;
  return 0;
}
// DocumentPropertiesA: there is no printer driver, but callers query the
// DEVMODEA size (mode 0) and then fill a default DEVMODEA (DM_OUT_BUFFER).
// DEVMODEA is 156 bytes: dmDeviceName[32] at 0, dmSpecVersion u16 at 32,
// dmDriverVersion u16 at 34, dmSize u16 at 36, dmFields u32 at 40,
// dmOrientation i16 at 44, dmPaperSize i16 at 46, dmCopies i16 at 54.
static constexpr u32 k_devmodea_size = 156;
i32 TRT_GUEST_ABI wsp_DocumentPropertiesA(void* hwnd, void* printer,
                                          const char* device, void* out,
                                          const void* in, u32 mode) {
  (void)hwnd; (void)printer;
  if (mode == 0) return (i32)k_devmodea_size;  // size query
  if (mode & 0x2u /*DM_OUT_BUFFER*/) {
    if (!out) return -1;
    if (mode & 0x1u /*DM_IN_BUFFER*/) {
      if (!in) return -1;
      const u16 in_size = *(const u16*)((const u8*)in + 36);
      if (in_size < 36u || in_size > k_devmodea_size) return -1;
    }
    u8* dm = (u8*)out;
    memset(dm, 0, k_devmodea_size);
    *(u16*)(dm + 32) = 0x0401;  // dmSpecVersion (DEVMODEA)
    *(u16*)(dm + 34) = 0x0400;  // dmDriverVersion
    *(u16*)(dm + 36) = (u16)k_devmodea_size;  // dmSize
    *(u32*)(dm + 40) = 0x00000001u | 0x00000002u | 0x00000100u |
                       0x00000400u;  // orientation|paper|copies|quality
    *(i16*)(dm + 44) = 1;   // dmOrientation = DMORIENT_PORTRAIT
    *(i16*)(dm + 46) = 1;   // dmPaperSize = DMPAPER_LETTER
    *(i16*)(dm + 54) = 1;   // dmCopies
    *(i16*)(dm + 58) = 600; // dmPrintQuality
    const char* src = device;
    if (!src && (mode & 0x1u) && in) src = (const char*)in;
    if (src) {
      size_t n = 0;
      while (n < 31 && src[n]) { dm[n] = (u8)src[n]; ++n; }
    }
    return 1;  // IDOK
  }
  return 1;  // DM_IN_BUFFER only / other: IDOK, no output
}


// ---- run390: wmvcore.dll (GTA Vice City Nextgen) ------------------------
// Windows Media Format SDK creators. No WMF reader/writer exists on the
// console, so each creator nulls its out pointer and answers E_NOTIMPL
// honestly; a guest probing for intro-video playback falls back instead
// of binding to a fake IWMReader.
static i32 TRT_GUEST_ABI wmv_create_reader(void* cert, u32 rights,
                                           void** out) {
  (void)cert; (void)rights;
  if (!out) return (i32)0x80004003;  // E_POINTER
  *out = nullptr;
  log_line("wmvcore: WMCreateReader -> E_NOTIMPL (no WMF reader here)");
  return (i32)0x80004001;  // E_NOTIMPL
}
static i32 TRT_GUEST_ABI wmv_create_sync_reader(void* cert, u32 rights,
                                                void** out) {
  (void)cert; (void)rights;
  if (!out) return (i32)0x80004003;
  *out = nullptr;
  log_line("wmvcore: WMCreateSyncReader -> E_NOTIMPL (no WMF reader here)");
  return (i32)0x80004001;
}
static i32 TRT_GUEST_ABI wmv_create_writer(void* unk, void** out) {
  (void)unk;
  if (!out) return (i32)0x80004003;
  *out = nullptr;
  log_line("wmvcore: WMCreateWriter -> E_NOTIMPL (no WMF writer here)");
  return (i32)0x80004001;
}
static i32 TRT_GUEST_ABI wmv_create_profile_manager(void** out) {
  if (!out) return (i32)0x80004003;
  *out = nullptr;
  log_line("wmvcore: WMCreateProfileManager -> E_NOTIMPL");
  return (i32)0x80004001;
}
static i32 TRT_GUEST_ABI wmv_create_writer_file_sink(void** out) {
  if (!out) return (i32)0x80004003;
  *out = nullptr;
  log_line("wmvcore: WMCreateWriterFileSink -> E_NOTIMPL");
  return (i32)0x80004001;
}

// ---- run390: mantle64.dll (Thief) ---------------------------------------
// AMD Mantle is a dead API with no driver on the console. Every gr*
// entry answers GR_ERROR_UNAVAILABLE (-2) so the game takes its D3D
// fallback path instead of failing to bind the module at all.
static i32 TRT_GUEST_ABI mantle_unavailable(void* a, void* b, void* c,
                                            void* d) {
  (void)a; (void)b; (void)c; (void)d;
  return -2;  // GR_ERROR_UNAVAILABLE
}

int trt_bridge_register_mmedia(void) {
  static const trt_named_fn k_acm[] = {
      {"acmGetVersion", (void*)&acm_GetVersion},
      {"acmStreamOpen", (void*)&acm_StreamOpen},
      {"acmStreamPrepareHeader", (void*)&acm_StreamPrepareHeader},
      {"acmStreamUnprepareHeader", (void*)&acm_StreamUnprepareHeader},
      {"acmStreamConvert", (void*)&acm_StreamConvert},
      {"acmStreamReset", (void*)&acm_StreamReset},
      {"acmStreamClose", (void*)&acm_StreamClose},
      {"acmStreamSize", (void*)&acm_StreamSize},
      {"acmFormatSuggest", (void*)&acm_FormatSuggest},
      {"acmFormatTagEnumW", (void*)&acm_FormatTagEnum},
      {"acmFormatTagEnumA", (void*)&acm_FormatTagEnum},
      {"acmFormatEnumW", (void*)&acm_FormatEnum},
      {"acmFormatEnumA", (void*)&acm_FormatEnum},
      {"acmGetDriverHandle", (void*)&acm_GetDriverHandle},
      {"acmDriverEnum", (void*)&acm_DriverEnum},
      {"acmDriverID", (void*)&acm_DriverID},
  };
  trt_module_register("msacm32.dll", TRT_ROUTE_BUILTIN, k_acm,
                      (int)(sizeof(k_acm) / sizeof(k_acm[0])));

  static const trt_named_fn k_vfw[] = {
      {"ICOpen", (void*)&msvfw_ICOpen},
      {"ICSendMessage", (void*)&msvfw_ICSendMessage},
      {"ICInfo", (void*)&msvfw_ICInfo},
      {"DrawDibOpen", (void*)&msvfw_DrawDibOpen},
      {"AVISendMessage", (void*)&msvfw_AVISendMessage},
      {"MCIWndRegisterClass", (void*)&msvfw_MCIWndRegisterClass},
  };
  trt_module_register("msvfw32.dll", TRT_ROUTE_BUILTIN, k_vfw,
                      (int)(sizeof(k_vfw) / sizeof(k_vfw[0])));

  static const trt_named_fn k_wsp[] = {
      {"OpenPrinterW", (void*)&wsp_OpenPrinterW},
      {"OpenPrinterA", (void*)&wsp_OpenPrinterA},
      {"ClosePrinterW", (void*)&wsp_ClosePrinterW},
      {"ClosePrinterA", (void*)&wsp_ClosePrinterW},
      {"EnumPrintersW", (void*)&wsp_EnumPrintersW},
      {"EnumPrintersA", (void*)&wsp_EnumPrintersA},
      {"GetDefaultPrinterW", (void*)&wsp_GetDefaultPrinterW},
      {"GetPrinterW", (void*)&wsp_GetPrinterW},
      {"GetJobA", (void*)&wsp_GetJobA},
      {"GetJobW", (void*)&wsp_GetJobW},
      {"DocumentPropertiesA", (void*)&wsp_DocumentPropertiesA},
  };
  trt_module_register("winspool.drv", TRT_ROUTE_BUILTIN, k_wsp,
                      (int)(sizeof(k_wsp) / sizeof(k_wsp[0])));
  static const trt_named_fn k_wmvcore[] = {
      {"WMCreateReader", (void*)&wmv_create_reader},
      {"WMCreateSyncReader", (void*)&wmv_create_sync_reader},
      {"WMCreateWriter", (void*)&wmv_create_writer},
      {"WMCreateProfileManager", (void*)&wmv_create_profile_manager},
      {"WMCreateWriterFileSink", (void*)&wmv_create_writer_file_sink},
  };
  trt_module_register("wmvcore.dll", TRT_ROUTE_BUILTIN, k_wmvcore,
                      (int)(sizeof(k_wmvcore) / sizeof(k_wmvcore[0])));
  static const trt_named_fn k_mantle64[] = {
      {"grAttachImageViewDescriptors", (void*)&mantle_unavailable},
      {"grAttachMemoryViewDescriptors", (void*)&mantle_unavailable},
      {"grAttachSamplerDescriptors", (void*)&mantle_unavailable},
      {"grBeginCommandBuffer", (void*)&mantle_unavailable},
      {"grBeginDescriptorSetUpdate", (void*)&mantle_unavailable},
      {"grClearDescriptorSetSlots", (void*)&mantle_unavailable},
      {"grCmdBeginQuery", (void*)&mantle_unavailable},
      {"grCmdBindDescriptorSet", (void*)&mantle_unavailable},
      {"grCmdBindPipeline", (void*)&mantle_unavailable},
      {"grCmdBindStateObject", (void*)&mantle_unavailable},
      {"grCmdBindTargets", (void*)&mantle_unavailable},
      {"grCmdCopyImage", (void*)&mantle_unavailable},
      {"grCmdCopyMemory", (void*)&mantle_unavailable},
      {"grCmdDbgMarkerBegin", (void*)&mantle_unavailable},
      {"grCmdDbgMarkerEnd", (void*)&mantle_unavailable},
      {"grCmdDispatch", (void*)&mantle_unavailable},
      {"grCmdDraw", (void*)&mantle_unavailable},
      {"grCmdEndQuery", (void*)&mantle_unavailable},
      {"grCmdResetQueryPool", (void*)&mantle_unavailable},
      {"grCmdSetEvent", (void*)&mantle_unavailable},
      {"grCreateColorBlendState", (void*)&mantle_unavailable},
      {"grCreateCommandBuffer", (void*)&mantle_unavailable},
      {"grCreateComputePipeline", (void*)&mantle_unavailable},
      {"grCreateDepthStencilState", (void*)&mantle_unavailable},
      {"grCreateDescriptorSet", (void*)&mantle_unavailable},
      {"grCreateMsaaState", (void*)&mantle_unavailable},
      {"grCreateRasterState", (void*)&mantle_unavailable},
      {"grCreateSampler", (void*)&mantle_unavailable},
      {"grCreateShader", (void*)&mantle_unavailable},
      {"grCreateViewportState", (void*)&mantle_unavailable},
      {"grDestroyDevice", (void*)&mantle_unavailable},
      {"grDestroyObject", (void*)&mantle_unavailable},
      {"grEndCommandBuffer", (void*)&mantle_unavailable},
      {"grEndDescriptorSetUpdate", (void*)&mantle_unavailable},
      {"grGetEventStatus", (void*)&mantle_unavailable},
      {"grGetGpuInfo", (void*)&mantle_unavailable},
      {"grGetMultiGpuCompatibility", (void*)&mantle_unavailable},
      {"grGetQueryPoolResults", (void*)&mantle_unavailable},
      {"grInitAndEnumerateGpus", (void*)&mantle_unavailable},
      {"grLoadPipeline", (void*)&mantle_unavailable},
      {"grQueueSubmit", (void*)&mantle_unavailable},
      {"grQueueWaitIdle", (void*)&mantle_unavailable},
      {"grResetCommandBuffer", (void*)&mantle_unavailable},
      {"grResetEvent", (void*)&mantle_unavailable},
      {"grStorePipeline", (void*)&mantle_unavailable},
      {"grWaitQueueSemaphore", (void*)&mantle_unavailable},
      {"grWsiWinQueuePresent", (void*)&mantle_unavailable},
      {"grWsiWinReleaseFullscreenOwnership", (void*)&mantle_unavailable},
  };
  trt_module_register("mantle64.dll", TRT_ROUTE_BUILTIN, k_mantle64,
                      (int)(sizeof(k_mantle64) / sizeof(k_mantle64[0])));
  static const trt_named_fn k_sdl1[] = {
      {"SDL_AllocRW", (void*)&sdl1_AllocRW},
      {"SDL_CreateRGBSurface", (void*)&sdl1_CreateRGBSurface},
      {"SDL_EnableKeyRepeat", (void*)&sdl1_EnableKeyRepeat},
      {"SDL_Flip", (void*)&sdl1_Flip},
      {"SDL_FreeRW", (void*)&sdl1_FreeRW},
      {"SDL_FreeSurface", (void*)&sdl1_FreeSurface},
      {"SDL_GL_SetAttribute", (void*)&sdl1_GL_SetAttribute},
      {"SDL_GL_SwapBuffers", (void*)&sdl1_GL_SwapBuffers},
      {"SDL_GetKeyName", (void*)&sdl1_GetKeyName},
      {"SDL_GetWMInfo", (void*)&sdl1_GetWMInfo},
      {"SDL_Init", (void*)&sdl1_Init},
      {"SDL_JoystickEventState", (void*)&sdl1_JoystickEventState},
      {"SDL_JoystickNumAxes", (void*)&sdl1_JoystickNumAxes},
      {"SDL_JoystickNumButtons", (void*)&sdl1_JoystickNumButtons},
      {"SDL_LockAudio", (void*)&sdl1_LockAudio},
      {"SDL_MapRGB", (void*)&sdl1_MapRGB},
      {"SDL_PollEvent", (void*)&sdl1_PollEvent},
      {"SDL_Quit", (void*)&sdl1_Quit},
      {"SDL_RWFromFP", (void*)&sdl1_RWFromFP},
      {"SDL_RWFromMem", (void*)&sdl1_RWFromMem},
      {"SDL_SetModuleHandle", (void*)&sdl1_SetModuleHandle},
      {"SDL_SetVideoMode", (void*)&sdl1_SetVideoMode},
      {"SDL_ShowCursor", (void*)&sdl1_ShowCursor},
      {"SDL_UnlockAudio", (void*)&sdl1_UnlockAudio},
      {"SDL_UpperBlit", (void*)&sdl1_UpperBlit},
      {"SDL_getenv", (void*)&sdl1_getenv},
      {"SDL_putenv", (void*)&sdl1_putenv},
      {"SDL_strlcat", (void*)&sdl1_strlcat},
      {"SDL_strlcpy", (void*)&sdl1_strlcpy},
  };
  trt_module_register("SDL.dll", TRT_ROUTE_BUILTIN, k_sdl1,
                      (int)(sizeof(k_sdl1) / sizeof(k_sdl1[0])));
  static const trt_named_fn k_pthreadvc2[] = {
      {"pthread_attr_destroy", (void*)&pt_attr_destroy},
      {"pthread_attr_init", (void*)&pt_attr_init},
      {"pthread_attr_setschedparam", (void*)&pt_attr_setschedparam},
      {"pthread_cond_destroy", (void*)&pt_cond_destroy},
      {"pthread_cond_init", (void*)&pt_cond_init},
      {"pthread_cond_signal", (void*)&pt_cond_signal},
      {"pthread_cond_wait", (void*)&pt_cond_wait},
      {"pthread_create", (void*)&pt_create},
      {"pthread_join", (void*)&pt_join},
      {"pthread_mutex_destroy", (void*)&pt_mutex_destroy},
      {"pthread_mutex_init", (void*)&pt_mutex_init},
      {"pthread_mutex_lock", (void*)&pt_mutex_lock},
      {"pthread_mutex_unlock", (void*)&pt_mutex_unlock},
  };
  trt_module_register("pthreadVC2.dll", TRT_ROUTE_BUILTIN, k_pthreadvc2,
                      (int)(sizeof(k_pthreadvc2) / sizeof(k_pthreadvc2[0])));
  static const trt_named_fn k_libresample[] = {
      {"resample_close", (void*)&rs_close},
      {"resample_deinit", (void*)&rs_deinit},
      {"resample_init", (void*)&rs_init},
      {"resample_open", (void*)&rs_open},
      {"resample_process", (void*)&rs_process},
      {"resample_reset", (void*)&rs_reset},
  };
  trt_module_register("libresample.dll", TRT_ROUTE_BUILTIN, k_libresample,
                      (int)(sizeof(k_libresample) / sizeof(k_libresample[0])));
  return 0;
}

}  // extern "C"
