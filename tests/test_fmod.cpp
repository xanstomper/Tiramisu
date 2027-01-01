// tiramisu/tests/test_fmod.cpp
// FMOD bridge gate: the lifecycle a game exercises (create -> init ->
// createSound -> play -> channel control -> release), with a REAL wav
// decoded through the VFS and submitted to the mixer hook, plus the
// compressed named-silent path and the handle-model edge cases.
#include "../src/trt/bridge_fmod.h"
#include "../src/trt/bridge_audio.h"
#include "../src/trt/trt.h"

// kernel32 file surface (bridge_kernel32.cpp) for staging the test wav
extern "C" {
void* TRT_STDCALL trt_CreateFileW(const u16* name, u32 access, u32 share,
                                  void* sa, u32 disposition, u32 flags,
                                  void* tmpl);
int TRT_STDCALL trt_WriteFile(void* f, const void* buf, u32 bytes, u32* written,
                              void* overlapped);
int TRT_STDCALL trt_CloseHandle(void* h);
}

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <string>
#include <thread>
#include <unistd.h>

static int failures = 0;
#define CHECK(cond, name)                                     \
  do {                                                        \
    if (cond) {                                               \
      printf("  PASS %s\n", name);                            \
    } else {                                                  \
      printf("  FAIL %s\n", name);                            \
      ++failures;                                             \
    }                                                         \
  } while (0)

// ---- mixer capture hook: records every submit ----
struct capture {
  u64 voice_id = 0;
  u32 bytes = 0, rate = 0, channels = 0, bps = 0, is_float = 0;
  float volume = 0.f;
  int count = 0;
} g_cap;

int cap_submit(u64 voice_id, const void* pcm, u32 bytes, u32 rate,
               u32 channels, u32 bytes_per_sample, u32 is_float, float volume,
               void* user) {
  (void)pcm;
  (void)user;
  g_cap.voice_id = voice_id;
  g_cap.bytes = bytes;
  g_cap.rate = rate;
  g_cap.channels = channels;
  g_cap.bps = bytes_per_sample;
  g_cap.is_float = is_float;
  g_cap.volume = volume;
  ++g_cap.count;
  return 0;
}

// ---- build a real 16-bit stereo WAV in memory (440Hz, 0.5s @ 44.1k) ----
static u8 g_wav[44100 * 4 + 64];
static u32 g_wav_size = 0;

void make_wav(void) {
  const u32 rate = 44100, frames = 22050, channels = 2;
  u8* p = g_wav;
  memcpy(p, "RIFF", 4); p += 4;
  u32 riff_sz = 36 + frames * channels * 2;
  memcpy(p, &riff_sz, 4); p += 4;
  memcpy(p, "WAVEfmt ", 8); p += 8;
  u32 fmt_sz = 16; memcpy(p, &fmt_sz, 4); p += 4;
  u16 tag = 1, ch = (u16)channels; u32 rr = rate;
  u16 bits = 16;
  u32 byte_rate = rate * channels * 2; u16 align = (u16)(channels * 2);
  memcpy(p, &tag, 2); p += 2;
  memcpy(p, &ch, 2); p += 2;
  memcpy(p, &rr, 4); p += 4;
  memcpy(p, &byte_rate, 4); p += 4;
  memcpy(p, &align, 2); p += 2;
  memcpy(p, &bits, 2); p += 2;
  memcpy(p, "data", 4); p += 4;
  u32 data_sz = frames * channels * 2;
  memcpy(p, &data_sz, 4); p += 4;
  for (u32 i = 0; i < frames; ++i) {
    for (u32 c = 0; c < channels; ++c) {
      // 440 Hz sine, signed 16-bit
      double t = (double)i / (double)rate;
      double v = 0.4 * 32767.0 * __builtin_sin(2.0 * 3.141592653589793 * 440.0 * t);
      short s = (short)v;
      memcpy(p, &s, 2); p += 2;
    }
  }
  g_wav_size = (u32)(p - g_wav);
}

