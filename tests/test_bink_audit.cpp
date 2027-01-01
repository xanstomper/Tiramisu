// b04-t28 audit: bridge_bink.cpp against GAP-MAP's claimed-REAL Bink surface.
// Areas: (1) Bink 1 header parse, (2) BinkWait pacing from FrameRate/FrameRateDiv,
// (3) per-handle state (track/volume/pan, speaker/mix bins, IO/background IO,
// frame buffers, async state). Named-silent items (frame decode via
// BinkCopyToBuffer, BinkGetFrameBuffersInfo, BinkGetRealtime) are printed as
// informational only and are NOT asserted as REAL.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_bink.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <chrono>
#include <thread>

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);           \
      exit(1);                                                                 \
    }                                                                          \
    printf("  PASS %s\n", msg);                                                 \
  } while (0)

#define MS 1000000
using clk = std::chrono::steady_clock;

extern "C" {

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
  // Real BINK layout (BinkSDK bink.h) through NumTracks (offset 216).
  struct BinkRect {
    int left, top, width, height;
  } FrameRects[8];
  int NumRects;
  void* FrameBuffers;
  void* MaskPlane;
  unsigned int MaskPitch;
  unsigned int MaskLength;
  unsigned int LargestFrameSize;
  unsigned int InternalFrames;
  int NumTracks;
};

void* TRT_GUEST_ABI bink_BinkOpen(const void* file, unsigned flags);
void* TRT_GUEST_ABI bink_BinkOpenWithOptions(const void* file, const void* opts,
                                            unsigned flags);
void* TRT_GUEST_ABI bink_BinkOpenDirect(const char* name, unsigned flags);
int TRT_GUEST_ABI bink_BinkClose(void* bnk);
int TRT_GUEST_ABI bink_BinkDoFrame(void* bnk);
int TRT_GUEST_ABI bink_BinkNextFrame(void* bnk);
int TRT_GUEST_ABI bink_BinkWait(void* bnk);
int TRT_GUEST_ABI bink_BinkShouldSkip(void* bnk);
unsigned TRT_GUEST_ABI bink_BinkGetFrameNum(void* bnk);
int TRT_GUEST_ABI bink_BinkGoto(void* bnk, unsigned frame, int flags);
int TRT_GUEST_ABI bink_BinkPause(void* bnk, int pause);
int TRT_GUEST_ABI bink_BinkSetVolume(void* bnk, int track, int volume);
int TRT_GUEST_ABI bink_BinkSetPan(void* bnk, int track, int pan);
int TRT_GUEST_ABI bink_BinkSetMixBins(void* bnk, int track, unsigned* bins, int nbins);
int TRT_GUEST_ABI bink_BinkSetMixBinVolumes(void* bnk, int track, unsigned* bins,
                                           int* volumes, int nbins);
int TRT_GUEST_ABI bink_BinkSetSoundTrack(void* bnk, int track);
int TRT_GUEST_ABI bink_BinkSetVideoOnOff(void* bnk, int onoff);
int TRT_GUEST_ABI bink_BinkSetSoundOnOff(void* bnk, int onoff);
void* TRT_GUEST_ABI bink_BinkAllocateFrameBuffers(void* bnk, void* fb);
void TRT_GUEST_ABI bink_BinkFreeFrameBuffers(void* bnk);
void TRT_GUEST_ABI bink_BinkRegisterFrameBuffers(void* bnk, void* fb);
int TRT_GUEST_ABI bink_BinkControlBackgroundIO(void* bnk, unsigned control);
unsigned int TRT_GUEST_ABI bink_BinkSetIOSize(unsigned int size);
int TRT_GUEST_ABI bink_BinkStartAsyncThread(int thread_num, void* param);
int TRT_GUEST_ABI bink_BinkWaitStopAsyncThread(int thread_num);
int TRT_GUEST_ABI bink_BinkDoFrameAsyncMulti(void* bnk, unsigned int flags, void* out);
int TRT_GUEST_ABI bink_BinkDoFrameAsyncWait(void* bnk, unsigned int max_wait);
void TRT_GUEST_ABI bink_BinkSetMemory(void* alloc_fn, void* free_fn);
int TRT_GUEST_ABI bink_BinkSetSpeakerVolumes(void* bnk, int track, int* vols,
                                            int num_vols, unsigned int flags);
int TRT_GUEST_ABI bink_BinkGetVideoInfo(void* bnk, void* info);
int TRT_GUEST_ABI bink_BinkGetAudioInfo(void* bnk, void* info);
int TRT_GUEST_ABI bink_BinkGetSummary(void* bnk, void* summary);
void TRT_GUEST_ABI bink_BinkGetRealtime(void* bnk, void* rt, unsigned frames);
void TRT_GUEST_ABI bink_BinkGetFrameBuffersInfo(void* bnk, void* fb_set);
int TRT_GUEST_ABI bink_BinkCopyToBuffer(void* bnk, void* buf, int pitch,
                                       int desth, int destx, int desty,
                                       unsigned flags);
