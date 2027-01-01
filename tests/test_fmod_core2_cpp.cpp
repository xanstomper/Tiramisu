// tiramisu/tests/test_fmod_core2_cpp.cpp
// FMOD Core 1.x/2.x C++ mangled-export gate: the MSVC-mangled members a
// modern fmod.dll (Geometry Dash 2.206/2.207 x64) imports must resolve and
// operate on the same handle model as the C bridge. Covers the Core
// System_Create/playSound/playDSP signatures, the ChannelControl base class
// members (including 64-bit getDSPClock and setFadePointRamp), the FMOD Ex
// playSound/playDSP adapters, and a real createStream -> playSound ->
// Channel::getPosition lifecycle for the MP3/OGG fixtures.
#include "../src/trt/bridge_fmod.h"
#include "../src/trt/bridge_audio.h"
#include "../src/trt/trt.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

static int failures = 0;
static int checks = 0;
#define CHECK(cond, what)                                             \
  do {                                                                \
    ++checks;                                                         \
    if (cond) {                                                       \
      printf("  PASS %s\n", what);                                    \
    } else {                                                          \
      printf("  FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);        \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

static void* resolve(const char* module, const char* symbol) {
  return trt_resolve_export(module, symbol, 0);
}

struct capture {
  int count = 0;
  u32 bytes = 0, rate = 0, channels = 0, bps = 0, is_float = 0;
};

static capture g_cap;

static int cap_submit(u64 voice_id, const void* pcm, u32 bytes, u32 rate,
                      u32 channels, u32 bytes_per_sample, u32 is_float,
                      float volume, void* user) {
  (void)voice_id;
  (void)pcm;
  (void)volume;
  (void)user;
  g_cap.bytes = bytes;
  g_cap.rate = rate;
  g_cap.channels = channels;
  g_cap.bps = bytes_per_sample;
  g_cap.is_float = is_float;
  ++g_cap.count;
  return 0;
}

static size_t load_fixture(const char* rel, unsigned char* buf, size_t cap) {
  const std::string paths[] = {std::string("tests/fixtures/audio/") + rel,
                               std::string("../tests/fixtures/audio/") + rel};
  for (const std::string& p : paths) {
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) continue;
    const size_t n = fread(buf, 1, cap, f);
    fclose(f);
    return n;
  }
  return 0;
}

int main(void) {
  printf("=== test_fmod_core2_cpp: FMOD Core 2.x C++ mangled table ===\n");
  trt_backend be{};
  trt_bridge_boot(&be);
  CHECK(trt_bridge_register_fmod() == 0, "register fmod");
  trt_audio_set_voice_hook(&cap_submit, nullptr);

  static const char* k_core_syms[] = {
      "?System_Create@FMOD@@YA?AW4FMOD_RESULT@@PEAPEAVSystem@1@I@Z",
      "?System_Create@FMOD@@YA?AW4FMOD_RESULT@@PEAPEAVSystem@1@@Z",
      "?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVSound@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z",
      "?playDSP@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVDSP@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z",
      "?getDSPClock@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_K0@Z",
      "?stop@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@XZ",
      "?setPaused@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z",
      "?getPaused@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z",
      "?setVolume@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z",
      "?getVolume@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z",
      "?setPitch@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z",
      "?getPitch@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z",
      "?setMute@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z",
      "?getMute@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z",
      "?isPlaying@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z",
      "?addDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAVDSP@2@@Z",
      "?removeDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVDSP@2@@Z",
      "?getDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAVDSP@2@@Z",
      "?setMode@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@I@Z",
      "?getMode@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z",
      "?set3DAttributes@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_VECTOR@@0@Z",
      "?setFadePointRamp@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_KM@Z",
      "?getLength@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAII@Z",
      "?getFormat@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_SOUND_TYPE@@PEAW4FMOD_SOUND_FORMAT@@PEAH2@Z",
      "?getNumSubSounds@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
      "?getSubSound@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAV12@@Z",
      "?setLoopCount@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z",
      "?getLoopCount@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
      "?setMode@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@I@Z",
      "?getMode@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z",
      "?setPosition@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@II@Z",
      "?getPosition@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAII@Z",
      "?setFrequency@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z",
      "?getFrequency@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z",
      "?setLoopCount@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z",
      "?getLoopCount@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z",
      "?setChannelGroup@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVChannelGroup@2@@Z",
      "?getChannelGroup@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVChannelGroup@2@@Z",
      "?getCurrentSound@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVSound@2@@Z",
  };
  bool all = true;
  for (const char* sym : k_core_syms) {
    if (!resolve("fmod.dll", sym)) {
      printf("  missing %s\n", sym);
      all = false;
    }
  }
  CHECK(all, "Core 2.x mangled exports resolve on fmod.dll");

  bool leaked = false;
  for (const char* sym : k_core_syms)
    if (resolve("fmodstudio.dll", sym) || resolve("fmodstudioL.dll", sym))
      leaked = true;
  CHECK(!leaked, "Core 2.x C++ names absent from Studio modules");

  using FnSysCreate2 = int TRT_GUEST_ABI (*)(void**, u32);
  using FnSysCreate1 = int TRT_GUEST_ABI (*)(void**);
  using FnSysInit = int TRT_GUEST_ABI (*)(void*, int, unsigned, void*);
  using FnCreateStream = int TRT_GUEST_ABI (*)(void*, const void*, u32,
                                               void*, void**);
  using FnPlaySound = int TRT_GUEST_ABI (*)(void*, void*, void*, bool, void**);
  using FnPlaySoundEx = int TRT_GUEST_ABI (*)(void*, int, void*, bool, void**);
  using FnPlayDSP = int TRT_GUEST_ABI (*)(void*, void*, void*, bool, void**);
  using FnPlayDSPEx = int TRT_GUEST_ABI (*)(void*, int, void*, bool, void**);
  using FnGetMasterGroup = int TRT_GUEST_ABI (*)(void*, void**);
  using FnSndGetLength = int TRT_GUEST_ABI (*)(void*, u32*, u32);
  using FnSndGetFormat = int TRT_GUEST_ABI (*)(void*, int*, int*, int*, int*);
  using FnSndNumSub = int TRT_GUEST_ABI (*)(void*, int*);
  using FnSndSub = int TRT_GUEST_ABI (*)(void*, int, void**);
  using FnSndSetLoop = int TRT_GUEST_ABI (*)(void*, int);
  using FnSndGetLoop = int TRT_GUEST_ABI (*)(void*, int*);
  using FnSndSetMode = int TRT_GUEST_ABI (*)(void*, u32);
  using FnSndGetMode = int TRT_GUEST_ABI (*)(void*, u32*);
  using FnChSetPos = int TRT_GUEST_ABI (*)(void*, u32, u32);
  using FnChGetPos = int TRT_GUEST_ABI (*)(void*, u32*, u32);
  using FnChSetFreq = int TRT_GUEST_ABI (*)(void*, float);
  using FnChGetFreq = int TRT_GUEST_ABI (*)(void*, float*);
  using FnChSetLoop = int TRT_GUEST_ABI (*)(void*, int);
  using FnChGetLoop = int TRT_GUEST_ABI (*)(void*, int*);
  using FnChSetGroup = int TRT_GUEST_ABI (*)(void*, void*);
  using FnChGetGroup = int TRT_GUEST_ABI (*)(void*, void**);
  using FnChGetCurSound = int TRT_GUEST_ABI (*)(void*, void**);
  using FnCcStop = int TRT_GUEST_ABI (*)(void*);
  using FnCcSetPaused = int TRT_GUEST_ABI (*)(void*, bool);
  using FnCcGetPaused = int TRT_GUEST_ABI (*)(void*, bool*);
  using FnCcSetVol = int TRT_GUEST_ABI (*)(void*, float);
  using FnCcGetVol = int TRT_GUEST_ABI (*)(void*, float*);
  using FnCcSetPitch = int TRT_GUEST_ABI (*)(void*, float);
  using FnCcGetPitch = int TRT_GUEST_ABI (*)(void*, float*);
  using FnCcSetMute = int TRT_GUEST_ABI (*)(void*, bool);
  using FnCcGetMute = int TRT_GUEST_ABI (*)(void*, bool*);
  using FnCcIsPlaying = int TRT_GUEST_ABI (*)(void*, bool*);
  using FnCcAddDsp = int TRT_GUEST_ABI (*)(void*, int, void*);
  using FnCcRemoveDsp = int TRT_GUEST_ABI (*)(void*, void*);
  using FnCcGetDsp = int TRT_GUEST_ABI (*)(void*, int, void**);
  using FnCcSetMode = int TRT_GUEST_ABI (*)(void*, u32);
  using FnCcGetMode = int TRT_GUEST_ABI (*)(void*, u32*);
  using FnCcSet3D = int TRT_GUEST_ABI (*)(void*, const void*, const void*);
  using FnCcSetFade = int TRT_GUEST_ABI (*)(void*, u64, float);
  using FnCcGetClock = int TRT_GUEST_ABI (*)(void*, u64*, u64*);
  using FnCreateDsp = int TRT_GUEST_ABI (*)(void*, int, void**);
  using FnRelease = int TRT_GUEST_ABI (*)(void*);

  auto sys_create2 = (FnSysCreate2)resolve(
      "fmod.dll", "?System_Create@FMOD@@YA?AW4FMOD_RESULT@@PEAPEAVSystem@1@I@Z");
  auto sys_create1 = (FnSysCreate1)resolve(
      "fmod.dll", "?System_Create@FMOD@@YA?AW4FMOD_RESULT@@PEAPEAVSystem@1@@Z");
  auto sys_init = (FnSysInit)resolve(
      "fmod.dll", "?init@System@FMOD@@QEAA?AW4FMOD_RESULT@@HIPEAX@Z");
  auto create_stream = (FnCreateStream)resolve(
      "fmod.dll", "?createStream@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEBDIPEAUFMOD_CREATESOUNDEXINFO@@PEAPEAVSound@2@@Z");
  auto play_core = (FnPlaySound)resolve(
      "fmod.dll", "?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVSound@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z");
  auto play_ex = (FnPlaySoundEx)resolve(
      "fmod.dll", "?playSound@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_CHANNELINDEX@@PEAVSound@2@_NPEAPEAVChannel@2@@Z");
  auto play_dsp_core = (FnPlayDSP)resolve(
      "fmod.dll", "?playDSP@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVDSP@2@PEAVChannelGroup@2@_NPEAPEAVChannel@2@@Z");
  auto play_dsp_ex = (FnPlayDSPEx)resolve(
      "fmod.dll", "?playDSP@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_CHANNELINDEX@@PEAVDSP@2@_NPEAPEAVChannel@2@@Z");
  auto get_master_group = (FnGetMasterGroup)resolve(
      "fmod.dll", "?getMasterChannelGroup@System@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVChannelGroup@2@@Z");
  auto snd_len = (FnSndGetLength)resolve(
      "fmod.dll", "?getLength@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAII@Z");
  auto snd_fmt = (FnSndGetFormat)resolve(
      "fmod.dll", "?getFormat@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAW4FMOD_SOUND_TYPE@@PEAW4FMOD_SOUND_FORMAT@@PEAH2@Z");
  auto snd_numsub = (FnSndNumSub)resolve(
      "fmod.dll", "?getNumSubSounds@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z");
  auto snd_sub = (FnSndSub)resolve(
      "fmod.dll", "?getSubSound@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAV12@@Z");
  auto snd_setloop = (FnSndSetLoop)resolve(
      "fmod.dll", "?setLoopCount@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z");
  auto snd_getloop = (FnSndGetLoop)resolve(
      "fmod.dll", "?getLoopCount@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z");
  auto snd_setmode = (FnSndSetMode)resolve(
      "fmod.dll", "?setMode@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@I@Z");
  auto snd_getmode = (FnSndGetMode)resolve(
      "fmod.dll", "?getMode@Sound@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z");
  auto ch_setpos = (FnChSetPos)resolve(
      "fmod.dll", "?setPosition@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@II@Z");
  auto ch_getpos = (FnChGetPos)resolve(
      "fmod.dll", "?getPosition@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAII@Z");
  auto ch_setfreq = (FnChSetFreq)resolve(
      "fmod.dll", "?setFrequency@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z");
  auto ch_getfreq = (FnChGetFreq)resolve(
      "fmod.dll", "?getFrequency@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z");
  auto ch_setloop = (FnChSetLoop)resolve(
      "fmod.dll", "?setLoopCount@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@H@Z");
  auto ch_getloop = (FnChGetLoop)resolve(
      "fmod.dll", "?getLoopCount@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAH@Z");
  auto ch_setgroup = (FnChSetGroup)resolve(
      "fmod.dll", "?setChannelGroup@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVChannelGroup@2@@Z");
  auto ch_getgroup = (FnChGetGroup)resolve(
      "fmod.dll", "?getChannelGroup@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVChannelGroup@2@@Z");
  auto ch_cur_sound = (FnChGetCurSound)resolve(
      "fmod.dll", "?getCurrentSound@Channel@FMOD@@QEAA?AW4FMOD_RESULT@@PEAPEAVSound@2@@Z");
  auto cc_stop = (FnCcStop)resolve(
      "fmod.dll", "?stop@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@XZ");
  auto cc_setpaused = (FnCcSetPaused)resolve(
      "fmod.dll", "?setPaused@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z");
  auto cc_getpaused = (FnCcGetPaused)resolve(
      "fmod.dll", "?getPaused@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z");
  auto cc_setvol = (FnCcSetVol)resolve(
      "fmod.dll", "?setVolume@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z");
  auto cc_getvol = (FnCcGetVol)resolve(
      "fmod.dll", "?getVolume@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z");
  auto cc_setpitch = (FnCcSetPitch)resolve(
      "fmod.dll", "?setPitch@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@M@Z");
  auto cc_getpitch = (FnCcGetPitch)resolve(
      "fmod.dll", "?getPitch@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAM@Z");
  auto cc_setmute = (FnCcSetMute)resolve(
      "fmod.dll", "?setMute@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_N@Z");
  auto cc_getmute = (FnCcGetMute)resolve(
      "fmod.dll", "?getMute@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z");
  auto cc_isplaying = (FnCcIsPlaying)resolve(
      "fmod.dll", "?isPlaying@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_N@Z");
  auto cc_adddsp = (FnCcAddDsp)resolve(
      "fmod.dll", "?addDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAVDSP@2@@Z");
  auto cc_removedsp = (FnCcRemoveDsp)resolve(
      "fmod.dll", "?removeDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAVDSP@2@@Z");
  auto cc_getdsp = (FnCcGetDsp)resolve(
      "fmod.dll", "?getDSP@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@HPEAPEAVDSP@2@@Z");
  auto cc_setmode = (FnCcSetMode)resolve(
      "fmod.dll", "?setMode@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@I@Z");
  auto cc_getmode = (FnCcGetMode)resolve(
      "fmod.dll", "?getMode@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEAI@Z");
  auto cc_set3d = (FnCcSet3D)resolve(
      "fmod.dll", "?set3DAttributes@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEBUFMOD_VECTOR@@0@Z");
  auto cc_setfade = (FnCcSetFade)resolve(
      "fmod.dll", "?setFadePointRamp@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@_KM@Z");
  auto cc_getclock = (FnCcGetClock)resolve(
      "fmod.dll", "?getDSPClock@ChannelControl@FMOD@@QEAA?AW4FMOD_RESULT@@PEA_K0@Z");
  auto create_dsp = (FnCreateDsp)resolve(
      "fmod.dll", "?createDSPByType@System@FMOD@@QEAA?AW4FMOD_RESULT@@W4FMOD_DSP_TYPE@@PEAPEAVDSP@2@@Z");
  auto dsp_release = (FnRelease)resolve(
      "fmod.dll", "?release@DSP@FMOD@@QEAA?AW4FMOD_RESULT@@XZ");

  CHECK(sys_create2 && sys_create1 && sys_init && create_stream && play_core &&
            play_ex && play_dsp_core && play_dsp_ex && get_master_group &&
            snd_len && snd_fmt && snd_numsub && snd_sub && snd_setloop &&
            snd_getloop && snd_setmode && snd_getmode && ch_setpos &&
            ch_getpos && ch_setfreq && ch_getfreq && ch_setloop && ch_getloop &&
            ch_setgroup && ch_getgroup && ch_cur_sound && cc_stop &&
            cc_setpaused && cc_getpaused && cc_setvol && cc_getvol &&
            cc_setpitch && cc_getpitch && cc_setmute && cc_getmute &&
            cc_isplaying && cc_adddsp && cc_removedsp && cc_getdsp &&
            cc_setmode && cc_getmode && cc_set3d && cc_setfade &&
            cc_getclock && create_dsp,
        "all Core 2.x wrapper pointers resolved");

  void* sys = nullptr;
  CHECK(sys_create2 && sys_create2(&sys, 0x00020214u) == 0 && sys,
        "System_Create(System**, headerversion)");
  CHECK(sys && sys_init && sys_init(sys, 64, 0, nullptr) == 0,
        "System::init via mangled name");

  void* sys1 = nullptr;
  CHECK(sys_create1 && sys_create1(&sys1) == 0 && sys1,
        "System_Create(System**) 1-arg form");
  CHECK(sys1 && fmod_System_Release(sys1) == 0,
        "1-arg System released");

  void* dsp = nullptr;
  CHECK(sys && create_dsp && create_dsp(sys, 0, &dsp) == 0 && dsp,
        "System::createDSPByType via mangled name");

  static unsigned char mp3buf[128 * 1024];
  static unsigned char oggbuf[128 * 1024];
  const size_t mp3len = load_fixture("sine22050.mp3", mp3buf, sizeof(mp3buf));
  const size_t ogglen = load_fixture("sine22050.ogg", oggbuf, sizeof(oggbuf));
  CHECK(mp3len > 0 && ogglen > 0, "MP3 and OGG fixtures loaded");

  void* snd = nullptr;
  u32 exinfo[2] = {64, (u32)mp3len};
  CHECK(sys && mp3len > 0 && create_stream && create_stream(
            sys, mp3buf, 0x800u, exinfo, &snd) == 0 && snd,
        "System::createStream(MP3 memory) -> sound");
  u32 len_ms = 0;
  CHECK(snd && snd_len && snd_len(snd, &len_ms, 1) == 0 &&
            len_ms >= 500 && len_ms <= 700,
        "Sound::getLength(MS) decodes MP3 to ~574ms");
  int ftype = -1, ffmt = -1, fch = 0, fbits = 0;
  CHECK(snd && snd_fmt && snd_fmt(snd, &ftype, &ffmt, &fch, &fbits) == 0 &&
            ftype == 0 && fch == 1 && fbits == 16,
        "Sound::getFormat reports mono 16-bit");
  int nsub = -1;
  CHECK(snd && snd_numsub && snd_numsub(snd, &nsub) == 0 && nsub >= 0,
        "Sound::getNumSubSounds accepted");
  void* sub = (void*)0x1;
  CHECK(snd && snd_sub && snd_sub(snd, 0, &sub) == 0,
        "Sound::getSubSound accepted");
  CHECK(snd && snd_setloop && snd_setloop(snd, 4) == 0 &&
            snd_getloop(snd, &nsub) == 0 && nsub == 4,
        "Sound::set/getLoopCount round-trip");
  u32 smode = 0;
  CHECK(snd && snd_setmode && snd_setmode(snd, 0x2u) == 0 &&
            snd_getmode(snd, &smode) == 0 && smode == 2,
        "Sound::set/getMode round-trip");
  CHECK(snd && snd_setmode(snd, 0x0u) == 0, "Sound mode reset to default");

  const int pre_play = g_cap.count;
  void* ch = nullptr;
  CHECK(sys && play_core && play_core(sys, snd, nullptr, false, &ch) == 0 &&
            ch != nullptr,
        "System::playSound Core signature -> channel");
  CHECK(g_cap.count > pre_play && g_cap.bytes > 0 && g_cap.rate == 22050 &&
            g_cap.channels == 1 && g_cap.bps == 2,
        "Core playSound submitted decoded MP3 PCM");

  void* group = nullptr;
  CHECK(sys && get_master_group &&
            get_master_group(sys, &group) == 0 && group,
        "System::getMasterChannelGroup");
  CHECK(ch && ch_setgroup && ch_setgroup(ch, group) == 0 && ch_getgroup &&
            ch_getgroup(ch, &group) == 0 && group != nullptr,
        "Channel::set/getChannelGroup round-trip");

  void* cur = nullptr;
  CHECK(ch && ch_cur_sound && ch_cur_sound(ch, &cur) == 0 && cur == snd,
        "Channel::getCurrentSound returns the playing sound");

  bool playing = false;
  CHECK(ch && cc_isplaying && cc_isplaying(ch, &playing) == 0 && playing,
        "ChannelControl::isPlaying -> true");
  bool paused = true;
  CHECK(ch && cc_getpaused && cc_getpaused(ch, &paused) == 0 && !paused,
        "ChannelControl::getPaused -> false");
  CHECK(ch && cc_setpaused && cc_setpaused(ch, true) == 0 &&
            cc_getpaused(ch, &paused) == 0 && paused,
        "ChannelControl::set/getPaused true");
  u32 pos0 = 0;
  CHECK(ch && ch_getpos && ch_getpos(ch, &pos0, 1) == 0,
        "Channel::getPosition(MS) accepted");
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  u32 pos1 = 0;
  CHECK(ch && ch_getpos && ch_getpos(ch, &pos1, 1) == 0 && pos1 == pos0,
        "Channel::getPosition stays put while paused");
  CHECK(ch && cc_setpaused && cc_setpaused(ch, false) == 0,
        "ChannelControl::setPaused(false)");
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  u32 pos2 = 0;
  CHECK(ch && ch_getpos && ch_getpos(ch, &pos2, 1) == 0 && pos2 > pos0 &&
            pos2 <= len_ms,
        "Channel::getPosition(MS) advances during playback");
  CHECK(ch && cc_setpaused(ch, true) == 0 && ch_setpos(ch, 200, 1) == 0 &&
            ch_getpos(ch, &pos0, 1) == 0 && pos0 == 200,
        "Channel::setPosition(MS) seeks the playhead");
  CHECK(ch && cc_setpaused && cc_setpaused(ch, false) == 0,
        "ChannelControl::setPaused(false) after seek");

  float v = 0.0f;
  CHECK(ch && cc_setvol && cc_setvol(ch, 0.5f) == 0 &&
            cc_getvol(ch, &v) == 0 && v == 0.5f,
        "ChannelControl::set/getVolume round-trip");
  CHECK(ch && cc_setpitch && cc_setpitch(ch, 1.25f) == 0 &&
            cc_getpitch(ch, &v) == 0 && v == 1.25f,
        "ChannelControl::set/getPitch round-trip");
  bool mute = false;
  CHECK(ch && cc_setmute && cc_setmute(ch, true) == 0 &&
            cc_getmute(ch, &mute) == 0 && mute,
        "ChannelControl::set/getMute true");
  CHECK(ch && cc_setmute && cc_setmute(ch, false) == 0 &&
            cc_getmute(ch, &mute) == 0 && !mute,
        "ChannelControl::set/getMute false");
  u32 chmode = 0;
  CHECK(ch && cc_setmode && cc_setmode(ch, 0x2u) == 0 &&
            cc_getmode(ch, &chmode) == 0 && chmode == 0x2u,
        "ChannelControl::set/getMode round-trip");
  struct vec { float x, y, z; } p3{1, 2, 3}, v3{0, 0, 0};
  CHECK(ch && cc_set3d && cc_set3d(ch, &p3, &v3) == 0,
        "ChannelControl::set3DAttributes(pos, vel)");
  CHECK(ch && cc_setfade && cc_setfade(ch, 0ull, 1.0f) == 0,
        "ChannelControl::setFadePointRamp accepted");
  u64 clk0 = 0x1234, clk1 = 0x5678;
  CHECK(ch && cc_getclock && cc_getclock(ch, &clk0, &clk1) == 0 &&
            clk0 == 0 && clk1 == 0,
        "ChannelControl::getDSPClock writes 64-bit outputs");
  void* attached = nullptr;
  CHECK(ch && dsp && cc_adddsp && cc_adddsp(ch, 0, dsp) == 0 &&
            cc_getdsp(ch, 0, &attached) == 0 && attached == dsp,
        "ChannelControl::addDSP/getDSP handle round-trip");
  CHECK(ch && cc_removedsp && cc_removedsp(ch, dsp) == 0 &&
            cc_getdsp(ch, 0, &attached) == 0 && attached == nullptr,
        "ChannelControl::removeDSP clears the attachment");
  CHECK(ch && ch_setfreq && ch_setfreq(ch, 1.5f) == 0 &&
            ch_getfreq(ch, &v) == 0 && v == 1.5f,
        "Channel::set/getFrequency round-trip");
  int cloop = 0;
  CHECK(ch && ch_setloop && ch_setloop(ch, 7) == 0 &&
            ch_getloop(ch, &cloop) == 0 && cloop == 7,
        "Channel::set/getLoopCount round-trip");
  CHECK(ch && cc_stop && cc_stop(ch) == 0 && cc_isplaying(ch, &playing) == 0 &&
            !playing,
        "ChannelControl::stop stops the channel");

  void* dch = nullptr;
  CHECK(sys && dsp && play_dsp_core &&
            play_dsp_core(sys, dsp, group, false, &dch) == 0 && dch,
        "System::playDSP Core signature -> channel");
  void* edch = nullptr;
  CHECK(sys && dsp && play_dsp_ex && play_dsp_ex(sys, 0, dsp, false, &edch) == 0 &&
            edch,
        "System::playDSP Ex adapter accepts channel index");
  if (dch) cc_stop && cc_stop(dch);
  if (edch) cc_stop && cc_stop(edch);

  const int pre_ex = g_cap.count;
  void* ech = nullptr;
  CHECK(sys && snd && play_ex &&
            play_ex(sys, 0, snd, false, &ech) == 0 && ech != nullptr,
        "System::playSound Ex adapter keeps channel index out of sound*");
  CHECK(g_cap.count > pre_ex && g_cap.bytes > 0,
        "Ex playSound submitted PCM");
  if (ech) cc_stop && cc_stop(ech);

  void* osnd = nullptr;
  u32 oex[2] = {64, (u32)ogglen};
  CHECK(sys && ogglen > 0 && create_stream &&
            create_stream(sys, oggbuf, 0x800u, oex, &osnd) == 0 && osnd,
        "System::createStream(OGG memory) -> sound");
  u32 olen = 0;
  CHECK(osnd && snd_len(osnd, &olen, 1) == 0 && olen >= 450 &&
            olen <= 550,
        "Sound::getLength(MS) decodes OGG to ~500ms");

  CHECK(dsp && dsp_release && dsp_release(dsp) == 0, "DSP release");
  CHECK(snd && fmod_Sound_Release(snd) == 0, "Sound_Release(MP3)");
  CHECK(osnd && fmod_Sound_Release(osnd) == 0, "Sound_Release(OGG)");
  CHECK(sys && fmod_System_Release(sys) == 0, "System_Release");

  printf("test_fmod_core2_cpp: %s (%d checks, %d failures)\n",
         failures == 0 ? "PASS" : "FAIL", checks, failures);
  return failures == 0 ? 0 : 1;
}
