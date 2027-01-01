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
void TRT_GUEST_ABI bink_BinkGetRealtime(void* bnk, void* rt);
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
                      unsigned rate, unsigned div,
                      const char* magic = "BIKi") {
  FILE* f = fopen(path, "wb");
  if (!f) return false;
  unsigned char bh[44] = {};
  memcpy(bh, magic, 4);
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
    CHECK(crt == 0 && cfb == 0,
          "both gap symbols classify REAL (they must not reappear in gap-worklist)");
    // The 32-bit stdcall spellings share the same handlers/classification.
    int crt32 = -1, cfb32 = -1;
    trt_symbol_class("bink2w32.dll", "_BinkGetRealtime@8", &crt32);
    trt_symbol_class("bink2w32.dll", "_BinkGetFrameBuffersInfo@8", &cfb32);
    CHECK(crt32 == 0 && cfb32 == 0,
          "decorated 32-bit spellings classify REAL too");
  }

  // ---- null-argument safety -------------------------------------------------
  printf("-- null arguments\n");
  bink_BinkGetRealtime(nullptr, nullptr);
  bink_BinkGetFrameBuffersInfo(nullptr, nullptr);
  CHECK(true, "null output pointers are ignored (no crash)");

  Guarded<Rt> rt;
  Guarded<Fb> fb;
  rt.fill(0xAA);
  bink_BinkGetRealtime(nullptr, rt.get());
  CHECK(rt.all(0x00), "BinkGetRealtime(null handle) zeroes exactly the 56-byte BINKREALTIME");
  CHECK(rt.canary_intact(0xAA), "BinkGetRealtime(null handle) writes nothing past BINKREALTIME");
  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(nullptr, fb.get());
  CHECK(fb.all(0x00), "BinkGetFrameBuffersInfo(null handle) zeroes exactly the 216-byte BINKFRAMEBUFFERS");
  CHECK(fb.canary_intact(0xAA), "BinkGetFrameBuffersInfo(null handle) writes nothing past BINKFRAMEBUFFERS");

  int bogus = 0;
  rt.fill(0xAA);
  bink_BinkGetRealtime(&bogus, rt.get());
  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(&bogus, fb.get());
  CHECK(rt.all(0x00) && fb.all(0x00), "a handle the bridge never opened is treated as invalid");
  bink_BinkGetRealtime(&bogus, nullptr);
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
  bink_BinkGetRealtime(fake, rt.get());
  CHECK(rt.all(0x00), "a closed handle is invalid and yields a zeroed BINKREALTIME");

  // ---- valid handle on a real 1280x720 / 120 frame / 30000:1001 .bik ---------
  printf("-- valid handle on a parsed .bik\n");
  const char* path = "/tmp/trt_bink_gap_probe.bik";
  CHECK(write_bik(path, 1280, 720, 120, 30000, 1001), "wrote a probe .bik header");
  const unsigned int io = bink_BinkSetIOSize(128u * 1024u);
  void* bnk = bink_BinkOpen(path, 0);
  CHECK(bnk != nullptr, "BinkOpen on the probe .bik returns a handle");

  rt.fill(0xAA);
  bink_BinkGetRealtime(bnk, rt.get());
  const Rt* r = rt.get();
  CHECK(r->FrameNum == 1, "BINKREALTIME::FrameNum is the current frame (1)");
  CHECK(r->FrameRate == 30000 && r->FrameRateDiv == 1001,
        "BINKREALTIME carries the header's raw 30000/1001 fps pair");
  CHECK(r->Frames == 1, "BINKREALTIME::Frames is the frames since the last call (1)");
  CHECK(r->FramesTime == 33, "FramesTime for 1 frame at 30000/1001 is 33 ms");
  CHECK(r->ReadBufferSize == io && io == 128u * 1024u,
        "ReadBufferSize is the IO size the title configured");
  CHECK(r->FramesDataRate == (44u + 1024u) * 30000u / (120u * 1001u),
        "FramesDataRate is the movie's average byte rate from its file size");
  CHECK(r->FramesVideoDecompTime == 0 && r->FramesAudioDecompTime == 0 &&
            r->FramesReadTime == 0 && r->FramesBlitTime == 0 && r->ReadBufferUsed == 0,
        "decode/read/blit timers are honestly 0 (the bridge decodes nothing)");
  CHECK(rt.canary_intact(0xAA), "BinkGetRealtime writes nothing past the 56-byte BINKREALTIME");

  bink_BinkGetRealtime(bnk, rt.get());
  CHECK(r->Frames == 0 && r->FramesTime == 0,
        "no frames played since the last call samples 0");
  bink_BinkNextFrame(bnk);
  bink_BinkNextFrame(bnk);
  bink_BinkGetRealtime(bnk, rt.get());
  CHECK(r->FrameNum == 3 && r->Frames == 2 && r->FramesTime == 66,
        "after two BinkNextFrames, FrameNum is 3 and the sample is 2 frames / 66 ms");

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

  // ---- Bink 2 (.bk2): same geometry/fps/frame-count header prefix ---------
  // The frame payload and index table differ, but BinkGetRealtime and
  // BinkGetFrameBuffersInfo only consume the header fields a Bink 2 file
  // shares with Bink 1, so they must not report a zero-size movie.
  printf("-- Bink 2 .bk2 header\n");
  bink_BinkClose(bnk);
  CHECK(write_bik(path, 1920, 1080, 60, 24000, 1001, "KB2i"),
        "wrote a probe .bk2 header");
  bnk = bink_BinkOpen(path, 0);
  CHECK(bnk != nullptr, "BinkOpen on the probe .bk2 returns a handle");
  {
    trt_bink_snapshot bk2 = {};
    CHECK(trt_bink_snapshot_state(bnk, &bk2) == 1 && bk2.bink_type == 2,
          "the handle reports Bink 2 container type");
    CHECK(bk2.width == 1920 && bk2.height == 1080 && bk2.frames == 60,
          "Bink 2 geometry and frame count come from the shared header prefix");
    CHECK(bk2.frame_rate == 24000 && bk2.frame_rate_div == 1001,
          "Bink 2 keeps the raw 24000/1001 fps pair");
  }
  rt.fill(0xAA);
  bink_BinkGetRealtime(bnk, rt.get());
  CHECK(r->FrameNum == 1 && r->FrameRate == 24000 && r->FrameRateDiv == 1001 &&
            r->Frames == 1 && r->FramesTime == 41,
        "BinkGetRealtime fills from a .bk2 header (1 frame @ 24000/1001 = 41 ms)");
  CHECK(r->FramesDataRate == (44u + 1024u) * 24000u / (60u * 1001u),
        "BinkGetRealtime data rate uses the .bk2 file size and frame count");
  CHECK(rt.canary_intact(0xAA), "Bink 2 BinkGetRealtime stays within 56 bytes");
  fb.fill(0xAA);
  bink_BinkGetFrameBuffersInfo(bnk, fb.get());
  CHECK(b->TotalFrames == 2 && b->YABufferWidth == 1920 &&
            b->YABufferHeight == 1080 && b->cRcBBufferWidth == 960 &&
            b->cRcBBufferHeight == 540 &&
            b->Frames[0].Y.Allocate == 1 && b->Frames[1].Y.Allocate == 1,
        "BinkGetFrameBuffersInfo describes the .bk2 1920x1080 frame buffers");
  CHECK(fb.canary_intact(0xAA), "Bink 2 frame-buffer info stays within 216 bytes");

  // Per-handle ownership: closing one handle must not clear/free another
  // handle's header or file. Both handles point at separate per-open state.
  void* keep = bink_BinkOpen(path, 0);
  CHECK(keep != nullptr, "opens a second .bk2 handle");
  bink_BinkClose(bnk);
  bnk = nullptr;
  {
    trt_bink_snapshot kept = {};
    CHECK(trt_bink_snapshot_state(keep, &kept) == 1 &&
              kept.bink_type == 2 && kept.width == 1920 &&
              kept.height == 1080 && kept.frames == 60 &&
              kept.frame_rate == 24000 && kept.frame_rate_div == 1001 &&
              kept.has_file,
          "closing one handle leaves the other open handle valid (per-handle state)");
  }
  rt.fill(0xAA);
  bink_BinkGetRealtime(keep, rt.get());
  CHECK(r->FrameRate == 24000 && r->FrameRateDiv == 1001 && r->FramesTime == 41,
        "the surviving handle still answers from its own header");
  bink_BinkClose(keep);
  remove(path);
  bink_BinkSetIOSize(0);

  printf(g_fail ? "RESULT: FAIL\n" : "RESULT: ALL PASS\n");
  return g_fail;
}
