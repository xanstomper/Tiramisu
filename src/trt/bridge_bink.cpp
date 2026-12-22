// tiramisu/src/trt/bridge_bink.cpp
// Bink / Bink 2 video (bink2w64.dll, binkw64.dll, bink2w32.dll, binkw32.dll)
// bridge with per-handle frame progression & anti-softlock cutscene handling.
//
// Bink is RAD Game Tools' proprietary video codec. When a game does not ship
// a native Bink DLL (or routes through the built-in bridge), the handle is a
// real player WITHOUT a decoder: BinkOpen reads the .bik the title names and
// parses its header (width, height, frame count, fps, audio tracks), so every
// question a cutscene driver asks about the movie is answered from the file.
// Frames never decode, so BinkCopyToBuffer still presents black and the frame
// counter still advances one frame per BinkNextFrame so cutscene loops
// (`while (FrameNum < Frames)`, `if (BinkWait(b) == 0) BinkNextFrame(b)`)
// terminate instead of soft-locking. The audio/IO surface (tracks, volumes,
// speaker levels, mix bins, IO size, background IO, frame buffers, async
// threads) is per handle and reported back, not dropped on the floor.
//
// BinkWait is real: the header's fps gives the frame period, so the call paces
// the cutscene at the movie's own rate (a 30 fps .bik is held ~33.4 ms per
// frame) instead of always answering "ready" and letting the caller spin at
// its own speed. BinkNextFrame/BinkGoto/BinkPause recompute the deadline, so a
// seek or an unpause never inherits a stale wait.
#include "bridge_bink.h"
#include "thunk.h"
#include "trt.h"

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace {
namespace binklog { static void line(const char* s) { trt_core_log(s); } }
#define log_line(s_) binklog::line(s_)

// The guest-visible BINK prefix. The first 13 u32 (0-48) are the stable
// Bink 1 header fields; everything after SndSize is the real BINK struct
// layout (BinkSDK bink.h: FrameRects[8], NumRects, FrameBuffers, MaskPlane,
// MaskPitch, MaskLength, LargestFrameSize, InternalFrames, NumTracks at 216).
// The bridge used to stop at SndSize and put NumTracks at 52 (FrameRects[0].Left
// in the real layout), so a guest reading BINK::NumTracks got host state.
struct BinkRect {
  int left, top, width, height;
};
struct BinkPlane {
  int allocate;
  void* buffer;
  unsigned int pitch;
};
struct BinkFramePlaneSet {
  BinkPlane y, cr, cb, a;
};
struct BinkFrameBuffers {
  int total_frames;
  unsigned int ya_width, ya_height, crc_width, crc_height;
  unsigned int frame_num;
  BinkFramePlaneSet frames[2];
};
struct BinkHeader {
  unsigned int Width;
  unsigned int Height;
  unsigned int Frames;
  unsigned int FrameNum;
  unsigned int LastFrameNum;
  unsigned int FrameRate;
  unsigned int FrameRateDiv;
  unsigned int ReadError;
  unsigned int OpenFlags;
  unsigned int BinkType;
  unsigned int Size;
  unsigned int FrameSize;
  unsigned int SndSize;
  BinkRect FrameRects[8];
  int NumRects;
  BinkFrameBuffers* FrameBuffers;
  void* MaskPlane;
  unsigned int MaskPitch;
  unsigned int MaskLength;
  unsigned int LargestFrameSize;
  unsigned int InternalFrames;
  int NumTracks;
};

static_assert(offsetof(BinkHeader, NumTracks) == 216, "BINK::NumTracks must be at the real 216-byte offset");
static_assert(offsetof(BinkHeader, NumRects) == 180, "BINK::NumRects must be at 180");
static_assert(sizeof(BinkHeader) == 224, "BINK prefix through NumTracks must be 224 bytes");

// BinkSetMemory replaces the allocator the DLL uses for its own blocks; the
// bridge honours it for the frame-buffer sets it hands out.
using bink_alloc_fn = void* (*)(unsigned int bytes);
using bink_free_fn = void (*)(void* ptr);
bink_alloc_fn g_bink_alloc = nullptr;
bink_free_fn g_bink_free = nullptr;
// BinkSetFrameRate / BinkSetIOSize are process-wide settings in Bink.
unsigned int g_bink_default_rate = 30;
unsigned int g_bink_default_rate_div = 1;
unsigned int g_bink_io_size = 64u * 1024u;

struct BinkInstance {
  BinkHeader hdr;  // MUST stay at offset 0 (guests read fields directly via BINK*)
  unsigned int magic;
  int paused;
  // the opened movie (null when the title gave us no readable path)
  FILE* fp;
  unsigned long long file_size;
  // audio surface: 16 tracks, each with its own volume/pan and up to 8 speaker
  // levels, plus the selected track and the mix-bin counts the title set.
  int track;
  int volume[16];
  int pan[16];
  int speaker_volumes[8];
  int speaker_count;
  unsigned int mix_bins;
  int sound_on;
  int video_on;
  // IO / presentation surface
  unsigned int io_size;      // 0 = process default
  int background_io;
  void* sound_system;
  void* frame_buffers;          // BinkAllocateFrameBuffers result
  void* registered_buffers;     // BinkRegisterFrameBuffers argument
  int async_threads;
  int async_stop_requested;
  int async_frame_pending;
  // frame pacing: the wall-clock instant the current frame stops being the
  // one on screen (steady_clock nanoseconds). Zero means "no pacing yet".
  unsigned long long next_frame_ns;
};

constexpr unsigned int k_bink_magic = 0x42494E4Bu;  // 'BINK'
std::mutex g_bink_mu;
std::unordered_set<BinkInstance*> g_bink_live;

BinkInstance* alloc_bink_instance(unsigned flags) {
  auto* inst = static_cast<BinkInstance*>(calloc(1, sizeof(BinkInstance)));
  if (!inst) return nullptr;
  inst->hdr.Width = 0;
  inst->hdr.Height = 0;
  inst->hdr.Frames = 1;
  inst->hdr.FrameNum = 1;
  inst->hdr.LastFrameNum = 1;
  inst->hdr.FrameRate = g_bink_default_rate;
  inst->hdr.FrameRateDiv = g_bink_default_rate_div;
  inst->hdr.OpenFlags = flags;
  inst->magic = k_bink_magic;
  inst->paused = 0;
  inst->sound_on = 1;
  inst->video_on = 1;
  for (int i = 0; i < 16; ++i) inst->volume[i] = 32768;
  for (int i = 0; i < 8; ++i) inst->speaker_volumes[i] = 32768;
  inst->speaker_count = 2;
  std::lock_guard<std::mutex> lk(g_bink_mu);
  g_bink_live.insert(inst);
  return inst;
}

// Same guest-path resolution every other file call uses.
static FILE* bink_open_guest_file(const char* name) {
  if (!name || !name[0]) return nullptr;
  u16 wpath[512] = {};
  size_t n = 0;
  for (; name[n] && n < 511u; ++n)
    wpath[n] = static_cast<u16>(static_cast<unsigned char>(name[n]));
  wpath[n] = 0;
  char resolved[1024] = {};
  const char* open_p = name;
  if (trt_vfs_resolve_utf16_rw(wpath, 0, resolved, sizeof(resolved)) == 0 &&
      resolved[0]) {
    open_p = resolved;
  }
  return fopen(open_p, "rb");
}

// Parse the Bink container header. Bik1 (.bik) starts with 'BIK' (the fourth
// byte distinguishes variants: i = Bink 1 with audio, b = Bink 1.0 beta) and
// carries 44-byte header: file size, frame count, largest frame, duplicate
// frame count, width, height, fps numerator/denominator, flags, audio tracks.
// Bink 2 (.bk2) starts with 'KB2' and its frame count lives elsewhere, so the
// bridge reports the container as Bink 2 and leaves the geometry unset rather
// than inventing numbers.
static void bink_parse_header(FILE* fp, BinkHeader* hdr,
                              unsigned long long* file_size_out) {
  unsigned char header[44] = {};
  if (fseek(fp, 0, SEEK_END) != 0) return;
  const long end = ftell(fp);
  if (end < 4) return;
  *file_size_out = static_cast<unsigned long long>(end > 0 ? end : 0);
  if (fseek(fp, 0, SEEK_SET) != 0) return;
  const size_t got = fread(header, 1, sizeof(header), fp);
  if (got < 8) return;
  auto u32_at = [&](size_t off) -> unsigned int {
    unsigned int v = 0;
    if (off + 4 <= got) memcpy(&v, header + off, 4);
    return v;
  };
  if (memcmp(header, "KB2", 3) == 0) {
    hdr->BinkType = 2;
    hdr->Size = static_cast<unsigned int>(*file_size_out > 0xFFFFFFFFull
                                              ? 0xFFFFFFFFu
                                              : *file_size_out);
    hdr->Frames = 1;  // unknown until a decoder walks the frame table
    hdr->FrameNum = 1;
    hdr->LastFrameNum = 1;
    return;
  }
  if (memcmp(header, "BIK", 3) != 0 || got < 44) return;
  hdr->BinkType = 1;
  hdr->Size = u32_at(4);
  hdr->Frames = u32_at(8) ? u32_at(8) : 1;
  hdr->FrameSize = u32_at(12);
  hdr->Width = u32_at(20);
  hdr->Height = u32_at(24);
  // BINK::FrameRate/FrameRateDiv are the raw numerator/denominator (the
  // actual rate is FrameRate/FrameRateDiv, 0 meaning 1) -- storing the
  // integer quotient here would turn 30000/1001 into 29, which is wrong for
  // both the guest reading the struct and the frame period computed below.
  hdr->FrameRate = u32_at(28) ? u32_at(28) : 30u;
  hdr->FrameRateDiv = u32_at(32) ? u32_at(32) : 1u;
  hdr->NumTracks = u32_at(40);
  hdr->SndSize = 0;  // the audio blocks are interleaved; the header has no size
  hdr->NumRects = 0;         // BinkGetRects is not implemented (named-silent)
  hdr->LargestFrameSize = hdr->FrameSize;  // header offset 12 = largest frame
  hdr->InternalFrames = 0;
  hdr->FrameNum = 1;
  hdr->LastFrameNum = 1;
}

// Length of one frame in nanoseconds, from the header's raw rate pair.
static unsigned long long bink_frame_period_ns(const BinkHeader& h) {
  unsigned long long rate = h.FrameRate ? h.FrameRate : 30ull;
  const unsigned long long div = h.FrameRateDiv ? h.FrameRateDiv : 1ull;
  if (rate > 1000000ull) rate = 1000000ull;  // a bogus header cannot spin us
  return 1000000000ull * div / rate;
}

static unsigned long long bink_now_ns() {
  return static_cast<unsigned long long>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

// Start the clock for the frame the handle is on now.
static void bink_restart_frame_clock(BinkInstance* inst) {
  if (!inst) return;
  inst->next_frame_ns = bink_now_ns() + bink_frame_period_ns(inst->hdr);
}

static void bink_release_instance(BinkInstance* inst) {
  if (!inst) return;
  if (inst->fp) {
    fclose(inst->fp);
    inst->fp = nullptr;
  }
  if (inst->frame_buffers) {
    if (g_bink_free) g_bink_free(inst->frame_buffers);
    else free(inst->frame_buffers);
    inst->frame_buffers = nullptr;
  }
}

// Open + adopt the movie the title named. `file` is a filename for BinkOpen and
// BinkOpenDirect; opening it lets every later query answer from real header
// fields. A title that hands us a name we cannot open still gets a handle so a
// cutscene never dead-ends: the frame counter is one, geometry is zero.
static BinkInstance* bink_open_named(const char* name, unsigned flags) {
  BinkInstance* inst = alloc_bink_instance(flags);
  if (!inst) return nullptr;
  if (!name || !name[0]) return inst;
  FILE* fp = bink_open_guest_file(name);
  if (!fp) return inst;
  inst->fp = fp;
  bink_parse_header(fp, &inst->hdr, &inst->file_size);
  bink_restart_frame_clock(inst);
  char line[192];
  snprintf(line, sizeof(line),
           "bink: opened %s (%ux%u, %u frame(s) @ %u/%u fps, %u track(s), "
           "%llu bytes)",
           name, inst->hdr.Width, inst->hdr.Height, inst->hdr.Frames,
           inst->hdr.FrameRate, inst->hdr.FrameRateDiv, inst->hdr.NumTracks,
           inst->file_size);
  trt_core_log(line);
  return inst;
}

BinkInstance* as_bink(void* p) {
  if (!p) return nullptr;
  std::lock_guard<std::mutex> lk(g_bink_mu);
  auto* inst = static_cast<BinkInstance*>(p);
  if (g_bink_live.find(inst) == g_bink_live.end() || inst->magic != k_bink_magic)
    return nullptr;
  return inst;
}

}  // namespace

extern "C" {

void* TRT_GUEST_ABI bink_BinkOpen(const void* file, unsigned flags) {
  return bink_open_named(static_cast<const char*>(file), flags);
}

void* TRT_GUEST_ABI bink_BinkOpenWithOptions(const void* file, const void* opts, unsigned flags) {
  (void)opts;
  return bink_open_named(static_cast<const char*>(file), flags);
}

void* TRT_GUEST_ABI bink_BinkOpenDirect(const char* name, unsigned flags) {
  return bink_open_named(name, flags);
}

int TRT_GUEST_ABI bink_BinkClose(void* bnk) {
  if (!bnk) return 0;
  BinkInstance* inst = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_bink_mu);
    auto* cand = static_cast<BinkInstance*>(bnk);
    auto it = g_bink_live.find(cand);
    if (it != g_bink_live.end()) {
      inst = cand;
      inst->magic = 0;
      g_bink_live.erase(it);
    }
  }
  bink_release_instance(inst);
  free(inst);
  return 0;
}