// stage the wav into the VFS as c:\fmod_test\tone.wav via the runtime's own
// file surface (CreateFileW), so the bridge's VFS path is exercised too.
static void stage_wav(void) {
  u16 path[64];
  const char* p8 = "c:\\fmod_test\\tone.wav";
  u32 n = 0;
  for (; p8[n]; ++n) path[n] = (u16)(u8)p8[n];
  path[n] = 0;
  void* f = trt_CreateFileW(path, 0x40000000 /*GENERIC_WRITE*/, 0, nullptr,
                            2 /*CREATE_ALWAYS*/, 0x80, nullptr);
  if (f) {
    u32 written = 0;
    trt_WriteFile(f, g_wav, g_wav_size, &written, nullptr);
    trt_CloseHandle(f);
  }
}

int main(void) {
  printf("=== test_fmod: FMOD bridge lifecycle ===\n");
  trt_backend be{};  // default backend: host alloc/protect
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_fmod();
  // PE32 routing: the C export must resolve on the FMOD module names and the
  // PE32 stdcall dispatcher must know it takes 3 arguments (a guessed 4-arg
  // pop corrupts the caller's stack on a 32-bit title).
  CHECK(trt_resolve_export("fmod.dll", "FMOD_Channel_GetPosition", 0) !=
            nullptr,
        "FMOD_Channel_GetPosition resolves on fmod.dll (C table)");
  CHECK(trt_resolve_export("fmodex.dll", "FMOD_Channel_GetPosition", 0) !=
            nullptr,
        "FMOD_Channel_GetPosition resolves on fmodex.dll (C table)");
  CHECK(trt_abi_arg_count("fmodex.dll", "FMOD_Channel_GetPosition") == 3,
        "PE32 arity for FMOD_Channel_GetPosition is 3");
  CHECK(trt_abi_arg_count("fmod.dll", "FMOD_Channel_GetPosition") == 3,
        "PE32 arity for FMOD_Channel_GetPosition (fmod.dll) is 3");
  trt_audio_set_voice_hook(&cap_submit, nullptr);
  // mount a scratch c: like the corpus runner does (the VFS needs the drive)
  char tmpl[] = "/tmp/tfm-XXXXXX";
  char* tmpdir = mkdtemp(tmpl);
  if (tmpdir) trt_vfs_mount("c:", tmpdir);
  make_wav();
  stage_wav();

  void* sys = nullptr;
  CHECK(fmod_System_Create(nullptr, &sys) == 0 && sys,
        "FMOD_System_Create -> handle");
  CHECK(fmod_System_Init(sys, 64, 0, nullptr) == 0,
        "FMOD_System_Init -> FMOD_OK");
  CHECK(fmod_System_SetOutput(sys, 3) == 0 &&
            fmod_System_SetSpeakerMode(sys, 1) == 0 &&
            fmod_System_SetDSPBufferSize(sys, 512, 4) == 0,
        "configuration setters accepted");

  // --- real wav through the VFS ---
  void* snd = nullptr;
  CHECK(fmod_System_CreateSound(sys, "c:\\fmod_test\\tone.wav", 0x00000002u,
                                    nullptr, &snd) == 0 &&
            snd != nullptr,
        "CreateSound(wav path via VFS) -> handle");
  u32 len = 0;
  CHECK(fmod_Sound_GetLength(snd, &len, 1) == 0 && len >= 480 && len <= 560,
        "Sound_GetLength(ms) decodes to ~500ms");
  void* ch = nullptr;
  CHECK(fmod_System_PlaySound(sys, snd, nullptr, 0, &ch) == 0 && ch,
        "PlaySound -> channel");
  CHECK(g_cap.count == 1 && g_cap.bytes == 22050u * 4u && g_cap.rate == 44100 &&
            g_cap.channels == 2 && g_cap.bps == 2,
        "mixer received the decoded PCM (22050 frames, 44.1k stereo s16)");
  float vol = 0.f;
  CHECK(fmod_Channel_SetVolume(ch, 0.5f) == 0 &&
            fmod_Channel_GetVolume(ch, &vol) == 0 && vol == 0.5f,
        "channel volume set/get");
  int playing = 0;
  CHECK(fmod_Channel_IsPlaying(ch, &playing) == 0 && playing == 1,
        "channel IsPlaying -> true");
  CHECK(fmod_Channel_Stop(ch) == 0, "Channel_Stop");
  CHECK(fmod_Channel_IsPlaying(ch, &playing) == 0 && playing == 0,
        "channel stopped");

  // --- streaming playhead clock: GetLength/HasPosition in MS and PCM, seek,
  //     pause/resume (the Rhythm-sync contract Geometry Dash depends on) ---
  {
    void* strm = nullptr;
    CHECK(fmod_System_CreateStream(sys, "c:\\fmod_test\\tone.wav", 0, nullptr,
                                   &strm) == 0 &&
              strm != nullptr,
          "CreateStream(wav via VFS) -> handle");
    u32 slen_ms = 0, slen_pcm = 0;
    CHECK(fmod_Sound_GetLength(strm, &slen_ms, 1) == 0 &&
              slen_ms >= 480 && slen_ms <= 560,
          "CreateStream GetLength(ms) ~500ms");
    CHECK(fmod_Sound_GetLength(strm, &slen_pcm, 2) == 0 &&
              slen_pcm == 22050u,
          "CreateStream GetLength(pcm) == 22050 frames");
    CHECK(slen_ms == (u32)((u64)slen_pcm * 1000ull / 44100ull),
          "GetLength ms and pcm agree at the sound rate");

    void* sch = nullptr;
    CHECK(fmod_System_PlaySound(sys, strm, nullptr, 0, &sch) == 0 && sch,
          "stream plays a real channel");
    float default_hz = -1.f;
    CHECK(fmod_Channel_GetFinalFrequency(sch, &default_hz) == 0 &&
              default_hz == 44100.0f,
          "GetFinalFrequency default after PlaySound is 44100 Hz");
    int p0_ms = -1, p0_pcm = -1;
    CHECK(fmod_Channel_GetPosition(sch, &p0_ms, 1) == 0 &&
              fmod_Channel_GetPosition(sch, &p0_pcm, 2) == 0,
          "GetPosition(ms/pcm) succeed");
    CHECK(p0_ms >= 0 && p0_ms < 100 && p0_pcm >= 0 && p0_pcm < 4410,
          "playhead starts near 0");
    {
      const int conv = (int)((u64)p0_pcm * 1000ull / 44100ull);
      CHECK(p0_ms >= conv - 2 && p0_ms <= conv + 2,
            "GetPosition ms and pcm describe the same frame");
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    int p1_ms = -1, p1_pcm = -1;
    CHECK(fmod_Channel_GetPosition(sch, &p1_ms, 1) == 0 &&
              fmod_Channel_GetPosition(sch, &p1_pcm, 2) == 0,
          "GetPosition(ms/pcm) after playback");
    CHECK(p1_ms >= p0_ms + 60, "GetPosition(ms) advances with real time");
    CHECK(p1_pcm > p0_pcm, "GetPosition(pcm) advances with real time");
    {
      const int conv = (int)((u64)p1_pcm * 1000ull / 44100ull);
      CHECK(p1_ms >= conv - 2 && p1_ms <= conv + 2,
            "ms and pcm stay in sync after advancing");
    }

    // seek backwards in MS, then in PCM; both move the reported playhead
    CHECK(fmod_Channel_SetPosition(sch, 40, 1) == 0, "SetPosition(40 ms)");
    int sm = -1, sp = -1;
    CHECK(fmod_Channel_GetPosition(sch, &sm, 1) == 0 &&
              fmod_Channel_GetPosition(sch, &sp, 2) == 0,
          "GetPosition after ms seek");
    CHECK(sm >= 40 && sm <= 130, "seek back to 40ms reports ~40ms");
    CHECK(sp >= 1764 && sp <= 5733, "seek back to 40ms reports the frame");

    CHECK(fmod_Channel_SetPosition(sch, 4410, 2) == 0,
          "SetPosition(4410 pcm)");
    CHECK(fmod_Channel_GetPosition(sch, &sp, 2) == 0, "GetPosition after pcm seek");
    CHECK(sp >= 4410 && sp <= 11025, "pcm seek lands at the requested frame");

    // pause freezes the clock, resume advances it again
    CHECK(fmod_Channel_SetPaused(sch, 1) == 0, "SetPaused(true)");
    int frozen0 = -1;
    fmod_Channel_GetPosition(sch, &frozen0, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    int frozen1 = -1;
    CHECK(fmod_Channel_GetPosition(sch, &frozen1, 1) == 0 &&
              frozen1 == frozen0,
          "paused playhead is frozen");
    CHECK(fmod_Channel_SetPaused(sch, 0) == 0, "SetPaused(false)");
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    int resumed = -1;
    CHECK(fmod_Channel_GetPosition(sch, &resumed, 1) == 0 &&
              resumed >= frozen1 + 50,
          "resume advances the playhead again");

    // SetFrequency takes Hz (not a rate ratio): 22050 Hz on a 44100 Hz sound
    // must run the playhead at half realtime, 88200 Hz at double.
    {
      float hz = 0.f;
      CHECK(fmod_Channel_SetFrequency(sch, 22050.0f) == 0 &&
                fmod_Channel_GetFinalFrequency(sch, &hz) == 0 &&
                hz == 22050.0f,
            "SetFrequency(22050 Hz) reflected by GetFinalFrequency");
      CHECK(fmod_Channel_SetPosition(sch, 0, 2) == 0,
            "seek to 0 before half-rate run");
      const auto t0 = std::chrono::steady_clock::now();
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      const auto t1 = std::chrono::steady_clock::now();
      int hpcm = -1;
      CHECK(fmod_Channel_GetPosition(sch, &hpcm, 2) == 0,
            "GetPosition at half rate succeeds");
      const double sec =
          std::chrono::duration<double>(t1 - t0).count();
      const double expect = sec * 22050.0;
      CHECK(hpcm >= (int)(expect * 0.6) &&
                hpcm <= (int)(expect * 1.4) + 500,
            "half-rate SetFrequency runs the playhead at ~0.5x");

      CHECK(fmod_Channel_SetFrequency(sch, 88200.0f) == 0 &&
                fmod_Channel_GetFinalFrequency(sch, &hz) == 0 &&
                hz == 88200.0f,
            "SetFrequency(88200 Hz) reflected by GetFinalFrequency");
      CHECK(fmod_Channel_SetPosition(sch, 0, 2) == 0,
            "seek to 0 before double-rate run");
      const auto d0 = std::chrono::steady_clock::now();
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      const auto d1 = std::chrono::steady_clock::now();
      int dpcm = -1;
      CHECK(fmod_Channel_GetPosition(sch, &dpcm, 2) == 0,
            "GetPosition at double rate succeeds");
      const double dsec =
          std::chrono::duration<double>(d1 - d0).count();
      const double dexpect = dsec * 88200.0;
      CHECK(dpcm >= (int)(dexpect * 0.6) &&
                dpcm <= (int)(dexpect * 1.4) + 500,
            "double-rate SetFrequency runs the playhead at ~2x realtime");
    }

    int bad_unit = 0;
    CHECK(fmod_Channel_GetPosition(sch, &bad_unit, 0x40) == 28,
          "GetPosition rejects an unknown time unit");
    fmod_Channel_Stop(sch);
    fmod_Sound_Release(strm);
  }

  // --- streaming MP3: length in both units + a live playhead ---
  {
    const char* paths[] = {"tests/fixtures/audio/sine22050.mp3",
                           "../tests/fixtures/audio/sine22050.mp3"};
    FILE* mf = nullptr;
    for (int i = 0; i < 2 && !mf; ++i) mf = fopen(paths[i], "rb");
    if (!mf) {
      printf("  FAIL mp3 fixture missing (tests/fixtures/audio/sine22050.mp3)\n");
      ++failures;
    } else {
      static u8 mp3buf[64 * 1024];
      const size_t got = fread(mp3buf, 1, sizeof(mp3buf), mf);
      fclose(mf);
      void* msnd = nullptr;
      u32 mex[2] = {64, (u32)got};
      CHECK(got > 0 &&
                fmod_System_CreateStream(sys, mp3buf,
                                         0x800u /*OPENMEMORY*/, mex,
                                         &msnd) == 0 &&
                msnd != nullptr,
            "CreateStream(mp3 memory) -> handle");
      u32 lms = 0, lpcm = 0;
      CHECK(fmod_Sound_GetLength(msnd, &lms, 1) == 0 && lms > 0,
            "mp3 stream GetLength(ms) > 0");
      CHECK(fmod_Sound_GetLength(msnd, &lpcm, 2) == 0 && lpcm > 0,
            "mp3 stream GetLength(pcm) > 0");
      CHECK(lpcm == 0 ||
                lms == (u32)((u64)lpcm * 1000ull / 22050ull),
            "mp3 stream ms/pcm lengths agree");
      void* mch = nullptr;
      CHECK(fmod_System_PlaySound(sys, msnd, nullptr, 0, &mch) == 0 && mch,
            "mp3 stream plays a real channel");
      std::this_thread::sleep_for(std::chrono::milliseconds(60));
      int mp = -1;
      CHECK(fmod_Channel_GetPosition(mch, &mp, 1) == 0 && mp > 0,
            "mp3 stream playhead advances");
      fmod_Channel_Stop(mch);
      fmod_Sound_Release(msnd);
    }
  }

  // --- looping sound: play -> feeder re-pushes ---
  u32 loop_mode = 0x00000002u;  // FMOD_LOOP_NORMAL
  CHECK(fmod_Sound_SetMode(snd, loop_mode) == 0, "Sound_SetMode(LOOP_NORMAL)");
  void* ch2 = nullptr;
  CHECK(fmod_System_PlaySound(sys, snd, nullptr, 0, &ch2) == 0 && ch2,
        "looping PlaySound -> channel");
  CHECK(g_cap.count >= 2, "feeder re-pushed the loop");
  fmod_Channel_Stop(ch2);

  // --- real MP3: fixture decoded through the bridge, PCM on the mixer ---
  {
    const char* paths[] = {"tests/fixtures/audio/sine22050.mp3",
                           "../tests/fixtures/audio/sine22050.mp3"};
    FILE* mf = nullptr;
    for (int i = 0; i < 2 && !mf; ++i) mf = fopen(paths[i], "rb");
    if (!mf) {
      printf("  FAIL mp3 fixture missing (tests/fixtures/audio/sine22050.mp3)\n");
      ++failures;
    } else {
      static u8 mp3buf[64 * 1024];
      const size_t got = fread(mp3buf, 1, sizeof(mp3buf), mf);
      fclose(mf);
      void* msnd = nullptr;
      u32 mex[2] = {64, (u32)got};
      CHECK(got > 0 &&
                fmod_System_CreateSound(sys, mp3buf, 0x800u /*OPENMEMORY*/, mex,
                                        &msnd) == 0 &&
                msnd != nullptr,
            "CreateSound(mp3 memory) -> handle");
      const int pre_mp3 = g_cap.count;
      void* mch = nullptr;
      CHECK(fmod_System_PlaySound(sys, msnd, nullptr, 0, &mch) == 0 && mch,
            "mp3 sound plays a real channel");
      CHECK(g_cap.count > pre_mp3 && g_cap.bytes > 0 && g_cap.rate == 22050 &&
                g_cap.channels == 1 && g_cap.bps == 2,
            "mp3 decoded to PCM (22050 Hz mono s16, real audio)");
      fmod_Channel_Stop(mch);
      fmod_Sound_Release(msnd);
    }
  }

  // --- real OGG/Vorbis: ffmpeg-generated fixture, decoded by stb_vorbis ---
  {
    const char* paths[] = {"tests/fixtures/audio/sine22050.ogg",
                           "../tests/fixtures/audio/sine22050.ogg"};
    FILE* of = nullptr;
    for (int i = 0; i < 2 && !of; ++i) of = fopen(paths[i], "rb");
    if (!of) {
      printf("  FAIL ogg fixture missing (tests/fixtures/audio/sine22050.ogg)\n");
      ++failures;
    } else {
      static u8 oggbuf[64 * 1024];
      const size_t oggot = fread(oggbuf, 1, sizeof(oggbuf), of);
      fclose(of);
      void* osnd = nullptr;
      u32 oex[2] = {64, (u32)oggot};
      CHECK(oggot > 0 &&
                fmod_System_CreateSound(sys, oggbuf, 0x800u /*OPENMEMORY*/, oex,
                                        &osnd) == 0 &&
                osnd != nullptr,
            "CreateSound(ogg memory) -> handle");
      const int pre_ogg2 = g_cap.count;
      void* och = nullptr;
      CHECK(fmod_System_PlaySound(sys, osnd, nullptr, 0, &och) == 0 && och,
            "ogg sound plays a real channel");
      CHECK(g_cap.count > pre_ogg2 && g_cap.bytes > 0 &&
                g_cap.rate == 22050 && g_cap.channels == 1 && g_cap.bps == 2,
            "ogg decoded to PCM via stb_vorbis (22050 Hz mono s16)");
      fmod_Channel_Stop(och);
      fmod_Sound_Release(osnd);
    }
  }

  // --- real FSB5 FADPCM & PCM16 containers: decoded via audio_codecs ---
  {
    // Build a valid 60-byte FSB5 header + 8-byte sample header + 140-byte FADPCM frame (256 samples, mono 44.1kHz)
    static u8 fsb[60 + 8 + 140];
    memset(fsb, 0, sizeof(fsb));
    memcpy(fsb, "FSB5", 4);
    u32 ver = 1, num_s = 1, shdr_sz = 8, name_sz = 0, data_sz = 140, mode_fadpcm = 14;
    memcpy(fsb + 4, &ver, 4);
    memcpy(fsb + 8, &num_s, 4);
    memcpy(fsb + 12, &shdr_sz, 4);
    memcpy(fsb + 16, &name_sz, 4);
    memcpy(fsb + 20, &data_sz, 4);
    memcpy(fsb + 24, &mode_fadpcm, 4);
    // sample header: next=0, freq_idx=8 (44100Hz), ch=0 (mono), data_off=0, samples=256
    u64 sh0 = (8ull << 1) | (256ull << 34);
    memcpy(fsb + 60, &sh0, 8);
    // FADPCM block: coefs=0x11111111 (idx 1 -> coef1=60), shifts=0x44444444, hist1=1200, hist2=600, alternating nibbles
    u8* blk = fsb + 68;
    u32 coefs = 0x11111111u, shifts = 0x44444444u;
    short h1 = 1200, h2 = 600;
    memcpy(blk + 0, &coefs, 4);
    memcpy(blk + 4, &shifts, 4);
    memcpy(blk + 8, &h1, 2);
    memcpy(blk + 10, &h2, 2);
    for (int i = 12; i < 140; ++i) blk[i] = (u8)((i & 1) ? 0x35 : 0xCA);

    void* fsnd = nullptr;
    u32 fex[2] = {64, (u32)sizeof(fsb)};
    CHECK(fmod_System_CreateSound(sys, fsb, 0x800u /*OPENMEMORY*/, fex, &fsnd) == 0 &&
              fsnd != nullptr,
          "CreateSound(FSB5 FADPCM memory) -> handle");
    const int pre_fsb = g_cap.count;
    void* fch = nullptr;
    CHECK(fmod_System_PlaySound(sys, fsnd, nullptr, 0, &fch) == 0 && fch,
          "FSB5 FADPCM sound plays a real channel");
    CHECK(g_cap.count > pre_fsb && g_cap.bytes == 256u * 2u &&
              g_cap.rate == 44100 && g_cap.channels == 1 && g_cap.bps == 2,
          "FSB5 FADPCM decoded to real s16 PCM (256 frames, 44.1kHz mono)");
    fmod_Channel_Stop(fch);
    fmod_Sound_Release(fsnd);

    // Build a WAV IMA-ADPCM (format 0x0011, 36-byte mono block -> 65 samples)
    static u8 ima_wav[44 + 36];
    memset(ima_wav, 0, sizeof(ima_wav));
    memcpy(ima_wav, "RIFF", 4);
    u32 rsz = 36 + 36; memcpy(ima_wav + 4, &rsz, 4);
    memcpy(ima_wav + 8, "WAVEfmt ", 8);
    u32 fsz = 16; memcpy(ima_wav + 16, &fsz, 4);
    u16 itag = 0x0011u, ich = 1, iba = 36, ibits = 4;
    u32 irate = 22050, ibr = 11025;
    memcpy(ima_wav + 20, &itag, 2);
    memcpy(ima_wav + 22, &ich, 2);
    memcpy(ima_wav + 24, &irate, 4);
    memcpy(ima_wav + 28, &ibr, 4);
    memcpy(ima_wav + 32, &iba, 2);
    memcpy(ima_wav + 34, &ibits, 2);
    memcpy(ima_wav + 36, "data", 4);
    u32 dsz = 36; memcpy(ima_wav + 40, &dsz, 4);
    short pred = 1000;
    memcpy(ima_wav + 44, &pred, 2);
    ima_wav[46] = 20;  // step index
    for (int i = 48; i < 80; ++i) ima_wav[i] = 0x29;

    void* isnd = nullptr;
    u32 iex[2] = {64, (u32)sizeof(ima_wav)};
    CHECK(fmod_System_CreateSound(sys, ima_wav, 0x800u /*OPENMEMORY*/, iex, &isnd) == 0 &&
              isnd != nullptr,
          "CreateSound(WAV IMA-ADPCM memory) -> handle");
    const int pre_ima = g_cap.count;
    void* ich_h = nullptr;
    CHECK(fmod_System_PlaySound(sys, isnd, nullptr, 0, &ich_h) == 0 && ich_h,
          "WAV IMA-ADPCM sound plays a real channel");
    CHECK(g_cap.count > pre_ima && g_cap.bytes == 65u * 2u &&
              g_cap.rate == 22050 && g_cap.channels == 1 && g_cap.bps == 2,
          "WAV IMA-ADPCM decoded to real s16 PCM (65 frames, 22.05kHz mono)");
    fmod_Channel_Stop(ich_h);
    fmod_Sound_Release(isnd);
  }

  // --- compressed: named-silent, handle still real ---
  static u8 ogg[8] = {'O', 'g', 'g', 'S', 0, 0, 0, 0};
  void* osnd = nullptr;
  u32 omode = 0x800u;  // FMOD_OPENMEMORY
  u32 ex[2] = {64, 8};  // cbsize, length
  CHECK(fmod_System_CreateSound(sys, ogg, omode, ex, &osnd) == 0 &&
            osnd != nullptr,
        "CreateSound(ogg memory) -> handle (named-silent path)");
  void* och = nullptr;
  const int pre_ogg = g_cap.count;
  CHECK(fmod_System_PlaySound(sys, osnd, nullptr, 0, &och) == 0 && och,
        "silent sound plays a real channel");
  CHECK(g_cap.count == pre_ogg, "no PCM submitted for the compressed sound");
  fmod_Channel_Stop(och);

  // --- hardening: malformed containers and handles (swarm/dec18-audio) ---
  {
    // WAV whose data chunk declares ~4 GiB. pos + clen used to wrap in u32,
    // so the chunk was accepted and the mixer was handed a payload length far
    // past the buffer.
    u8 bad[48];
    memset(bad, 0, sizeof(bad));
    memcpy(bad, "RIFF", 4);
    u32 rsz = 40; memcpy(bad + 4, &rsz, 4);
    memcpy(bad + 8, "WAVEfmt ", 8);
    u32 fsz = 16; memcpy(bad + 16, &fsz, 4);
    u16 tag = 1, ch = 1, ba = 2, bits = 16;
    u32 rate = 22050, br = 44100;
    memcpy(bad + 20, &tag, 2); memcpy(bad + 22, &ch, 2);
    memcpy(bad + 24, &rate, 4); memcpy(bad + 28, &br, 4);
    memcpy(bad + 32, &ba, 2); memcpy(bad + 34, &bits, 2);
    memcpy(bad + 36, "data", 4);
    u32 huge = 0xFFFFFFFFu - 44u + 1u;  // 44 + huge wraps to 0 as u32
    memcpy(bad + 40, &huge, 4);
    void* bs = nullptr;
    u32 bex[2] = {64, (u32)sizeof(bad)};
    CHECK(fmod_System_CreateSound(sys, bad, 0x800u, bex, &bs) == 0 && bs,
          "CreateSound(WAV with wrapping data-chunk length) returns a handle");
    const int pre_bad = g_cap.count;
    void* bch = nullptr;
    if (bs) {
      fmod_System_PlaySound(sys, bs, nullptr, 0, &bch);
      CHECK(g_cap.count == pre_bad,
            "wrapping WAV chunk length submits no out-of-bounds PCM");
      if (bch) fmod_Channel_Stop(bch);
      fmod_Sound_Release(bs);
    }

    // WAV declaring 64 channels: beyond the 8-channel mixer budget.
    u8 many[48];
    memcpy(many, g_wav, sizeof(many));
    u16 ch64 = 64; memcpy(many + 22, &ch64, 2);
    void* ms = nullptr;
    u32 mex2[2] = {64, (u32)sizeof(many)};
    CHECK(fmod_System_CreateSound(sys, many, 0x800u, mex2, &ms) == 0 && ms,
          "CreateSound(WAV with 64 channels) returns a handle");
    const int pre_many = g_cap.count;
    void* mch2 = nullptr;
    if (ms) {
      fmod_System_PlaySound(sys, ms, nullptr, 0, &mch2);
      CHECK(g_cap.count == pre_many || g_cap.channels <= 8,
            "64-channel WAV is not submitted with an out-of-range channel count");
      if (mch2) fmod_Channel_Stop(mch2);
      fmod_Sound_Release(ms);
    }

    // Truncated FSB5: header declares more data bytes than exist.
    u8 fsb[60 + 8];
    memset(fsb, 0, sizeof(fsb));
    memcpy(fsb, "FSB5", 4);
    u32 one = 1, shdr = 8, zero = 0, dsz = 0x7FFFFFF0u, mode = 2;
    memcpy(fsb + 8, &one, 4); memcpy(fsb + 12, &shdr, 4);
    memcpy(fsb + 16, &zero, 4); memcpy(fsb + 20, &dsz, 4);
    memcpy(fsb + 24, &mode, 4);
    void* fs = nullptr;
    u32 fex[2] = {64, (u32)sizeof(fsb)};
    CHECK(fmod_System_CreateSound(sys, fsb, 0x800u, fex, &fs) == 0 && fs,
          "CreateSound(truncated FSB5) returns a handle");
    const int pre_fsb2 = g_cap.count;
    void* fch2 = nullptr;
    if (fs) {
      fmod_System_PlaySound(sys, fs, nullptr, 0, &fch2);
      CHECK(g_cap.count == pre_fsb2, "truncated FSB5 submits no PCM");
      if (fch2) fmod_Channel_Stop(fch2);
      fmod_Sound_Release(fs);
    }

    // Interior (misaligned) handle pointers must be rejected, not dereferenced.
    void* interior = (void*)((char*)sys + 1);
    CHECK(fmod_System_Init(interior, 8, 0, nullptr) == 27,
          "misaligned system handle rejected with FMOD_ERR_INVALID_HANDLE");
    CHECK(fmod_System_Release(interior) == 27,
          "misaligned system handle release rejected");
    void* past = (void*)((char*)sys - 1);
    CHECK(fmod_Sound_Release(past) == 27,
          "handle one byte before a slot is rejected");
  }

  // --- handle discipline ---
  CHECK(fmod_Sound_Release(snd) == 0, "Sound_Release");
  CHECK(fmod_System_PlaySound(sys, snd, nullptr, 0, &ch) != 0,
        "released sound handle is rejected (no use-after-free)");
  CHECK(fmod_System_PlaySound(sys, (void*)0x1234, nullptr, 0, &ch) ==
            27, /* FMOD_ERR_INVALID_HANDLE (real SDK value) */
        "garbage handle rejected with FMOD_ERR_INVALID_HANDLE");
  CHECK(fmod_System_Release(sys) == 0, "System_Release");

  printf("RESULT: %s (%d failures)\n", failures ? "FAILURES" : "ALL PASS",
         failures);
  return failures ? 1 : 0;
}
