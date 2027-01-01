// tiramisu/tests/test_bink_gap.cpp
// Targeted tests for the two Bink 2 gap symbols:
//   bink2w64.dll!BinkGetFrameBuffersInfo  (BINKFRAMEBUFFERS, 216 bytes on x64)
//   bink2w64.dll!BinkGetRealtime          (BINKREALTIME, 56 bytes)
// Checks null-argument safety, invalid-handle safety, that neither call writes
// past its SDK struct (canary bytes), and that a valid handle's struct is
// populated from the parsed .bik header.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_bink.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_fail = 0;
#define CHECK(cond, msg)                                                     \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "  FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);       \
      g_fail = 1;                                                            \
    } else {                                                                 \
      printf("  PASS %s\n", msg);                                             \
    }                                                                        \
  } while (0)

extern "C" {
void* TRT_GUEST_ABI bink_BinkOpen(const void* file, unsigned flags);
int TRT_GUEST_ABI bink_BinkClose(void* bnk);
int TRT_GUEST_ABI bink_BinkNextFrame(void* bnk);
void TRT_GUEST_ABI bink_BinkGetRealtime(void* bnk, void* rt, unsigned frames);
void TRT_GUEST_ABI bink_BinkGetFrameBuffersInfo(void* bnk, void* fb_set);
void TRT_GUEST_ABI bink_BinkRegisterFrameBuffers(void* bnk, void* fb);
unsigned int TRT_GUEST_ABI bink_BinkSetIOSize(unsigned int size);
int trt_symbol_class(const char* module, const char* symbol, int* cls_out);
}

struct Rt {
  unsigned int FrameNum, FrameRate, FrameRateDiv, Frames, FramesTime;
  unsigned int FramesVideoDecompTime, FramesAudioDecompTime, FramesReadTime;
  unsigned int FramesIdleReadTime, FramesThreadReadTime, FramesBlitTime;
  unsigned int ReadBufferSize, ReadBufferUsed, FramesDataRate;
};
struct Plane { int Allocate; void* Buffer; unsigned int BufferPitch; };
struct PlaneSet { Plane Y, cR, cB, A; };
struct Fb {
  int TotalFrames;
  unsigned int YABufferWidth, YABufferHeight, cRcBBufferWidth, cRcBBufferHeight;
  unsigned int FrameNum;
  PlaneSet Frames[2];
};
static_assert(sizeof(Rt) == 56, "rt");
static_assert(sizeof(Fb) == 216, "fb");
static_assert(offsetof(Fb, Frames) == 24, "fb frames");

constexpr size_t kCanary = 32;

template <typename T>
struct Guarded {
  alignas(16) unsigned char raw[sizeof(T) + kCanary];
  void fill(unsigned char v) { memset(raw, v, sizeof(raw)); }
  T* get() { return reinterpret_cast<T*>(raw); }
  bool canary_intact(unsigned char v) const {
    for (size_t i = sizeof(T); i < sizeof(raw); ++i)
      if (raw[i] != v) return false;
    return true;
  }
  bool all(unsigned char v) const {
    for (size_t i = 0; i < sizeof(T); ++i)
      if (raw[i] != v) return false;
    return true;
  }
};

static bool write_bik(const char* path, unsigned w, unsigned h, unsigned frames,
                      unsigned rate, unsigned div) {
  FILE* f = fopen(path, "wb");
  if (!f) return false;
  unsigned char bh[44] = {};
  memcpy(bh, "BIKi", 4);
  auto put = [&](size_t off, unsigned v) { memcpy(bh + off, &v, 4); };
  put(4, 44u + 1024u);
  put(8, frames);
  put(12, 4096u);
  put(16, frames);
  put(20, w);
  put(24, h);
  put(28, rate);
  put(32, div);
  put(40, 1u);
  fwrite(bh, 1, sizeof(bh), f);
  unsigned char pad[1024] = {};
  fwrite(pad, 1, sizeof(pad), f);
  fclose(f);
  return true;
}