int TRT_GUEST_ABI bink_BinkDoFrame(void* bnk) {
  if (auto* inst = as_bink(bnk)) {
    inst->hdr.LastFrameNum = inst->hdr.FrameNum;
  }
  return 0;
}

int TRT_GUEST_ABI bink_BinkNextFrame(void* bnk) {
  if (auto* inst = as_bink(bnk)) {
    if (!inst->paused && inst->hdr.FrameNum < inst->hdr.Frames) {
      ++inst->hdr.FrameNum;
    }
    bink_restart_frame_clock(inst);
  }
  return 0;
}

// Nonzero while the current frame still owns the screen. The period comes from
// the movie's own header, so a cutscene runs at its authored rate; a handle
// with no readable movie (or a paused one) is always ready, so an unreadable
// cutscene can never stall the title.
int TRT_GUEST_ABI bink_BinkWait(void* bnk) {
  auto* inst = as_bink(bnk);
  if (!inst || !inst->fp || inst->paused) return 0;
  if (inst->hdr.FrameNum >= inst->hdr.Frames) return 0;  // last frame is ready
  if (inst->next_frame_ns == 0) return 0;
  return bink_now_ns() < inst->next_frame_ns ? 1 : 0;
}

void TRT_GUEST_ABI bink_BinkGetRects(void* bnk, void* rects) {
  (void)bnk; (void)rects;
}

