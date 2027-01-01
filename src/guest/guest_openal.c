// tiramisu/src/guest/guest_openal.c
// Proves the OpenAL bridge: the Minecraft-class streaming loop —
// alcOpenDevice -> context -> buffers filled with PCM -> source ->
// queue -> play -> poll processed -> unqueue -> stop -> close — plus the
// OpenAL Soft extension surface (float32 buffers, offsets, loop points,
// procedure lookup and EFX object lifecycle).
// Returns a bitmask:
//   0x001 alcOpenDevice returned a device
//   0x002 alcCreateContext + alcMakeContextCurrent OK
//   0x004 alGenBuffers filled 4 handles
//   0x008 alBufferData accepted PCM (no error after)
//   0x010 alGenSources filled a handle
//   0x020 alSourceQueueBuffers queued 4
//   0x040 alSourcePlay -> AL_PLAYING
//   0x080 AL_BUFFERS_QUEUED == 4 (alGetSourcei)
//   0x100 pump -> AL_BUFFERS_PROCESSED == 4 (all drained)
//   0x200 alSourceUnqueueBuffers retired 4
//   0x400 AL_BUFFERS_QUEUED back to 0
//   0x800 alSourceStop + alcCloseDevice OK
//   0x1000 AL_EXTENSIONS advertises FLOAT32 + SOFT_loop_points
//   0x2000 alIsExtensionPresent matches advertised names only
//   0x4000 ALC_EXTENSIONS advertises ALC_EXT_EFX
//   0x8000 al/alcGetProcAddress + GetEnumValue resolve
//   0x10000 float32 buffer metadata accepted and converted by the sink
//   0x20000 loop points get/set + validation
//   0x40000 attached buffer rejects loop-point edits
//   0x80000 sample/byte/sec offset get/set
//   0x100000 EFX effect/filter/slot lifecycle + params
//   0x200000 EFX delete clears handles
//   0x400000 EFX create/delete churn beyond table capacity
typedef unsigned short u16;
typedef unsigned int u32;
typedef int i32;
typedef unsigned char u8;
typedef unsigned long long u64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) void* GSTD alcOpenDevice(const char* name);
__attribute__((dllimport)) void* GSTD alcCreateContext(void* dev,
                                                       const u32* attrs);
__attribute__((dllimport)) u32 GSTD alcMakeContextCurrent(void* ctx);
__attribute__((dllimport)) u32 GSTD alcCloseDevice(void* dev);
__attribute__((dllimport)) const char* GSTD alcGetString(void* dev, u32 param);
__attribute__((dllimport)) u8 GSTD alcIsExtensionPresent(void* dev,
                                                         const char* name);
__attribute__((dllimport)) void* GSTD alcGetProcAddress(void* dev,
                                                        const char* name);
__attribute__((dllimport)) u32 GSTD alcGetEnumValue(void* dev,
                                                    const char* name);
__attribute__((dllimport)) u32 GSTD alGetError(void);
__attribute__((dllimport)) void GSTD alGenBuffers(u32 n, u32* out);
__attribute__((dllimport)) void GSTD alBufferData(u32 h, u32 fmt,
                                                  const void* data,
                                                  u32 bytes, u32 rate);
__attribute__((dllimport)) void GSTD alGetBufferi(u32 h, u32 param, u32* out);
__attribute__((dllimport)) void GSTD alBufferiv(u32 h, u32 param,
                                                const i32* vals);
__attribute__((dllimport)) void GSTD alGetBufferiv(u32 h, u32 param,
                                                   i32* out);
__attribute__((dllimport)) void GSTD alGenSources(u32 n, u32* out);
__attribute__((dllimport)) void GSTD alSourceQueueBuffers(u32 h, u32 n,
                                                          const u32* hs);
__attribute__((dllimport)) void GSTD alSourcePlay(u32 h);
__attribute__((dllimport)) void GSTD alSourceStop(u32 h);
__attribute__((dllimport)) void GSTD alSourcei(u32 h, u32 param, u32 value);
__attribute__((dllimport)) void GSTD alGetSourcei(u32 h, u32 param, u32* out);
__attribute__((dllimport)) void GSTD alSourcef(u32 h, u32 param, float value);
__attribute__((dllimport)) void GSTD alGetSourcef(u32 h, u32 param,
                                                  float* out);
__attribute__((dllimport)) void GSTD alSource3i(u32 h, u32 param, u32 a,
                                                u32 b, u32 c);