int main() {
  CHECK(trt_bridge_register_bink() == 0, "trt_bridge_register_bink succeeds");
  {
    const int n = trt_module_export_count();
    int seen_rt = 0, seen_fb = 0;
    for (int i = 0; i < n; ++i) {
      char mod[64] = {}, sym[96] = {};
      int cls = -1, route = -1;
      if (!trt_module_export_at(i, mod, sizeof(mod), sym, sizeof(sym), &cls, &route)) break;
      if (strcmp(mod, "bink2w64.dll") != 0) continue;
      if (strcmp(sym, "BinkGetRealtime") == 0) seen_rt = 1;
      if (strcmp(sym, "BinkGetFrameBuffersInfo") == 0) seen_fb = 1;
    }
    CHECK(seen_rt && seen_fb,
          "bink2w64.dll registers both BinkGetRealtime and BinkGetFrameBuffersInfo");
    int crt = -1, cfb = -1;
    trt_symbol_class("bink2w64.dll", "BinkGetRealtime", &crt);
    trt_symbol_class("bink2w64.dll", "BinkGetFrameBuffersInfo", &cfb);
    printf("  INFO class BinkGetRealtime=%d BinkGetFrameBuffersInfo=%d (0=REAL, 2=named-silent)\n", crt, cfb);
    CHECK(crt == 0 && cfb == 0, "both symbols classify REAL in module_table");
  }
  CHECK(trt_abi_arg_count("bink2w64.dll", "BinkGetRealtime") == 3 &&
            trt_abi_arg_count("bink2w32.dll", "BinkGetRealtime") == 3 &&
            trt_abi_arg_count("bink2w32.dll", "_BinkGetRealtime@12") == 3 &&
            trt_abi_arg_count("bink2w32.dll", "_BinkGetRealtime@8") == 2,
        "BinkGetRealtime has the SDK's 3 args (x86 _BinkGetRealtime@12), with @8 as a 2-arg alias");

  // ---- null-argument safety -------------------------------------------------
  printf("-- null arguments\n");
  bink_BinkGetRealtime(nullptr, nullptr, 0);
  bink_BinkGetFrameBuffersInfo(nullptr, nullptr);
  CHECK(true, "null output pointers are ignored (no crash)");

  Guarded<Rt> rt;
  Guarded<Fb> fb;
  rt.fill(0xAA);
  bink_BinkGetRealtime(nullptr, rt.get(), 4);
  CHECK(rt.all(0x00), "BinkGetRealtime(null handle) zeroes exactly the 56-byte BINKREALTIME");
  CHECK(rt.canary_intact(0xAA), "BinkGetRealtime(null handle) writes nothing past BINKREALTIME");
  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(nullptr, fb.get());
  CHECK(fb.all(0x00), "BinkGetFrameBuffersInfo(null handle) zeroes exactly the 216-byte BINKFRAMEBUFFERS");
  CHECK(fb.canary_intact(0xAA), "BinkGetFrameBuffersInfo(null handle) writes nothing past BINKFRAMEBUFFERS");

  int bogus = 0;
  rt.fill(0xAA);
  bink_BinkGetRealtime(&bogus, rt.get(), 1);
  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(&bogus, fb.get());
  CHECK(rt.all(0x00) && fb.all(0x00), "a handle the bridge never opened is treated as invalid");
  bink_BinkGetRealtime(&bogus, nullptr, 1);
  bink_BinkGetFrameBuffersInfo(&bogus, nullptr);
  CHECK(true, "invalid handle + null output is ignored (no crash)");

  // ---- valid handle, unreadable movie --------------------------------------
  printf("-- valid handle without a readable movie\n");
  void* fake = bink_BinkOpen("trt_bink_gap_missing.bik", 0);
  CHECK(fake != nullptr, "BinkOpen returns a handle for an unreadable movie");
  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(fake, fb.get());
  CHECK(fb.get()->TotalFrames == 2, "unknown geometry still describes 2 plane sets");
  CHECK(fb.get()->YABufferWidth == 0 && fb.get()->YABufferHeight == 0 &&
            fb.get()->Frames[0].Y.Allocate == 0,
        "unknown geometry reports zero sizes and nothing to allocate (no invented 1080p)");
  CHECK(fb.canary_intact(0xAA), "no write past BINKFRAMEBUFFERS");
  bink_BinkClose(fake);
  rt.fill(0xAA);
  bink_BinkGetRealtime(fake, rt.get(), 1);
  CHECK(rt.all(0x00), "a closed handle is invalid and yields a zeroed BINKREALTIME");

  // ---- valid handle on a real 1280x720 / 120 frame / 30000:1001 .bik ---------
  printf("-- valid handle on a parsed .bik\n");
  const char* path = "/tmp/trt_bink_gap_probe.bik";
  CHECK(write_bik(path, 1280, 720, 120, 30000, 1001), "wrote a probe .bik header");
  const unsigned int io = bink_BinkSetIOSize(128u * 1024u);
  void* bnk = bink_BinkOpen(path, 0);
  CHECK(bnk != nullptr, "BinkOpen on the probe .bik returns a handle");

  rt.fill(0xAA);
  bink_BinkGetRealtime(bnk, rt.get(), 10);
  const Rt* r = rt.get();
  CHECK(r->FrameNum == 1, "BINKREALTIME::FrameNum is the current frame (1)");
  CHECK(r->FrameRate == 30000 && r->FrameRateDiv == 1001,
        "BINKREALTIME carries the header's raw 30000/1001 fps pair");
  CHECK(r->Frames == 10, "BINKREALTIME::Frames is the requested 10-frame sample");
  CHECK(r->FramesTime == 333, "FramesTime for 10 frames at 30000/1001 is 333 ms");
  CHECK(r->ReadBufferSize == io && io == 128u * 1024u,
        "ReadBufferSize is the IO size the title configured");
  CHECK(r->FramesDataRate == (44u + 1024u) * 30000u / (120u * 1001u),
        "FramesDataRate is the movie's average byte rate from its file size");
  CHECK(r->FramesVideoDecompTime == 0 && r->FramesAudioDecompTime == 0 &&
            r->FramesReadTime == 0 && r->FramesBlitTime == 0 && r->ReadBufferUsed == 0,
        "decode/read/blit timers are honestly 0 (the bridge decodes nothing)");
  CHECK(rt.canary_intact(0xAA), "BinkGetRealtime writes nothing past the 56-byte BINKREALTIME");

  bink_BinkGetRealtime(bnk, rt.get(), 0);
  CHECK(r->Frames == 120 && r->FramesTime == 4004,
        "frames=0 samples the whole 120-frame movie (4004 ms)");
  bink_BinkGetRealtime(bnk, rt.get(), 1000);
  CHECK(r->Frames == 120, "a sample longer than the movie is clamped to its frame count");
  bink_BinkNextFrame(bnk);
  bink_BinkGetRealtime(bnk, rt.get(), 1);
  CHECK(r->FrameNum == 2 && r->FramesTime == 33,
        "after BinkNextFrame, FrameNum is 2 and one frame is 33 ms");

  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(bnk, fb.get());
  Fb* b = fb.get();
  CHECK(b->TotalFrames == 2, "BINKFRAMEBUFFERS::TotalFrames is 2 (double buffering)");
  CHECK(b->YABufferWidth == 1280 && b->YABufferHeight == 720,
        "YA planes are the movie's 1280x720");
  CHECK(b->cRcBBufferWidth == 640 && b->cRcBBufferHeight == 360,
        "cR/cB planes are half size (4:2:0)");
  CHECK(b->FrameNum == 0, "FrameNum (current plane set) starts at 0");
  bool planes_ok = true;
  for (int i = 0; i < 2; ++i) {
    const PlaneSet& p = b->Frames[i];
    planes_ok = planes_ok && p.Y.Allocate == 1 && p.cR.Allocate == 1 && p.cB.Allocate == 1 &&
                p.A.Allocate == 0 && !p.Y.Buffer && !p.cR.Buffer && !p.cB.Buffer &&
                !p.A.Buffer && p.Y.BufferPitch == 0;
  }
  CHECK(planes_ok, "both sets ask the caller to allocate Y/cR/cB (no alpha without BINKALPHA), buffers left null");
  CHECK(fb.canary_intact(0xAA), "BinkGetFrameBuffersInfo writes nothing past the 216-byte BINKFRAMEBUFFERS");

  // Odd geometry rounds up to the 8x8 block grid.
  bink_BinkClose(bnk);
  CHECK(write_bik(path, 1274, 718, 10, 30, 1), "wrote an odd-sized probe .bik header");
  bnk = bink_BinkOpen(path, 0x00100000u /* BINKALPHA */);
  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(bnk, fb.get());
  CHECK(b->YABufferWidth == 1280 && b->YABufferHeight == 720 &&
            b->cRcBBufferWidth == 640 && b->cRcBBufferHeight == 360,
        "1274x718 rounds up to the 1280x720 block grid, chroma 640x360");
  CHECK(b->Frames[0].A.Allocate == 1 && b->Frames[1].A.Allocate == 1,
        "BINKALPHA open flag asks the caller to allocate the alpha planes");

  // Registered set: re-query keeps the caller's plane pointers.
  static unsigned char plane_mem[16];
  b->Frames[1].Y.Buffer = plane_mem;
  b->Frames[1].Y.BufferPitch = 1280;
  b->FrameNum = 1;
  bink_BinkRegisterFrameBuffers(bnk, b);
  bink_BinkGetFrameBuffersInfo(bnk, b);
  CHECK(b->Frames[1].Y.Buffer == plane_mem && b->Frames[1].Y.BufferPitch == 1280 &&
            b->FrameNum == 1 && b->YABufferWidth == 1280,
        "re-querying the registered set keeps its Buffer/BufferPitch and plane index");
  Guarded<Fb> other;
  other.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(bnk, other.get());
  CHECK(other.get()->Frames[1].Y.Buffer == nullptr && other.get()->FrameNum == 0 &&
            other.get()->YABufferWidth == 1280 && other.canary_intact(0xAA),
        "a fresh set is described from scratch");

  bink_BinkClose(bnk);

  // A zero fps pair in the header falls back to 30/1, so the nominal-duration
  // divide can never be by zero.
  CHECK(write_bik(path, 640, 480, 10, 0, 0), "wrote a zero-fps probe .bik header");
  bnk = bink_BinkOpen(path, 0);
  rt.fill(0xAA);
  bink_BinkGetRealtime(bnk, rt.get(), 3);
  CHECK(r->FrameRate == 30 && r->FrameRateDiv == 1,
        "a zero fps header reports the non-zero 30/1 fallback pair");
  CHECK(r->Frames == 3 && r->FramesTime == 100,
        "3 frames at the fallback 30/1 rate is a valid 100 ms sample");
  bink_BinkGetRealtime(bnk, rt.get(), 0);
  CHECK(r->Frames == 10 && r->FramesTime == 333,
        "frames=0 on the zero-fps movie samples all 10 frames (333 ms)");
  bink_BinkClose(bnk);
  remove(path);
  bink_BinkSetIOSize(0);

  printf(g_fail ? "RESULT: FAIL\n" : "RESULT: ALL PASS\n");
  return g_fail;
}