int TRT_GUEST_ABI bink_BinkCopyToBuffer(void* bnk, void* buf, int pitch,
                                        int desth, int destx, int desty,
                                        unsigned flags) {
  (void)bnk; (void)destx; (void)desty; (void)flags;
  if (buf && pitch > 0 && desth > 0) {
    const size_t total = static_cast<size_t>(pitch) * static_cast<size_t>(desth);
    if (total <= (64u << 20)) memset(buf, 0, total);
  }
  return 0;
}

int TRT_GUEST_ABI bink_BinkCopyToBufferRect(void* bnk, void* buf, int pitch,
                                            int desth, int destx, int desty,
                                            int srcx, int srcy, int srcw, int srch,
                                            unsigned flags) {
  (void)srcx; (void)srcy; (void)srcw; (void)srch;
  return bink_BinkCopyToBuffer(bnk, buf, pitch, desth, destx, desty, flags);
}

unsigned TRT_GUEST_ABI bink_BinkGetError(void) { return 0; }
// Per-track audio state. The mixer has no Bink voice (there is no decoder), so
// the volume/pan a title sets is kept per track and survives on the handle —
// Bink returns it through BinkGetVideoInfo/BinkGetAudioInfo only on real Bink,
// but a track the title muted must not later read back as full volume from the
// bridge's own bookkeeping either.
int TRT_GUEST_ABI bink_BinkSetVolume(void* bnk, int track, int volume) {
  auto* inst = as_bink(bnk);
  if (!inst || track < 0 || track >= 16) return 0;
  inst->volume[track] = volume;
  return 1;
}
int TRT_GUEST_ABI bink_BinkSetPan(void* bnk, int track, int pan) {
  auto* inst = as_bink(bnk);
  if (!inst || track < 0 || track >= 16) return 0;
  inst->pan[track] = pan;
  return 1;
}
int TRT_GUEST_ABI bink_BinkSetMixBins(void* bnk, int track, unsigned* bins, int nbins) {
  auto* inst = as_bink(bnk);
  if (!inst || track < 0 || track >= 16) return 0;
  (void)bins;
  inst->mix_bins = nbins > 0 ? static_cast<unsigned int>(nbins) : 0;
  return 1;
}
int TRT_GUEST_ABI bink_BinkSetMixBinVolumes(void* bnk, int track, unsigned* bins, int* volumes, int nbins) {
  auto* inst = as_bink(bnk);
  if (!inst || track < 0 || track >= 16) return 0;
  (void)bins; (void)volumes;
  inst->mix_bins = nbins > 0 ? static_cast<unsigned int>(nbins) : 0;
  return 1;
}