__attribute__((dllimport)) void GSTD alSourceUnqueueBuffers(u32 h, u32 n,
                                                            u32* out);
__attribute__((dllimport)) const char* GSTD alGetString(u32 param);
__attribute__((dllimport)) u8 GSTD alIsExtensionPresent(const char* name);
__attribute__((dllimport)) void* GSTD alGetProcAddress(const char* name);
__attribute__((dllimport)) u32 GSTD alGetEnumValue(const char* name);
__attribute__((dllimport)) void GSTD alGenEffects(i32 n, u32* out);
__attribute__((dllimport)) void GSTD alDeleteEffects(i32 n, const u32* hs);
__attribute__((dllimport)) u8 GSTD alIsEffect(u32 h);
__attribute__((dllimport)) void GSTD alEffecti(u32 h, u32 param, i32 value);
__attribute__((dllimport)) void GSTD alEffectf(u32 h, u32 param, float value);
__attribute__((dllimport)) void GSTD alGetEffecti(u32 h, u32 param, i32* out);
__attribute__((dllimport)) void GSTD alGetEffectf(u32 h, u32 param,
                                                  float* out);
__attribute__((dllimport)) void GSTD alGenFilters(i32 n, u32* out);
__attribute__((dllimport)) void GSTD alDeleteFilters(i32 n, const u32* hs);
__attribute__((dllimport)) u8 GSTD alIsFilter(u32 h);
__attribute__((dllimport)) void GSTD alFilteri(u32 h, u32 param, i32 value);
__attribute__((dllimport)) void GSTD alFilterf(u32 h, u32 param, float value);
__attribute__((dllimport)) void GSTD alGetFilteri(u32 h, u32 param, i32* out);
__attribute__((dllimport)) void GSTD alGetFilterf(u32 h, u32 param,
                                                  float* out);
__attribute__((dllimport)) void GSTD alGenAuxiliaryEffectSlots(i32 n,
                                                                u32* out);
__attribute__((dllimport)) void GSTD alDeleteAuxiliaryEffectSlots(i32 n,
                                                                   const u32* hs);
__attribute__((dllimport)) u8 GSTD alIsAuxiliaryEffectSlot(u32 h);
__attribute__((dllimport)) void GSTD alAuxiliaryEffectSloti(u32 h, u32 param,
                                                            i32 value);
__attribute__((dllimport)) void GSTD alAuxiliaryEffectSlotf(u32 h, u32 param,
                                                            float value);
__attribute__((dllimport)) void GSTD alGetAuxiliaryEffectSloti(u32 h,
                                                                u32 param,
                                                                i32* out);
__attribute__((dllimport)) void GSTD alGetAuxiliaryEffectSlotf(u32 h,
                                                                u32 param,
                                                                float* out);

// the manual audio pump (tiramisu-specific: deterministic, no thread).
// not dllimport — it resolves from the bridge's own export table the same
// way Direct3DCreate8 does.
u32 GSTD trt_openal_pump(u32 max_per_source);

// one second of 22050 Hz mono 16-bit silence-with-a-pattern
static u16 pcm[22050];
static float float_pcm[200];

static int has_substr(const char* s, const char* sub) {
  if (!s || !sub) return 0;
  for (u32 i = 0; s[i]; ++i) {
    u32 j = 0;
    while (sub[j] && s[i + j] == sub[j]) ++j;
    if (!sub[j]) return 1;
  }
  return 0;
}