void TRT_GUEST_ABI bink_BinkSetFrameRate(unsigned rate, unsigned div);

}  // extern "C"

static void make_bik(const char* path, unsigned w, unsigned h, unsigned frames,
                     unsigned rate, unsigned div, unsigned tracks, unsigned extra) {
  FILE* f = fopen(path, "wb");
  if (!f) { perror("fopen"); exit(2); }
  unsigned char bh[44] = {};
  memcpy(bh, "BIK", 3);
  auto put = [&](size_t off, unsigned v) { memcpy(bh + off, &v, 4); };
  put(4, 44u + extra - 8u);  // FileSize = total file size minus the first 8 bytes
  put(8, frames);       // frame count
  put(12, 4096u);       // largest frame size
  put(16, frames);      // duplicate frame count
  put(20, w);           // width
  put(24, h);           // height
  put(28, rate);        // fps numerator
  put(32, div);         // fps denominator
  put(36, 0x8u);        // flags
  put(40, tracks);      // audio tracks
  fwrite(bh, 1, sizeof(bh), f);
  unsigned char* pad = (unsigned char*)calloc(1, extra ? extra : 1);
  fwrite(pad, 1, extra ? extra : 1, f);
  free(pad);
  fclose(f);
}

// Seconds until BinkWait reports ready, or -1 on timeout.
static double ready_after(void* h, double timeout_s) {
  auto t0 = clk::now();
  for (;;) {
    if (bink_BinkWait(h) == 0)
      return std::chrono::duration<double>(clk::now() - t0).count();
    if (std::chrono::duration<double>(clk::now() - t0).count() > timeout_s)
      return -1.0;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
}

static int g_bink_alloc_calls = 0, g_bink_free_calls = 0;
static void* bink_counting_alloc(unsigned n) { ++g_bink_alloc_calls; return calloc(1, n); }
static void bink_counting_free(void* p) { if (p) { ++g_bink_free_calls; free(p); } }

int main() {
  const char* a_path = "/tmp/b04_audit_a.bik";
  const char* b_path = "/tmp/b04_audit_b.bik";
  remove(a_path);
  remove(b_path);

  // (1) Bink 1 header parse
  make_bik(a_path, 1280, 720, 120, 30000, 1001, 2, 2048);
  make_bik(b_path, 640, 480, 30, 24000, 1001, 1, 1024);

  void* ha = bink_BinkOpen(a_path, 0);
  CHECK(ha != nullptr, "BinkOpen opens a crafted Bink 1 .bik");
  BinkHeader* ba = (BinkHeader*)ha;
  CHECK(ba->Width == 1280 && ba->Height == 720, "header parses 1280x720");
  CHECK(ba->Frames == 120 && ba->FrameNum == 1 && ba->LastFrameNum == 1,
        "header parses 120 frames, starts at frame 1");
  CHECK(ba->FrameRate == 30000 && ba->FrameRateDiv == 1001,
        "header keeps the raw 30000/1001 rate pair (not rounded to 29)");
  CHECK(ba->NumTracks == 2 && ba->BinkType == 1, "header parses 2 tracks / Bink 1");
  CHECK(ba->NumRects == 0, "NumRects at offset 180 is zero (no rects)");
  CHECK(ba->FrameRects[0].left == 0, "offset 52 is FrameRects[0].Left, not NumTracks");
  CHECK(ba->NumTracks == 2, "NumTracks is published at the real BINK offset 216");
  CHECK(ba->Size == 44u + 2048u - 8u, "header exposes the container Size field (total-8)");
  CHECK(ba->FrameSize == 4096u, "header exposes the largest-frame size field");
  CHECK(ba->OpenFlags == 0 && ba->ReadError == 0, "open flags / read error sane");
  trt_bink_snapshot sa;
  trt_bink_snapshot sb;
  CHECK(trt_bink_snapshot_state(ha, &sa) == 1 && sa.has_file &&
            sa.file_size == 44u + 2048u && sa.bink_type == 1 &&
            sa.num_tracks == 2 && sa.width == 1280 && sa.height == 720,
        "snapshot reports the parsed file/header state");

  // (2) BinkWait pacing: one frame period = 1001/30000 s ~= 33.37 ms
  double first = ready_after(ha, 2.0);
  printf("  INFO first frame ready after %.2f ms\n", first * 1000.0);
  CHECK(first > 0.020 && first < 0.200, "first frame is paced (~33ms), not instant");

  double periods[6];
  int np = 0;
  bool paced = true;
  for (int i = 0; i < 5; ++i) {
    bink_BinkNextFrame(ha);
    CHECK(bink_BinkWait(ha) == 1, "BinkWait is busy right after BinkNextFrame");
    double d = ready_after(ha, 2.0);
    periods[np++] = d;
    printf("  INFO frame %d period %.2f ms\n", i + 2, d * 1000.0);
    if (!(d > 0.020 && d < 0.200)) paced = false;
  }
  CHECK(paced, "every BinkNextFrame restarts a ~33ms frame period");
  double sum = 0;
  for (int i = 0; i < np; ++i) sum += periods[i];
  double avg = sum / np;
  printf("  INFO average period %.2f ms (expect ~33.4ms)\n", avg * 1000.0);
  CHECK(avg > 0.025 && avg < 0.100, "average pacing is the movie's frame period");

  // seek and pause restart the same clock
  bink_BinkGoto(ha, 0, 0);
  CHECK(bink_BinkGetFrameNum(ha) == 0 && bink_BinkWait(ha) == 0,
        "BinkGoto(0) is immediately ready (no stale wait)");
  bink_BinkNextFrame(ha);
  CHECK(bink_BinkGetFrameNum(ha) == 1, "BinkNextFrame advances 0 -> 1");
  double after_goto = ready_after(ha, 2.0);
  CHECK(after_goto > 0.020 && after_goto < 0.200, "frame after Goto+NextFrame is paced");

  bink_BinkPause(ha, 1);
  CHECK(bink_BinkWait(ha) == 0, "paused movie is never stalled");
  bink_BinkPause(ha, 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  CHECK(bink_BinkWait(ha) == 1, "unpause starts a fresh period instead of releasing");
  double after_unpause = ready_after(ha, 2.0);
  CHECK(after_unpause > 0.020 && after_unpause < 0.200,
        "unpause period is ~33ms");

  // (3) per-handle state isolation
  void* hb = bink_BinkOpen(b_path, 0);
  CHECK(hb != nullptr, "opens a second handle");
  unsigned char reg[64];
  memset(reg, 0xAA, sizeof(reg));
  bink_BinkRegisterFrameBuffers(ha, reg);
  void* seta = bink_BinkAllocateFrameBuffers(ha, nullptr);
  CHECK(seta != nullptr, "allocates frame buffers on the first handle");
  CHECK(bink_BinkSetSoundTrack(ha, 1) == 1, "selects track 1");
  CHECK(bink_BinkSetVolume(ha, 1, 12345) == 1, "sets track 1 volume");
  CHECK(bink_BinkSetPan(ha, 1, 777) == 1, "sets track 1 pan");
  CHECK(bink_BinkSetVolume(ha, 0, 54321) == 1, "sets track 0 volume");
  CHECK(bink_BinkSetVideoOnOff(ha, 0) == 1, "video off");
  CHECK(bink_BinkSetSoundOnOff(ha, 0) == 1, "sound off");
  CHECK(bink_BinkControlBackgroundIO(ha, 1) == 1, "background IO on");
  int spv[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  int spv3[3] = {1, 2, 3};
  CHECK(bink_BinkSetSpeakerVolumes(ha, 0, spv, 8, 0) == 1,
        "sets 8 speaker volumes");
  CHECK(bink_BinkSetSpeakerVolumes(ha, 0, spv3, 3, 0) == 1,
        "sets 3 speaker volumes");
  unsigned bins[4] = {1, 2, 3, 4};
  int bvol[4] = {10, 20, 30, 40};
  CHECK(bink_BinkSetMixBins(ha, 0, bins, 4) == 1, "sets 4 mix bins");
  CHECK(bink_BinkSetMixBinVolumes(ha, 0, bins, bvol, 4) == 1, "sets mix bin volumes");
  CHECK(bink_BinkDoFrameAsyncMulti(ha, 0, nullptr) == 0, "queues async frame");
  CHECK(bink_BinkDoFrameAsyncWait(ha, 0) == 0, "completes async frame");
  CHECK(bink_BinkStartAsyncThread(0, nullptr) == 1, "starts async thread");

  CHECK(trt_bink_snapshot_state(ha, &sa) == 1 && sa.track == 1 &&
            sa.volume == 12345 && sa.video_on == 0 && sa.sound_on == 0 &&
            sa.background_io == 1 && sa.registered_buffers && sa.has_frame_buffers &&
            !sa.async_frame_pending,
        "first handle reports its per-handle state");
  CHECK(trt_bink_snapshot_state(hb, &sb) == 1 && sb.track == 0 &&
            sb.volume == 32768 && sb.video_on == 1 && sb.sound_on == 1 &&
            sb.background_io == 0 && !sb.registered_buffers && !sb.has_frame_buffers &&
            !sb.async_frame_pending,
        "second handle's state is untouched (no cross-handle leak)");

  // per-track volumes are independent: selecting track 0 reports its own volume
  CHECK(bink_BinkSetSoundTrack(ha, 0) == 1, "selects track 0");
  CHECK(trt_bink_snapshot_state(ha, &sa) == 1 && sa.track == 0 && sa.volume == 54321,
        "track 0 volume is independent of track 1");
  CHECK(bink_BinkSetSoundTrack(ha, 1) == 1, "reselects track 1");
  CHECK(trt_bink_snapshot_state(ha, &sa) == 1 && sa.volume == 12345,
        "track 1 volume survives the track switch");

  bink_BinkClose(ha);
  CHECK(trt_bink_snapshot_state(hb, &sb) == 1 && sb.track == 0 && sb.has_file,
        "second handle still valid after the first closed");
  bink_BinkWaitStopAsyncThread(0);
  bink_BinkClose(hb);

  // BinkSetMemory is honoured by the frame-buffer allocator
  g_bink_alloc_calls = g_bink_free_calls = 0;
  bink_BinkSetMemory((void*)bink_counting_alloc, (void*)bink_counting_free);
  void* hm = bink_BinkOpen(a_path, 0);
  g_bink_alloc_calls = g_bink_free_calls = 0;
  void* fb_m = bink_BinkAllocateFrameBuffers(hm, nullptr);
  CHECK(fb_m != nullptr && g_bink_alloc_calls == 1,
        "BinkSetMemory allocator allocates frame buffers");
  bink_BinkFreeFrameBuffers(hm);
  CHECK(g_bink_free_calls == 1,
        "BinkSetMemory free releases frame buffers");
  trt_bink_snapshot_state(hm, &sa);
  CHECK(!sa.has_frame_buffers, "freed frame buffers are gone from the handle");
  bink_BinkClose(hm);
  bink_BinkSetMemory(nullptr, nullptr);

  // Goto clamping / progression edges on a live handle (ha was closed above)
  void* hg = bink_BinkOpen(a_path, 0);
  CHECK(hg != nullptr, "reopens a handle for edge/info queries");
  bink_BinkGoto(hg, 100000, 0);
  CHECK(bink_BinkGetFrameNum(hg) == 120, "BinkGoto clamps past the last frame");
  bink_BinkGoto(hg, 0, 0);
  bink_BinkNextFrame(hg);
  CHECK(bink_BinkGetFrameNum(hg) == 1, "BinkNextFrame from 0 advances to 1");

  // info queries that are not part of the claimed REAL surface: print, do not
  // assert header data (they are not named REAL in GAP-MAP).
  unsigned char vi[64], ai[64], summ[96];
  memset(vi, 0xAA, sizeof(vi));
  memset(ai, 0xAA, sizeof(ai));
  memset(summ, 0xAA, sizeof(summ));
  int rvi = bink_BinkGetVideoInfo(hg, vi);
  int rai = bink_BinkGetAudioInfo(hg, ai);
  int rsm = bink_BinkGetSummary(hg, summ);
  printf("INFO BinkGetVideoInfo rc=%d zeroed=%d\n", rvi,
         vi[0] == 0 && vi[63] == 0);
  printf("INFO BinkGetAudioInfo rc=%d zeroed=%d\n", rai,
         ai[0] == 0 && ai[63] == 0);
  printf("INFO BinkGetSummary rc=%d zeroed=%d\n", rsm,
         summ[0] == 0 && summ[95] == 0);

  // Frame decode stays honest named-silent black; the frame-buffer layout and
  // realtime structs are real and must fit their exact 216/56-byte SDK sizes.
  unsigned char cb[64];
  memset(cb, 0xAA, sizeof(cb));
  int rcb = bink_BinkCopyToBuffer(hg, cb, 16, 4, 0, 0, 0);
  printf("INFO BinkCopyToBuffer rc=%d zeroed=%d (no decode claimed)\n", rcb,
         cb[0] == 0 && cb[63] == 0);
  unsigned char fbi[216];
  memset(fbi, 0xAA, sizeof(fbi));
  bink_BinkGetFrameBuffersInfo(hg, fbi);
  unsigned fb_total = 0;
  memcpy(&fb_total, fbi, sizeof(fb_total));
  CHECK(fb_total == 2, "BinkGetFrameBuffersInfo fills the 216-byte set (2 frames)");
  unsigned rt[14];
  memset(rt, 0xAA, sizeof(rt));
  bink_BinkGetRealtime(hg, rt, 2);
  CHECK(rt[0] == 1 && rt[1] == 30000 && rt[2] == 1001 && rt[3] == 2,
        "BinkGetRealtime fills the 56-byte struct from the header");

  bink_BinkClose(hg);
  remove(a_path);
  remove(b_path);
  printf("BINK_AUDIT_ALL_PASS\n");
  return 0;
}