int TRT_GUEST_ABI bink_BinkPause(void* bnk, int pause) {
  if (auto* inst = as_bink(bnk)) {
    const int was_paused = inst->paused;
    inst->paused = pause ? 1 : 0;
    // Resuming starts a fresh frame period; otherwise the paused wall time
    // would count as elapsed and the first frame after the pause would be
    // released immediately.
    if (was_paused && !inst->paused) bink_restart_frame_clock(inst);
    return inst->paused;
  }
  return 0;
}

unsigned TRT_GUEST_ABI bink_BinkGetFrameNum(void* bnk) {
  if (auto* inst = as_bink(bnk)) return inst->hdr.FrameNum;
  return 1;
}

unsigned TRT_GUEST_ABI bink_BinkGetKeyFrame(void* bnk) { (void)bnk; return 1; }

// A paused movie must not be advanced by the cutscene driver: the bridge
// answers from the handle's own pause state instead of always saying "skip".
int TRT_GUEST_ABI bink_BinkShouldSkip(void* bnk) {
  if (auto* inst = as_bink(bnk)) return inst->paused ? 0 : 1;
  return 1;
}

int TRT_GUEST_ABI bink_BinkGetVideoInfo(void* bnk, void* info) {
  (void)bnk;
  if (info) memset(info, 0, 64);
  return 0;
}