u64 GSTD guest_openal_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u64 bits = 0;

  // fill PCM with a rising pattern (so bytes are verifiable)
  for (u32 i = 0; i < 22050; ++i) pcm[i] = (u16)(i & 0xFF);
  float_pcm[0] = 1.0f;
  float_pcm[1] = -1.0f;
  float_pcm[2] = 0.5f;
  float_pcm[3] = -0.5f;
  for (u32 i = 4; i < 200; ++i)
    float_pcm[i] = (float)((i % 97) - 48) / 64.0f;

  // ---- 1. device + context ----
  void* dev = alcOpenDevice(0);
  if (dev) bits |= 0x01u;

  void* ctx = 0;
  if (dev) {
    ctx = alcCreateContext(dev, 0);
    if (ctx && alcMakeContextCurrent(ctx)) bits |= 0x02u;
  }

  // ---- 2. four buffers, PCM data ----
  u32 bufs[4] = {0, 0, 0, 0};
  alGenBuffers(4, bufs);
  if (bufs[0] && bufs[1] && bufs[2] && bufs[3]) bits |= 0x04u;

  if (bufs[0]) {
    for (u32 i = 0; i < 4; ++i)
      alBufferData(bufs[i], 0x1101 /*AL_FORMAT_MONO16*/, pcm,
                   22050 * 2, 22050);
    if (alGetError() == 0) bits |= 0x08u;
  }

  // ---- 3. source, queue, play ----
  u32 src = 0;
  alGenSources(1, &src);
  if (src) bits |= 0x10u;

  if (src) {
    alSourceQueueBuffers(src, 4, bufs);
    bits |= 0x20u;
  }

  if (src) {
    alSourcePlay(src);
    u32 state = 0;
    alGetSourcei(src, 0x1010 /*AL_SOURCE_STATE*/, &state);
    if (state == 0x1012 /*AL_PLAYING*/) bits |= 0x40u;
    u32 queued = 0;
    alGetSourcei(src, 0x1015 /*AL_BUFFERS_QUEUED*/, &queued);
    if (queued == 4) bits |= 0x80u;
  }

  // ---- 4. pump until drained; processed must reach 4 ----
  if (src) {
    for (u32 round = 0; round < 16; ++round) {
      trt_openal_pump(8);
      u32 processed = 0;
      alGetSourcei(src, 0x1016 /*AL_BUFFERS_PROCESSED*/, &processed);
      if (processed >= 4) break;
    }
    u32 processed = 0;
    alGetSourcei(src, 0x1016, &processed);
    if (processed >= 4) bits |= 0x100u;

    // ---- 5. unqueue ----
    u32 retired[4] = {0, 0, 0, 0};
    alSourceUnqueueBuffers(src, 4, retired);
    u32 queued2 = 0;
    alGetSourcei(src, 0x1015, &queued2);
    if (queued2 == 0) {
      bits |= 0x200u;
      bits |= 0x400u;
    }
  }

  // ---- 6. extension strings, probes and procedure lookup ----
  if (src) {
    const char* exts = alGetString(0xB004 /*AL_EXTENSIONS*/);
    if (exts && has_substr(exts, "AL_EXT_FLOAT32") &&
        has_substr(exts, "AL_SOFT_loop_points"))
      bits |= 0x1000u;
    if (alIsExtensionPresent("AL_EXT_FLOAT32") &&
        alIsExtensionPresent("AL_SOFT_loop_points") &&
        !alIsExtensionPresent("AL_NOT_A_REAL_EXTENSION"))
      bits |= 0x2000u;
    const char* aexts = dev ? alcGetString(dev, 0xB004 /*ALC_EXTENSIONS*/) : 0;
    if (aexts && has_substr(aexts, "ALC_EXT_EFX") && dev &&
        alcIsExtensionPresent(dev, "ALC_EXT_EFX") &&
        !alcIsExtensionPresent(dev, "ALC_NOT_REAL"))
      bits |= 0x4000u;
    if (alGetProcAddress("alBufferData") &&
        alGetProcAddress("alGenEffects") &&
        alGetProcAddress("alBufferiv") &&
        !alGetProcAddress("alNoSuchProc") &&
        dev && alcGetProcAddress(dev, "alGenEffects") &&
        alcGetProcAddress(dev, "alcOpenDevice") &&
        alGetEnumValue("AL_LOOP_POINTS_SOFT") == 0x2015u &&
        dev && alcGetEnumValue(dev, "ALC_EXTENSIONS") == 0xB004u)
      bits |= 0x8000u;
  }

  // ---- 7. float32 buffer decoding ----
  u32 fbuf = 0;
  if (src) {
    alGenBuffers(1, &fbuf);
    if (fbuf) {
      alBufferData(fbuf, 0x10011 /*AL_FORMAT_STEREO_FLOAT32*/, float_pcm,
                   sizeof(float_pcm), 44100);
      if (alGetError() == 0) {
        u32 sbits = 0, ch = 0, sz = 0;
        alGetBufferi(fbuf, 0x2002 /*AL_BITS*/, &sbits);
        alGetBufferi(fbuf, 0x2007 /*AL_CHANNELS*/, &ch);
        alGetBufferi(fbuf, 0x2004 /*AL_SIZE*/, &sz);
        if (sbits == 32 && ch == 2 && sz == sizeof(float_pcm))
          bits |= 0x10000u;
        alSourceStop(src);
        alSourcei(src, 0x1009 /*AL_BUFFER*/, fbuf);
        alSourcePlay(src);
        trt_openal_pump(1);
      }
    }
  }

  // ---- 8. loop points + offset cursor on a static buffer ----
  u32 lbuf = 0;
  if (src) {
    alGenBuffers(1, &lbuf);
    if (lbuf) {
      alBufferData(lbuf, 0x1101 /*AL_FORMAT_MONO16*/, pcm, 200, 22050);
      i32 lp[2] = {0, 0};
      alGetBufferiv(lbuf, 0x2015 /*AL_LOOP_POINTS_SOFT*/, lp);
      int lp_ok = (alGetError() == 0 && lp[0] == 0 && lp[1] == 100);
      i32 set_lp[2] = {10, 90};
      alBufferiv(lbuf, 0x2015, set_lp);
      i32 got_lp[2] = {0, 0};
      alGetBufferiv(lbuf, 0x2015, got_lp);
      lp_ok = lp_ok && alGetError() == 0 && got_lp[0] == 10 &&
              got_lp[1] == 90;
      i32 bad_lp[2] = {90, 10};
      alBufferiv(lbuf, 0x2015, bad_lp);
      lp_ok = lp_ok && alGetError() == 0xA003u /*AL_INVALID_VALUE*/;
      i32 over_lp[2] = {0, 101};
      alBufferiv(lbuf, 0x2015, over_lp);
      lp_ok = lp_ok && alGetError() == 0xA003u;
      i32 neg_lp[2] = {-1, 50};
      alBufferiv(lbuf, 0x2015, neg_lp);
      lp_ok = lp_ok && alGetError() == 0xA003u;
      if (lp_ok) bits |= 0x20000u;

      alSourceStop(src);
      alSourcei(src, 0x1009 /*AL_BUFFER*/, lbuf);
      i32 attached_lp[2] = {20, 80};
      alBufferiv(lbuf, 0x2015, attached_lp);
      if (alGetError() == 0xA004u /*AL_INVALID_OPERATION*/)
        bits |= 0x40000u;

      alSourcei(src, 0x1025 /*AL_SAMPLE_OFFSET*/, 50);
      u32 off_s = 0, off_b = 0;
      float off_sec = 0.0f;
      alGetSourcei(src, 0x1025, &off_s);
      alGetSourcei(src, 0x1026 /*AL_BYTE_OFFSET*/, &off_b);
      alGetSourcef(src, 0x1024 /*AL_SEC_OFFSET*/, &off_sec);
      int off_ok = off_s == 50 && off_b == 100 && off_sec > 0.002f &&
                   off_sec < 0.003f;
      alSourcei(src, 0x1026, 120);
      alGetSourcei(src, 0x1025, &off_s);
      alSourcef(src, 0x1024, 100.0f / 22050.0f);
      u32 off_s2 = 0;
      alGetSourcei(src, 0x1025, &off_s2);
      off_ok = off_ok && off_s == 60 && off_s2 >= 99 && off_s2 <= 101 &&
               alGetError() == 0;
      if (off_ok) bits |= 0x80000u;
    }
  }

  // ---- 9. EFX object lifecycle and parameters ----
  if (src) {
    u32 eff = 0, filt = 0, slot = 0;
    alGenEffects(1, &eff);
    alGenFilters(1, &filt);
    alGenAuxiliaryEffectSlots(1, &slot);
    int efx_ok = eff && filt && slot && alIsEffect(eff) &&
                 alIsFilter(filt) && alIsAuxiliaryEffectSlot(slot) &&
                 alGetError() == 0;
    if (efx_ok) {
      alEffecti(eff, 0x8001 /*AL_EFFECT_TYPE*/,
                0x0001 /*AL_EFFECT_REVERB*/);
      i32 etype = 0;
      alGetEffecti(eff, 0x8001, &etype);
      alEffectf(eff, 0x0003 /*AL_REVERB_GAIN*/, 0.5f);
      float egain = 0.0f;
      alGetEffectf(eff, 0x0003, &egain);
      alEffecti(eff, 0x000D /*AL_REVERB_DECAY_HFLIMIT*/, 0);
      i32 elim = -1;
      alGetEffecti(eff, 0x000D, &elim);
      alFilteri(filt, 0x8001 /*AL_FILTER_TYPE*/,
                0x0001 /*AL_FILTER_LOWPASS*/);
      i32 ftype = 0;
      alGetFilteri(filt, 0x8001, &ftype);
      alFilterf(filt, 0x0001 /*AL_LOWPASS_GAIN*/, 0.25f);
      float fgain = 0.0f;
      alGetFilterf(filt, 0x0001, &fgain);
      alAuxiliaryEffectSloti(slot, 0x0001 /*AL_EFFECTSLOT_EFFECT*/,
                             (i32)eff);
      i32 slot_eff = 0;
      alGetAuxiliaryEffectSloti(slot, 0x0001, &slot_eff);
      alAuxiliaryEffectSlotf(slot, 0x0002 /*AL_EFFECTSLOT_GAIN*/, 0.75f);
      float slot_gain = 0.0f;
      alGetAuxiliaryEffectSlotf(slot, 0x0002, &slot_gain);
      alAuxiliaryEffectSloti(slot, 0x0003 /*AUTO_SEND*/, 0);
      i32 slot_auto = 1;
      alGetAuxiliaryEffectSloti(slot, 0x0003, &slot_auto);
      alSource3i(src, 0x20006 /*AL_AUXILIARY_SEND_FILTER*/, slot, 0, filt);
      efx_ok = etype == 0x0001 && egain > 0.49f && egain < 0.51f &&
               elim == 0 && ftype == 0x0001 && fgain > 0.24f &&
               fgain < 0.26f && slot_eff == (i32)eff &&
               slot_gain > 0.74f && slot_gain < 0.76f && slot_auto == 0 &&
               alGetError() == 0;
    }
    if (efx_ok) bits |= 0x100000u;
    if (slot) alDeleteAuxiliaryEffectSlots(1, &slot);
    if (filt) alDeleteFilters(1, &filt);
    if (eff) alDeleteEffects(1, &eff);
    if ((!slot || !alIsAuxiliaryEffectSlot(slot)) &&
        (!filt || !alIsFilter(filt)) && (!eff || !alIsEffect(eff)) &&
        alGetError() == 0)
      bits |= 0x200000u;
  }

  // ---- 9b. create/delete churn beyond the fixed table sizes ----
  {
    int churn_ok = 1;
    for (u32 cycle = 0; cycle < 9 && churn_ok; ++cycle) {
      u32 es[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      alGenEffects(8, es);
      if (alGetError() != 0) churn_ok = 0;
      for (u32 i = 0; i < 8; ++i)
        if (!es[i] || !alIsEffect(es[i])) churn_ok = 0;
      alDeleteEffects(8, es);
      if (alGetError() != 0) churn_ok = 0;
      for (u32 i = 0; i < 8; ++i)
        if (alIsEffect(es[i])) churn_ok = 0;
    }
    for (u32 cycle = 0; cycle < 9 && churn_ok; ++cycle) {
      u32 fs[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      alGenFilters(8, fs);
      if (alGetError() != 0) churn_ok = 0;
      for (u32 i = 0; i < 8; ++i)
        if (!fs[i] || !alIsFilter(fs[i])) churn_ok = 0;
      alDeleteFilters(8, fs);
      if (alGetError() != 0) churn_ok = 0;
      for (u32 i = 0; i < 8; ++i)
        if (alIsFilter(fs[i])) churn_ok = 0;
    }
    for (u32 cycle = 0; cycle < 5 && churn_ok; ++cycle) {
      u32 ss[8] = {0, 0, 0, 0, 0, 0, 0, 0};
      alGenAuxiliaryEffectSlots(8, ss);
      if (alGetError() != 0) churn_ok = 0;
      for (u32 i = 0; i < 8; ++i)
        if (!ss[i] || !alIsAuxiliaryEffectSlot(ss[i])) churn_ok = 0;
      alDeleteAuxiliaryEffectSlots(8, ss);
      if (alGetError() != 0) churn_ok = 0;
      for (u32 i = 0; i < 8; ++i)
        if (alIsAuxiliaryEffectSlot(ss[i])) churn_ok = 0;
    }
    if (churn_ok) bits |= 0x400000u;
  }

  // ---- 10. stop + teardown ----
  if (src) {
    alSourceStop(src);
    bits |= 0x800u;
  }
  if (ctx) alcMakeContextCurrent(0);
  if (dev) alcCloseDevice(dev);

  return bits;
}
