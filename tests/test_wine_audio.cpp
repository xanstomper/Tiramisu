// tiramisu/tests/test_wine_audio.cpp
// The Wine audio port, host side: loads the guest PE (which drives dsound /
// XAudio2 / WASAPI / winmm / msacm32 the way a game does) and observes the
// host sinks to prove the PCM really arrived in the right shape.
// The guest bitmask is the primary verdict; the sink checks catch the
// "returns success but emits silence/garbage" failures the bitmask cannot.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_audio.h"
#include "../src/trt/bridge_dsound.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_dsound(void);
int trt_bridge_register_audio(void);
int trt_bridge_register_wasapi(void);
int trt_bridge_register_winmm(void);
int trt_bridge_register_mmedia(void);
int trt_bridge_register_ole(void);
}

namespace {

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
             MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 16) {
    g_extents[g_extent_count].base = p;
    g_extents[g_extent_count].len = bytes;
    ++g_extent_count;
  }
  return p;
}
int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}
void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  (void)bytes;
}
void linux_log(const char* line) { printf("  [trt] %s\n", line); }

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n);
  const size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  *size = got;
  return buf;
}

u64 win64_call(void* fn, u64 a, u64 b, u64 c) {
  u64 args[3] = {a, b, c};
  u64 ret;
  asm volatile(
    "movq %[a0], %%rcx\n"
    "movq %[a1], %%rdx\n"
    "movq %[a2], %%r8\n"
    "subq $48, %%rsp\n"
    "call *%[fn]\n"
    "addq $48, %%rsp\n"
    : "=a"(ret)
    : [a0] "m"(args[0]), [a1] "m"(args[1]), [a2] "m"(args[2]),
      [fn] "r"(fn)
    : "rcx", "rdx", "r8", "r9", "r10", "r11",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "memory", "cc");
  return ret;
}

// ---- sink observation ----
// The legacy sink (dsound / waveOut / WASAPI / PlaySound / MCI) and the
// XAudio2 voice hook both feed here; each submit is recorded so the checks
// below can find a specific stream by rate/channels.
struct sink_rec {
  u32 rate, channels, bps, is_float;
  u32 bytes;
  int max_abs_i16;  // loudest int16 sample seen (0 = silence)
};
sink_rec g_sink[64];
int g_sink_n = 0;
int g_voice_caps = 0;

int sink_submit(const void* pcm, u32 bytes, u32 rate, u32 channels,
                u32 bytes_per_sample, void* user) {
  (void)user;
  int max_abs = 0;
  if (pcm && bytes_per_sample == 2 && bytes >= 2) {
    const i16* s = (const i16*)pcm;
    const u32 n = bytes / 2;
    for (u32 i = 0; i < n; ++i) {
      int v = s[i] < 0 ? -(int)s[i] : (int)s[i];
      if (v > max_abs) max_abs = v;
    }
  }
  if (g_sink_n < 64)
    g_sink[g_sink_n++] = {rate, channels, bytes_per_sample, 0, bytes, max_abs};
  return 0;
}

int voice_capture(u64 voice_id, const void* pcm, u32 bytes, u32 rate,
                  u32 channels, u32 bytes_per_sample, u32 is_float,
                  float volume, void* user) {
  (void)voice_id; (void)volume; (void)user;
  ++g_voice_caps;
  // Forward to the legacy sink too, so rate-based checks see voice traffic.
  sink_submit(pcm, bytes, rate, channels, bytes_per_sample, nullptr);
  (void)is_float;
  return 1;
}

const sink_rec* sink_find(u32 rate, u32 channels) {
  for (int i = 0; i < g_sink_n; ++i)
    if (g_sink[i].rate == rate && g_sink[i].channels == channels)
      return &g_sink[i];
  return nullptr;
}

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_wine_audio <guest.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_dsound();
  trt_bridge_register_audio();
  trt_bridge_register_wasapi();
  trt_bridge_register_winmm();
  trt_bridge_register_mmedia();
  trt_bridge_register_ole();
  trt_dsound_bind_sink(&sink_submit, nullptr);
  trt_audio_set_voice_hook(&voice_capture, nullptr);
  trt_audio_set_hooks(&sink_submit, nullptr);

  printf("tiramisu Wine audio port test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (wine audio bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx\n", (unsigned long long)ret);

  CHECK(ret & 0x0001u, "dsound GetCurrentPosition advances (was 0/0)");
  CHECK(ret & 0x0002u, "dsound volume/pan round-trip");
  CHECK(ret & 0x0004u, "dsound Lock wraps to a second region");
  CHECK(ret & 0x0008u, "dsound 3D listener QI + position round-trip");
  CHECK(ret & 0x0010u, "xaudio GetState drains the queue (was stuck at 1)");
  CHECK(ret & 0x0020u, "xaudio OnBufferEnd/OnStreamEnd fired");
  CHECK(ret & 0x0040u, "xaudio voice details / channel mask / freq ratio");
  CHECK(ret & 0x0080u, "x3daudio Doppler > 1 for an approaching emitter");
  CHECK(ret & 0x0100u, "wasapi IsFormatSupported 24-bit -> S_FALSE + mix fmt");
  CHECK(ret & 0x0200u, "wasapi clock GetPosition QPC is real (was 0)");
  CHECK(ret & 0x0400u, "wasapi stream volume round-trips (was always 1.0)");
  CHECK(ret & 0x0800u, "wasapi endpoint volume activates + round-trips");
  CHECK(ret & 0x1000u, "winmm waveOut float + WOM_DONE fired");
  CHECK(ret & 0x2000u, "winmm PlaySound SND_MEMORY accepted");
  CHECK(ret & 0x4000u, "winmm MCI waveaudio open/status/close");
  CHECK(ret & 0x8000u, "msacm PrepareHeader PREPARED-only, Convert sets DONE");
  CHECK(ret & 0x10000u, "winmm waveInGetNumDevs is 0 with no capture source");
  CHECK(ret & 0x20000u, "wasapi GetService unknown IID -> E_NOINTERFACE");
  CHECK(ret & 0x40000u, "dsound EnumerateA calls the callback");
  CHECK(ret & 0x80000u, "xaudio PlayBegin slice submitted (host checks bytes)");
  CHECK(ret & 0x100000u, "wasapi 24-bit buffer released (host checks PCM)");
  CHECK(ret & 0x200000u, "winmm timeGetTime is non-decreasing");

  // Host-side sink checks: the PCM must actually arrive, in the right
  // shape, not silence and not garbage.
  const sink_rec* slice = sink_find(22050, 1);
  CHECK(slice && slice->bytes == 180,
        "sink: PlayBegin slice delivered exactly 90 frames (180 bytes)");
  const sink_rec* w24 = sink_find(44100, 2);
  CHECK(w24 && w24->bytes > 0 && w24->max_abs_i16 > 30000,
        "sink: 24-bit WASAPI buffer arrived loud (was silence/garbage)");
  const sink_rec* ps = sink_find(11025, 1);
  CHECK(ps && ps->bytes == 16 && ps->max_abs_i16 > 0,
        "sink: PlaySound SND_MEMORY WAV arrived (11025 Hz, non-zero)");

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