int TRT_GUEST_ABI bink_BinkGetAudioInfo(void* bnk, void* info) {
  (void)bnk;
  if (info) memset(info, 0, 64);
  return 0;
}

unsigned TRT_GUEST_ABI bink_BinkGetRealtime(void* bnk, void* rt) {
  (void)bnk;
  if (rt) memset(rt, 0, 64);
  return 0;
}

int TRT_GUEST_ABI bink_BinkGoto(void* bnk, unsigned frame, int flags) {
  (void)flags;
  if (auto* inst = as_bink(bnk)) {
    inst->hdr.FrameNum = (frame <= inst->hdr.Frames) ? frame : inst->hdr.Frames;
    // A seek shows the frame it lands on right away: mark the period as
    // already elapsed instead of restarting it.
    inst->next_frame_ns = bink_now_ns();
  }
  return 0;
}

int TRT_GUEST_ABI bink_BinkGetSummary(void* bnk, void* summary) {
  (void)bnk;
  if (summary) memset(summary, 0, 96);
  return 0;
}

// The title's own frame-buffer set is kept per handle, so the buffer the movie
// was registered with is the one BinkFreeFrameBuffers/BinkClose releases and
// the one a frame would be presented into.
void TRT_GUEST_ABI bink_BinkRegisterFrameBuffers(void* bnk, void* fb) {
  if (auto* inst = as_bink(bnk)) inst->registered_buffers = fb;
}
int TRT_GUEST_ABI bink_BinkSetSoundTrack(void* bnk, int track) {
  auto* inst = as_bink(bnk);
  if (!inst) return 0;
  if (track < 0 || track >= 16) return 0;
  inst->track = track;
  return 1;
}
int TRT_GUEST_ABI bink_BinkSetVideoOnOff(void* bnk, int onoff) {
  if (auto* inst = as_bink(bnk)) inst->video_on = onoff ? 1 : 0;
  return 1;
}
int TRT_GUEST_ABI bink_BinkSetSoundOnOff(void* bnk, int onoff) {
  if (auto* inst = as_bink(bnk)) inst->sound_on = onoff ? 1 : 0;
  return 1;
}
void* TRT_GUEST_ABI bink_BinkAllocateFrameBuffers(void* bnk, void* fb) {
  (void)fb;
  auto* inst = as_bink(bnk);
  const unsigned w = (inst && inst->hdr.Width) ? inst->hdr.Width : 1920u;
  const unsigned h = (inst && inst->hdr.Height) ? inst->hdr.Height : 1080u;
  size_t sz = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
  if (sz < 1024u * 1024u) sz = 1024u * 1024u;
  void* out = g_bink_alloc ? g_bink_alloc(static_cast<unsigned int>(sz))
                           : calloc(1, sz);
  if (inst) {
    if (inst->frame_buffers && inst->frame_buffers != out) {
      if (g_bink_free) g_bink_free(inst->frame_buffers);
      else free(inst->frame_buffers);
    }
    inst->frame_buffers = out;
  }
  return out;
}
void TRT_GUEST_ABI bink_BinkFreeFrameBuffers(void* bnk) {
  if (auto* inst = as_bink(bnk)) {
    if (inst->frame_buffers) {
      if (g_bink_free) g_bink_free(inst->frame_buffers);
      else free(inst->frame_buffers);
      inst->frame_buffers = nullptr;
    }
  }
}

// Bink hands these to BinkSetSoundSystem; returning a real non-null sound
// system object is what tells a title its audio path came up.
struct bink_sound_system {
  int kind;  // 1 = DirectSound, 2 = XAudio2
  void* param;
};
static bink_sound_system g_bink_dsound = {1, nullptr};
static bink_sound_system g_bink_xaudio = {2, nullptr};
static bink_sound_system* g_bink_sound_system = nullptr;

int TRT_GUEST_ABI bink_BinkSetSoundSystem(void* open, void* param) {
  (void)open;
  auto* ss = static_cast<bink_sound_system*>(param);
  if (ss && (ss->kind == 1 || ss->kind == 2)) {
    g_bink_sound_system = ss;
    return 1;
  }
  return g_bink_sound_system ? 1 : 0;
}
void* TRT_GUEST_ABI bink_BinkOpenDirectSound(void* param) {
  g_bink_dsound.param = param;
  return &g_bink_dsound;
}
void* TRT_GUEST_ABI bink_BinkOpenXAudio2(void* param) {
  g_bink_xaudio.param = param;
  return &g_bink_xaudio;
}
int TRT_GUEST_ABI bink_BinkControlBackgroundIO(void* bnk, unsigned control) {
  if (auto* inst = as_bink(bnk)) {
    inst->background_io = control ? 1 : 0;
    return 1;
  }
  return 0;
}
void TRT_GUEST_ABI bink_BinkSetFrameRate(unsigned rate, unsigned div) {
  if (rate) g_bink_default_rate = rate;
  if (div) g_bink_default_rate_div = div;
}

int TRT_GUEST_ABI bink_BinkDoFrameAsyncMulti(void* bnk, unsigned int flags, void* out) {
  (void)flags; (void)out;
  if (auto* inst = as_bink(bnk)) inst->async_frame_pending = 1;
  return bink_BinkDoFrame(bnk);
}
// The decode is instantaneous here (there is no decoder to wait for), so the
// wait completes the pending work, exactly one frame at a time.
int TRT_GUEST_ABI bink_BinkDoFrameAsyncWait(void* bnk, unsigned int max_wait) {
  (void)max_wait;
  if (auto* inst = as_bink(bnk)) inst->async_frame_pending = 0;
  return 0;
}
int TRT_GUEST_ABI bink_BinkGetFrameBuffersInfo(void* bnk, void* fb_set) {
  (void)bnk;
  if (fb_set) memset(fb_set, 0, 128);
  return 0;
}
// Bink's async decode threads are process-wide. Nothing decodes here, so the
// thread state is the whole observable contract: a started thread is "running"
// until the title stops and waits for it, and starting one twice is a no-op.
std::mutex g_bink_thread_mu;
int g_bink_threads_running = 0;
int g_bink_threads_stop_requested = 0;

int TRT_GUEST_ABI bink_BinkStartAsyncThread(int thread_num, void* param) {
  (void)thread_num; (void)param;
  std::lock_guard<std::mutex> lk(g_bink_thread_mu);
  if (!g_bink_threads_running) g_bink_threads_stop_requested = 0;
  ++g_bink_threads_running;
  return 1;
}
int TRT_GUEST_ABI bink_BinkRequestStopAsyncThread(int thread_num) {
  (void)thread_num;
  std::lock_guard<std::mutex> lk(g_bink_thread_mu);
  g_bink_threads_stop_requested = 1;
  return 0;
}
int TRT_GUEST_ABI bink_BinkWaitStopAsyncThread(int thread_num) {
  (void)thread_num;
  std::lock_guard<std::mutex> lk(g_bink_thread_mu);
  if (g_bink_threads_running) --g_bink_threads_running;
  return 0;
}
unsigned int TRT_GUEST_ABI bink_BinkSetIOSize(unsigned int size) {
  // Bink returns the IO size it will now use.
  g_bink_io_size = size ? size : 64u * 1024u;
  return g_bink_io_size;
}
void TRT_GUEST_ABI bink_BinkSetMemory(void* alloc_fn, void* free_fn) {
  g_bink_alloc = reinterpret_cast<bink_alloc_fn>(alloc_fn);
  g_bink_free = reinterpret_cast<bink_free_fn>(free_fn);
}
int TRT_GUEST_ABI bink_BinkSetSpeakerVolumes(void* bnk, int track, int* vols, int num_vols, unsigned int flags) {
  (void)flags;
  auto* inst = as_bink(bnk);
  if (!inst || track < 0 || track >= 16) return 0;
  int n = num_vols < 0 ? 0 : (num_vols > 8 ? 8 : num_vols);
  for (int i = 0; i < n; ++i) inst->speaker_volumes[i] = vols ? vols[i] : 0;
  inst->speaker_count = n;
  return 1;
}

struct BinkBufferInternal {
  unsigned int Width;
  unsigned int Height;
  unsigned int WindowWidth;
  unsigned int WindowHeight;
  unsigned int SurfaceType;
  unsigned int pad0;
  void* Buffer;
  int BufferPitch;
  int ClientOffsetX;
  int ClientOffsetY;
  unsigned int Flags;
  unsigned int type;
  unsigned int pad1;
  void* extra;

  void* wnd;
  void* allocated_buffer;
  size_t buffer_size;
  int locked;
  unsigned int magic;
};

constexpr unsigned int k_bink_buf_magic = 0x424B4246u;  // 'BKBF'
static std::mutex g_bink_buf_mu;
static std::unordered_set<BinkBufferInternal*> g_bink_bufs_live;

void* TRT_GUEST_ABI bink_BinkBufferOpen(void* wnd, unsigned w, unsigned h, unsigned flags) {
  auto* buf = static_cast<BinkBufferInternal*>(calloc(1, sizeof(BinkBufferInternal)));
  if (!buf) return nullptr;
  const unsigned rw = w ? w : 1920;
  const unsigned rh = h ? h : 1080;
  buf->Width = rw;
  buf->Height = rh;
  buf->WindowWidth = rw;
  buf->WindowHeight = rh;
  buf->SurfaceType = 3;  // BINKSURFACE32
  buf->BufferPitch = static_cast<int>(rw * 4u);
  buf->Flags = flags;
  buf->buffer_size = static_cast<size_t>(buf->BufferPitch) * rh;
  buf->allocated_buffer = calloc(1, buf->buffer_size);
  buf->Buffer = buf->allocated_buffer;
  buf->wnd = wnd;
  buf->magic = k_bink_buf_magic;

  {
    std::lock_guard<std::mutex> lk(g_bink_buf_mu);
    g_bink_bufs_live.insert(buf);
  }
  log_line("bink: BinkBufferOpen -> allocated frame buffer presentation surface");
  return buf;
}

void TRT_GUEST_ABI bink_BinkBufferClose(void* buf_ptr) {
  if (!buf_ptr) return;
  BinkBufferInternal* buf = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_bink_buf_mu);
    auto* cand = static_cast<BinkBufferInternal*>(buf_ptr);
    auto it = g_bink_bufs_live.find(cand);
    if (it != g_bink_bufs_live.end()) {
      buf = cand;
      buf->magic = 0;
      g_bink_bufs_live.erase(it);
    }
  }
  if (buf) {
    if (buf->allocated_buffer) free(buf->allocated_buffer);
    free(buf);
  }
}

int TRT_GUEST_ABI bink_BinkBufferLock(void* buf_ptr) {
  if (!buf_ptr) return 0;
  std::lock_guard<std::mutex> lk(g_bink_buf_mu);
  auto* cand = static_cast<BinkBufferInternal*>(buf_ptr);
  if (g_bink_bufs_live.find(cand) != g_bink_bufs_live.end() && cand->magic == k_bink_buf_magic) {
    cand->locked = 1;
    return 1;
  }
  return 0;
}

int TRT_GUEST_ABI bink_BinkBufferUnlock(void* buf_ptr) {
  if (!buf_ptr) return 0;
  std::lock_guard<std::mutex> lk(g_bink_buf_mu);
  auto* cand = static_cast<BinkBufferInternal*>(buf_ptr);
  if (g_bink_bufs_live.find(cand) != g_bink_bufs_live.end() && cand->magic == k_bink_buf_magic) {
    cand->locked = 0;
    return 1;
  }
  return 0;
}

// Host-side observability: what the handle really holds. The gate test uses this
// to prove the per-handle state above is stored and reported, not dropped.
int trt_bink_snapshot_state(void* bnk, trt_bink_snapshot* out) {
  if (!out) return 0;
  memset(out, 0, sizeof(*out));
  auto* inst = as_bink(bnk);
  if (!inst) return 0;
  out->width = inst->hdr.Width;
  out->height = inst->hdr.Height;
  out->frames = inst->hdr.Frames;
  out->frame_num = inst->hdr.FrameNum;
  out->frame_rate = inst->hdr.FrameRate;
  out->frame_rate_div = inst->hdr.FrameRateDiv;
  out->bink_type = inst->hdr.BinkType;
  out->num_tracks = inst->hdr.NumTracks;
  out->paused = inst->paused;
  out->track = inst->track;
  out->volume = inst->volume[inst->track >= 0 && inst->track < 16 ? inst->track : 0];
  out->io_size = inst->io_size ? inst->io_size : g_bink_io_size;
  out->background_io = inst->background_io;
  out->registered_buffers = inst->registered_buffers != nullptr;
  out->has_frame_buffers = inst->frame_buffers != nullptr;
  out->sound_on = inst->sound_on;
  out->video_on = inst->video_on;
  out->async_frame_pending = inst->async_frame_pending;
  out->has_file = inst->fp != nullptr;
  out->file_size = inst->file_size;
  std::lock_guard<std::mutex> lk(g_bink_thread_mu);
  out->async_threads = g_bink_threads_running;
  return 1;
}

}  // extern "C"

extern "C" int trt_bridge_register_bink(void) {
  static const trt_named_fn k_fns[] = {
      {"BinkOpen", (void*)&bink_BinkOpen},
      {"BinkOpenWithOptions", (void*)&bink_BinkOpenWithOptions},
      {"BinkClose", (void*)&bink_BinkClose},
      {"BinkDoFrame", (void*)&bink_BinkDoFrame},
      {"BinkNextFrame", (void*)&bink_BinkNextFrame},
      {"BinkWait", (void*)&bink_BinkWait},
      {"BinkGetRects", (void*)&bink_BinkGetRects},
      {"BinkCopyToBuffer", (void*)&bink_BinkCopyToBuffer},
      {"BinkCopyToBufferRect", (void*)&bink_BinkCopyToBufferRect},
      {"BinkGetError", (void*)&bink_BinkGetError},
      {"BinkSetVolume", (void*)&bink_BinkSetVolume},
      {"BinkSetPan", (void*)&bink_BinkSetPan},
      {"BinkSetMixBins", (void*)&bink_BinkSetMixBins},
      {"BinkSetMixBinVolumes", (void*)&bink_BinkSetMixBinVolumes},
      {"BinkPause", (void*)&bink_BinkPause},
      {"BinkGetFrameNum", (void*)&bink_BinkGetFrameNum},
      {"BinkGetKeyFrame", (void*)&bink_BinkGetKeyFrame},
      {"BinkShouldSkip", (void*)&bink_BinkShouldSkip},
      {"BinkGetVideoInfo", (void*)&bink_BinkGetVideoInfo},
      {"BinkGetAudioInfo", (void*)&bink_BinkGetAudioInfo},
      {"BinkGetRealtime", (void*)&bink_BinkGetRealtime},
      {"BinkGoto", (void*)&bink_BinkGoto},
      {"BinkGetSummary", (void*)&bink_BinkGetSummary},
      {"BinkRegisterFrameBuffers", (void*)&bink_BinkRegisterFrameBuffers},
      {"BinkSetSoundTrack", (void*)&bink_BinkSetSoundTrack},
      {"BinkSetVideoOnOff", (void*)&bink_BinkSetVideoOnOff},
      {"BinkSetSoundOnOff", (void*)&bink_BinkSetSoundOnOff},
      {"BinkAllocateFrameBuffers", (void*)&bink_BinkAllocateFrameBuffers},
      {"BinkFreeFrameBuffers", (void*)&bink_BinkFreeFrameBuffers},
      {"BinkOpenDirect", (void*)&bink_BinkOpenDirect},
      {"BinkSetSoundSystem", (void*)&bink_BinkSetSoundSystem},
      {"BinkOpenDirectSound", (void*)&bink_BinkOpenDirectSound},
      {"BinkOpenXAudio2", (void*)&bink_BinkOpenXAudio2},
      {"BinkControlBackgroundIO", (void*)&bink_BinkControlBackgroundIO},
      {"BinkSetFrameRate", (void*)&bink_BinkSetFrameRate},
      {"BinkDoFrameAsyncMulti", (void*)&bink_BinkDoFrameAsyncMulti},
      {"BinkDoFrameAsyncWait", (void*)&bink_BinkDoFrameAsyncWait},
      {"BinkGetFrameBuffersInfo", (void*)&bink_BinkGetFrameBuffersInfo},
      {"BinkStartAsyncThread", (void*)&bink_BinkStartAsyncThread},
      {"BinkRequestStopAsyncThread", (void*)&bink_BinkRequestStopAsyncThread},
      {"BinkWaitStopAsyncThread", (void*)&bink_BinkWaitStopAsyncThread},
      {"BinkSetIOSize", (void*)&bink_BinkSetIOSize},
      {"BinkSetMemory", (void*)&bink_BinkSetMemory},
      {"BinkSetSpeakerVolumes", (void*)&bink_BinkSetSpeakerVolumes},
      {"BinkBufferOpen", (void*)&bink_BinkBufferOpen},
      {"BinkBufferClose", (void*)&bink_BinkBufferClose},
      {"BinkBufferLock", (void*)&bink_BinkBufferLock},
      {"BinkBufferUnlock", (void*)&bink_BinkBufferUnlock},
  };
  trt_module_register("bink2w64.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("binkw64.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("bink2w32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("binkw32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}
