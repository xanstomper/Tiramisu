// tiramisu/src/guest/guest_wine_audio.c
// The Wine audio port, driven the way a shipping game drives it:
//   DirectSound (positions, volume/pan, lock wrap, 3D listener, enumerate)
//   XAudio2 (GetState decay, voice callbacks, PlayBegin slice, freq ratio,
//            channel mask, voice details, X3DAudio Doppler)
//   WASAPI (IsFormatSupported 24-bit, Initialize 24-bit, clock QPC,
//           stream volume, endpoint volume, QI strictness)
//   winmm (waveOut float + WOM_DONE, PlaySound SND_MEMORY, MCI waveaudio,
//          timeGetTime monotonic, waveIn device count)
//   msacm32 (PrepareHeader PREPARED-only, Convert sets DONE)
// Returns a bitmask of what worked; the host test also observes the sink.
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned long long u64;
typedef long long i64;
typedef int i32;

int _fltused = 1;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

__attribute__((dllimport)) i32 GSTD DirectSoundCreate8(const void* guid,
                                                       void** out,
                                                       void* unk);
__attribute__((dllimport)) i32 GSTD XAudio2Create(void** out, u32 flags,
                                                  u32 processor);
__attribute__((dllimport)) i32 GSTD CoCreateInstance(const void* clsid,
                                                     void* outer, u32 ctx,
                                                     const void* iid,
                                                     void** out);
__attribute__((dllimport)) i32 GSTD X3DAudioInitialize(u32 mask, float sos,
                                                       u8* instance);
__attribute__((dllimport)) void GSTD X3DAudioCalculate(const u8* instance,
                                                       const void* listener,
                                                       const void* emitter,
                                                       u32 flags, void* dsp);
__attribute__((dllimport)) u32 GSTD timeGetTime(void);
__attribute__((dllimport)) u32 GSTD waveOutGetNumDevs(void);
__attribute__((dllimport)) u32 GSTD waveInGetNumDevs(void);
__attribute__((dllimport)) u32 GSTD waveOutOpen(u64* handle, u32 dev, u64 fmt,
                                                u64 cb, u64 inst, u32 flags);
__attribute__((dllimport)) u32 GSTD waveOutPrepareHeader(u64 hwo, void* hdr,
                                                         u32 cb);
__attribute__((dllimport)) u32 GSTD waveOutWrite(u64 hwo, void* hdr, u32 cb);
__attribute__((dllimport)) u32 GSTD waveOutClose(u64 hwo);
__attribute__((dllimport)) u32 GSTD PlaySoundW(const u16* name, void* mod,
                                               u32 flags);
__attribute__((dllimport)) u32 GSTD mciSendStringW(const u16* cmd, u16* ret,
                                                   u32 ret_len, void* hwnd);
__attribute__((dllimport)) u32 GSTD acmStreamOpen(void** phs, void* had,
                                                  const void* src,
                                                  const void* dst, void* flt,
                                                  u64 cb, u64 inst, u32 flags);
__attribute__((dllimport)) u32 GSTD acmStreamPrepareHeader(void* h, void* hdr,
                                                           u32 cb);
__attribute__((dllimport)) u32 GSTD acmStreamConvert(void* h, void* hdr,
                                                     u32 cb);
__attribute__((dllimport)) u32 GSTD acmStreamUnprepareHeader(void* h,
                                                             void* hdr, u32 cb);
__attribute__((dllimport)) u32 GSTD acmStreamClose(void* h, u32 flags);

static void* vmethod(void* obj, u32 slot) {
  void** vtbl = *(void***)obj;
  return vtbl[slot];
}

static void spin_ms(u32 ms) {
  const u32 t0 = timeGetTime();
  while ((u32)(timeGetTime() - t0) < ms) {
    for (volatile int i = 0; i < 1000; ++i) {
    }
  }
}

// ---- IXAudio2VoiceCallback (guest COM object) ----
static volatile int g_on_buffer_end = 0;
static volatile int g_on_stream_end = 0;
static int GSTD cb_QI(void* self, const void* iid, void** out) {
  (void)iid;
  if (out) *out = self;
  return 0;
}
static u32 GSTD cb_AddRef(void* self) { (void)self; return 1; }
static u32 GSTD cb_Release(void* self) { (void)self; return 1; }
static void GSTD cb_OnBufferStart(void* self, void* ctx) {
  (void)self; (void)ctx;
}
static void GSTD cb_OnBufferEnd(void* self, void* ctx) {
  (void)self; (void)ctx;
  g_on_buffer_end = 1;
}
static void GSTD cb_OnStreamEnd(void* self) {
  (void)self;
  g_on_stream_end = 1;
}
static void GSTD cb_OnLoopEnd(void* self, void* ctx) {
  (void)self; (void)ctx;
}
static void GSTD cb_OnPassStart(void* self, u32 bytes) {
  (void)self; (void)bytes;
}
static void GSTD cb_OnPassEnd(void* self) { (void)self; }
static void GSTD cb_OnVoiceError(void* self, void* ctx, i32 hr) {
  (void)self; (void)ctx; (void)hr;
}
// Wine xaudio2.idl: no IUnknown. 0 PassStart 1 PassEnd 2 StreamEnd
// 3 BufferStart 4 BufferEnd 5 LoopEnd 6 VoiceError
static void* g_cb_vtbl[7] = {
    (void*)cb_OnPassStart, (void*)cb_OnPassEnd, (void*)cb_OnStreamEnd,
    (void*)cb_OnBufferStart, (void*)cb_OnBufferEnd, (void*)cb_OnLoopEnd,
    (void*)cb_OnVoiceError,
};
static void* g_cb_obj[1] = {(void*)g_cb_vtbl};

// ---- waveOutProc ----
static volatile int g_wom_done = 0;
static void GSTD wave_cb(u64 hwo, u32 msg, u64 inst, u64 p1, u64 p2) {
  (void)hwo; (void)inst; (void)p1; (void)p2;
  if (msg == 0x3BDu /*WOM_DONE*/) g_wom_done = 1;
}

// ---- dsound Enumerate callback ----
static volatile int g_enum_called = 0;
static int GSTD enum_cb(void* guid, const void* desc, const void* mod,
                        void* ctx) {
  (void)guid; (void)desc; (void)mod; (void)ctx;
  g_enum_called = 1;
  return 1;
}
__attribute__((dllimport)) u32 GSTD DirectSoundEnumerateA(void* cb, void* ctx);

u32 GSTD wine_audio_boot(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // ===== DirectSound =====
  void* ds = 0;
  if (DirectSoundCreate8(0, &ds, 0) == 0 && ds) {
    // SetCooperativeLevel(ds, NULL, DSSCL_NORMAL=1) — not gated.
    ((i32 GSTD (*)(void*, void*, u32))vmethod(ds, 6))(ds, 0, 1);
    // DSBUFFERDESC (24 bytes): dwSize, dwFlags, dwBufferBytes, dwReserved,
    // lpwfxFormat. Flags CTRL-VOLUME|CTRL-PAN so GetVolume/GetPan work.
    u8 wave[18] = {0};
    u16* w = (u16*)wave;
    w[0] = 1; w[1] = 2;
    u32* dw = (u32*)(wave + 4);
    dw[0] = 48000; dw[1] = 192000;
    u16* tw = (u16*)(wave + 12);
    tw[0] = 4; tw[1] = 16;
    u8 desc[24] = {0};
    *(u32*)(desc + 0) = 20;
    *(u32*)(desc + 4) = 0x80u | 0x40u;
    *(u32*)(desc + 8) = 192000;  // 1s stereo 16-bit 48k
    *(void**)(desc + 16) = wave;
    void* buf = 0;
    if (((i32 GSTD (*)(void*, const void*, void**, void*))vmethod(ds, 3))(
            ds, desc, &buf, 0) == 0 && buf) {
      // volume/pan round-trip
      i32 vol = 0, pan = 0;
      ((i32 GSTD (*)(void*, i32))vmethod(buf, 15))(buf, -1000);
      ((i32 GSTD (*)(void*, i32))vmethod(buf, 16))(buf, 2000);
      ((i32 GSTD (*)(void*, i32*))vmethod(buf, 6))(buf, &vol);
      ((i32 GSTD (*)(void*, i32*))vmethod(buf, 7))(buf, &pan);
      if (vol == -1000 && pan == 2000) bits |= 0x0002u;
      // Lock wrap-around: lock the last 1000 bytes + 1000 more (wraps).
      void* p1 = 0; u32 b1 = 0; void* p2 = 0; u32 b2 = 0;
      if (((i32 GSTD (*)(void*, u32, u32, void**, u32*, void**, u32*,
                         u32))vmethod(buf, 11))(
              buf, 191000, 2000, &p1, &b1, &p2, &b2, 0) == 0 && p1 &&
          b1 == 1000 && p2 && b2 == 1000)
        bits |= 0x0004u;
      ((i32 GSTD (*)(void*, void*, u32, void*, u32))vmethod(buf, 19))(
          buf, p1, b1, p2, b2);
      // Play, then the position must advance (old code: always 0/0).
      ((i32 GSTD (*)(void*, u32, u32, u32))vmethod(buf, 12))(buf, 0, 0, 0);
      spin_ms(120);
      u32 play_pos = 0, write_pos = 0;
      ((i32 GSTD (*)(void*, u32*, u32*))vmethod(buf, 4))(buf, &play_pos,
                                                          &write_pos);
      if (play_pos > 0 && write_pos >= play_pos) bits |= 0x0001u;
      ((i32 GSTD (*)(void*, u32, u32))vmethod(buf, 18))(buf, 0, 0);
    }
    // 3D listener QI + position round-trip.
    static const u8 k_iid_3dl[16] = {0x84, 0xFA, 0x9A, 0x27, 0x81, 0x49,
                                     0xCE, 0x11, 0xA5, 0x21, 0x00, 0x20,
                                     0xAF, 0x0B, 0xE5, 0x60};
    void* listener = 0;
    if (((i32 GSTD (*)(void*, const void*, void**))vmethod(ds, 0))(
            ds, k_iid_3dl, &listener) == 0 && listener) {
      float pos[3] = {3.0f, 0.0f, 0.0f};
      float got[3] = {0, 0, 0};
      ((i32 GSTD (*)(void*, const float*, u32))vmethod(listener, 14))(
          listener, pos, 0);
      ((i32 GSTD (*)(void*, float*))vmethod(listener, 7))(listener, got);
      if (got[0] == 3.0f && got[1] == 0.0f && got[2] == 0.0f) bits |= 0x0008u;
    }
    // EnumerateA must actually call the callback (old code never did).
    g_enum_called = 0;
    DirectSoundEnumerateA((void*)enum_cb, 0);
    if (g_enum_called) bits |= 0x40000u;
  }

  // ===== XAudio2 =====
  void* engine = 0;
  if (XAudio2Create(&engine, 0, 1) == 0 && engine) {
    ((i32 GSTD (*)(void*))vmethod(engine, 8))(engine);  // StartEngine
    void* master = 0;
    ((i32 GSTD (*)(void*, void**, u32, u32, u32, const u16*, const void*,
                   u8, u8))vmethod(engine, 7))(engine, &master, 2, 48000, 0,
                                               0, 0, 0, 0);
    // Source voice, PCM stereo 48k 16-bit, with the guest callback.
    u8 wave[18] = {0};
    u16* w = (u16*)wave;
    w[0] = 1; w[1] = 2;
    u32* dw = (u32*)(wave + 4);
    dw[0] = 48000; dw[1] = 192000;
    u16* tw = (u16*)(wave + 12);
    tw[0] = 4; tw[1] = 16;
    void* voice = 0;
    if (((i32 GSTD (*)(void*, void**, const void*, u32, float, void*,
                       const void*, u32))vmethod(engine, 5))(
            engine, &voice, wave, 0, 2.0f, g_cb_obj, 0, 0) == 0 && voice) {
      // Voice details + channel mask + freq ratio round-trip.
      u32 det[4] = {0, 0, 0, 0};
      u32 mask = 0;
      float ratio = 0;
      ((void GSTD (*)(void*, void*))vmethod(voice, 0))(voice, det);
      ((i32 GSTD (*)(void*, u32*))vmethod(master, 19))(master, &mask);
      ((i32 GSTD (*)(void*, float, u32))vmethod(voice, 26))(voice, 2.0f, 0);
      ((void GSTD (*)(void*, float*))vmethod(voice, 27))(voice, &ratio);
      if (det[2] == 2 && det[3] == 48000 && mask == 0x3 && ratio == 2.0f)
        bits |= 0x0040u;
      // Start, submit a 0.1s buffer with END_OF_STREAM, let it play out.
      ((i32 GSTD (*)(void*, u32, u32))vmethod(voice, 19))(voice, 0, 0);
      static u16 pcm[9600] = {0};
      for (int i = 0; i < 9600; ++i) pcm[i] = (u16)(i & 0x7FFF);
      struct { u32 flags; u32 audio_bytes; const void* data;
               u32 play_begin, play_length, loop_begin, loop_length, loop_count;
               void* context; } xb;
      xb.flags = 0x40; xb.audio_bytes = sizeof(pcm); xb.data = pcm;
      xb.play_begin = 0; xb.play_length = 0;
      xb.loop_begin = 0; xb.loop_length = 0; xb.loop_count = 0;
      xb.context = (void*)(u64)0xC0FFEE;
      g_on_buffer_end = 0; g_on_stream_end = 0;
      ((i32 GSTD (*)(void*, const void*, const void*))vmethod(voice, 21))(
          voice, &xb, 0);
      spin_ms(400);
      struct { void* ctx; u32 queued; u32 pad; u64 played; } state;
      ((void GSTD (*)(void*, void*, u32))vmethod(voice, 25))(voice, &state, 0);
      // 0.1s at 48k = 4800 frames; the decay must have drained the queue.
      if (state.queued == 0 && state.played >= 4800) bits |= 0x0010u;
      if (g_on_buffer_end && g_on_stream_end) bits |= 0x0020u;
    }
    // PlayBegin slice: a 22050 Hz mono voice, 100 frames, PlayBegin=10.
    u8 wave2[18] = {0};
    u16* w2 = (u16*)wave2;
    w2[0] = 1; w2[1] = 1;
    u32* d2 = (u32*)(wave2 + 4);
    d2[0] = 22050; d2[1] = 44100;
    u16* t2 = (u16*)(wave2 + 12);
    t2[0] = 2; t2[1] = 16;
    void* voice2 = 0;
    if (((i32 GSTD (*)(void*, void**, const void*, u32, float, void*,
                       const void*, u32))vmethod(engine, 5))(
            engine, &voice2, wave2, 0, 2.0f, 0, 0, 0) == 0 && voice2) {
      ((i32 GSTD (*)(void*, u32, u32))vmethod(voice2, 19))(voice2, 0, 0);
      static u16 pcm2[100] = {0};
      for (int i = 0; i < 100; ++i) pcm2[i] = (u16)(1000 + i);
      struct { u32 flags; u32 audio_bytes; const void* data;
               u32 play_begin, play_length, loop_begin, loop_length, loop_count;
               void* context; } xb2;
      xb2.flags = 0x40; xb2.audio_bytes = sizeof(pcm2); xb2.data = pcm2;
      xb2.play_begin = 10; xb2.play_length = 0;
      xb2.loop_begin = 0; xb2.loop_length = 0; xb2.loop_count = 0;
      xb2.context = 0;
      if (((i32 GSTD (*)(void*, const void*, const void*))vmethod(voice2, 21))(
              voice2, &xb2, 0) == 0)
        bits |= 0x80000u;  // the host checks the sink got 90 frames
    }
    // X3DAudio Doppler: emitter flying at the listener at 50 m/s.
    u8 inst[20] = {0};
    if (X3DAudioInitialize(0x3, 343.0f, inst) == 0) {
      // X3DAUDIO_LISTENER (56): front, top, pos, vel, cone.
      float listener[14] = {0};
      listener[0] = 0; listener[1] = 0; listener[2] = 1;  // front +Z
      listener[3] = 0; listener[4] = 1; listener[5] = 0;  // top +Y
      // pos (0,0,0), vel (0,0,0), cone NULL.
      // X3DAUDIO_EMITTER (128): cone@0, front@8, top@20, pos@32, vel@44,
      // inner_radius@56, inner_angle@60, channel_count@64,
      // channel_radius@68, azimuths@72, vol@80, lfe@88, lpf_direct@96,
      // lpf_reverb@104, reverb@112, dist_scaler@120, doppler_scaler@124.
      u8 emitter[128] = {0};
      float* ef = (float*)(emitter + 8);
      ef[0] = 0; ef[1] = 0; ef[2] = 1;   // front
      ef[3] = 0; ef[4] = 1; ef[5] = 0;   // top
      ef[6] = 10; ef[7] = 0; ef[8] = 0;  // pos (10,0,0)
      ef[9] = -50; ef[10] = 0; ef[11] = 0;  // vel toward the listener
      *(u32*)(emitter + 64) = 1;  // channel_count
      *(float*)(emitter + 120) = 1.0f;  // curve_dist_scaler
      *(float*)(emitter + 124) = 1.0f;  // doppler_scaler
      float coeffs[4] = {0, 0, 0, 0};
      u8 dsp[56] = {0};
      *(void**)dsp = coeffs;
      *(u32*)(dsp + 16) = 1;  // src channels
      *(u32*)(dsp + 20) = 2;  // dst channels
      X3DAudioCalculate(inst, listener, emitter, 0, dsp);
      const float doppler = *(float*)(dsp + 36);
      if (doppler > 1.1f) bits |= 0x0080u;
    }
  }

  // ===== WASAPI =====
  static const u8 k_clsid_enum[16] = {0x95, 0x03, 0xDE, 0xBC, 0x2F, 0xE5,
                                      0x7C, 0x46, 0x8E, 0x3D, 0xC4, 0x57,
                                      0x92, 0x91, 0x69, 0x2E};
  static const u8 k_iid_enum[16] = {0xD2, 0x64, 0x56, 0xA9, 0x14, 0x96,
                                    0x35, 0x4F, 0xA7, 0x46, 0xDE, 0x8D,
                                    0xB6, 0x36, 0x17, 0xE6};
  static const u8 k_iid_client[16] = {0x4C, 0xAD, 0xB9, 0x1C, 0xFA, 0xDB,
                                      0x32, 0x4C, 0xB1, 0x78, 0xC2, 0xF5,
                                      0x68, 0xA7, 0x03, 0xB2};
  static const u8 k_iid_render[16] = {0xFC, 0xAC, 0x94, 0xF2, 0x46, 0x31,
                                      0x83, 0x44, 0xA7, 0xBF, 0xAD, 0xDC,
                                      0xA7, 0xC2, 0x60, 0xE2};
  static const u8 k_iid_clock[16] = {0x4F, 0x31, 0x63, 0xCD, 0xBA, 0x3F,
                                     0x1B, 0x4A, 0x81, 0x2C, 0xEF, 0x96,
                                     0x35, 0x87, 0x28, 0xE7};
  static const u8 k_iid_svol[16] = {0x87, 0x48, 0x01, 0x93, 0x2D, 0x24,
                                    0x68, 0x40, 0x8A, 0x15, 0xCF, 0x5E,
                                    0x93, 0xB9, 0x0F, 0xE3};
  static const u8 k_iid_epvol[16] = {0x82, 0x2C, 0xDF, 0x5C, 0x1E, 0x84,
                                     0x46, 0x45, 0x97, 0x22, 0x0C, 0xF7,
                                     0x40, 0x78, 0x22, 0x9A};
  void* enumerator = 0;
  if (CoCreateInstance(k_clsid_enum, 0, 0x17, k_iid_enum, &enumerator) == 0 &&
      enumerator) {
    void* dev = 0;
    if (((i32 GSTD (*)(void*, u32, u32, void**))vmethod(enumerator, 4))(
            enumerator, 0, 0, &dev) == 0 && dev) {
      void* client = 0;
      if (((i32 GSTD (*)(void*, const void*, u32, void*, void**))vmethod(
               dev, 3))(dev, k_iid_client, 0, 0, &client) == 0 && client) {
        // 24-bit PCM format: shared mode must answer S_FALSE + mix format.
        u8 fmt24[18] = {0};
        u16* f24 = (u16*)fmt24;
        f24[0] = 1; f24[1] = 2;
        u32* d24 = (u32*)(fmt24 + 4);
        d24[0] = 44100; d24[1] = 264600;
        u16* t24 = (u16*)(fmt24 + 12);
        t24[0] = 6; t24[1] = 24;
        void* closest = 0;
        const i32 sup =
            ((i32 GSTD (*)(void*, u32, const void*, void**))vmethod(client, 7))(
                client, 0, fmt24, &closest);
        if (sup == 1 && closest) bits |= 0x0100u;
        // Initialize with the 24-bit format, submit loud samples.
        if (((i32 GSTD (*)(void*, u32, u32, i64, i64, const void*,
                           const void*))vmethod(client, 3))(
                client, 0, 0, 1000000, 0, fmt24, 0) == 0) {
          void* render = 0;
          if (((i32 GSTD (*)(void*, const void*, void**))vmethod(client, 14))(
                  client, k_iid_render, &render) == 0 && render) {
            u8* data = 0;
            if (((i32 GSTD (*)(void*, u32, u8**))vmethod(render, 3))(
                    render, 480, &data) == 0 && data) {
              for (int i = 0; i < 480 * 2; ++i) {
                data[i * 3 + 0] = 0xFF;
                data[i * 3 + 1] = 0xFF;
                data[i * 3 + 2] = 0x7F;  // 24-bit max positive
              }
              ((i32 GSTD (*)(void*, u32, u32))vmethod(render, 4))(render, 480, 0);
              bits |= 0x100000u;  // host checks the sink heard it (non-zero)
            }
          }
          void* clock = 0;
          if (((i32 GSTD (*)(void*, const void*, void**))vmethod(client, 14))(
                  client, k_iid_clock, &clock) == 0 && clock) {
            u64 pos = 0, qpc = 0;
            ((i32 GSTD (*)(void*, u64*, u64*))vmethod(clock, 4))(clock, &pos,
                                                                  &qpc);
            if (qpc != 0) bits |= 0x0200u;
          }
          void* svol = 0;
          if (((i32 GSTD (*)(void*, const void*, void**))vmethod(client, 14))(
                  client, k_iid_svol, &svol) == 0 && svol) {
            float got = 0;
            ((i32 GSTD (*)(void*, u32, float))vmethod(svol, 4))(svol, 0, 0.5f);
            ((i32 GSTD (*)(void*, u32, float*))vmethod(svol, 5))(svol, 0, &got);
            if (got == 0.5f) bits |= 0x0400u;
          }
          // Unknown IID via GetService must fail visibly.
          static const u8 k_iid_bogus[16] = {0x01, 0x02, 0x03, 0x04, 0x05,
                                             0x06, 0x07, 0x08, 0x09, 0x0A,
                                             0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
                                             0x10};
          void* bogus = (void*)(u64)0xDEAD;
          const i32 brc =
              ((i32 GSTD (*)(void*, const void*, void**))vmethod(client, 14))(
                  client, k_iid_bogus, &bogus);
          if (brc != 0 && bogus == 0) bits |= 0x20000u;
        }
      }
      // Endpoint volume via Activate.
      void* epvol = 0;
      if (((i32 GSTD (*)(void*, const void*, u32, void*, void**))vmethod(
               dev, 3))(dev, k_iid_epvol, 0, 0, &epvol) == 0 && epvol) {
        float got = 0;
        ((i32 GSTD (*)(void*, float, const void*))vmethod(epvol, 7))(
            epvol, 0.5f, 0);
        ((i32 GSTD (*)(void*, float*))vmethod(epvol, 9))(epvol, &got);
        if (got == 0.5f) bits |= 0x0800u;
      }
    }
  }

  // ===== winmm =====
  // waveOut float + WOM_DONE.
  {
    u8 wavef[18] = {0};
    u16* wf = (u16*)wavef;
    wf[0] = 3; wf[1] = 2;
    u32* df = (u32*)(wavef + 4);
    df[0] = 48000; df[1] = 384000;
    u16* tf = (u16*)(wavef + 12);
    tf[0] = 8; tf[1] = 32;
    u64 hwo = 0;
    if (waveOutOpen(&hwo, 0, (u64)(u64)wavef, (u64)(u64)wave_cb, 0x1234,
                    0x00030000u) == 0 && hwo) {
      // WAVEHDR (48 bytes, 64-bit): lpData@0, dwBufferLength@8,
      // dwBytesRecorded@12, dwUser@16, dwFlags@24, dwLoops@28, ...
      static float fpcm[480] = {0};
      for (int i = 0; i < 480; ++i) fpcm[i] = 0.5f;
      u8 hdr[48] = {0};
      *(void**)hdr = fpcm;
      *(u32*)(hdr + 8) = sizeof(fpcm);
      if (waveOutPrepareHeader(hwo, hdr, 48) == 0) {
        g_wom_done = 0;
        if (waveOutWrite(hwo, hdr, 48) == 0 && g_wom_done) bits |= 0x1000u;
      }
      waveOutClose(hwo);
    }
  }
  // PlaySound SND_MEMORY with an embedded WAV (11025 Hz mono 16-bit).
  {
    static const u8 wav[] = {
        'R','I','F','F', 52,0,0,0, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 1,0, 0x11,0x2B,0,0, 0x22,0x56,0,0,
        2,0, 16,0,
        'd','a','t','a', 16,0,0,0,
        0,0x40, 0,0x40, 0,0x40, 0,0x40, 0,0x40, 0,0x40, 0,0x40, 0,0x40,
    };
    if (PlaySoundW((const u16*)wav, 0, 0x4u /*SND_MEMORY*/) == 1)
      bits |= 0x2000u;  // host checks the sink got the 11025 Hz bytes
  }
  // MCI waveaudio: missing file -> 275; open new -> 0; status length -> "0".
  {
    u16 ret[32];
    const u16 cmd1[] = {'o','p','e','n',' ','n','o','p','e','.','w','a','v',
                        ' ','t','y','p','e',' ','w','a','v','e','a','u','d',
                        'i','o', 0};
    const u16 cmd2[] = {'o','p','e','n',' ','n','e','w',' ','t','y','p','e',
                        ' ','w','a','v','e','a','u','d','i','o',' ','a','l',
                        'i','a','s',' ','t','e','s','t','w','a','v', 0};
    const u16 cmd3[] = {'s','t','a','t','u','s',' ','t','e','s','t','w','a','v',
                        ' ','l','e','n','g','t','h', 0};
    const u16 cmd4[] = {'c','l','o','s','e',' ','t','e','s','t','w','a','v', 0};
    u32 ok = 1;
    if (mciSendStringW(cmd1, ret, 32, 0) != 275) ok = 0;
    if (mciSendStringW(cmd2, ret, 32, 0) != 0) ok = 0;
    ret[0] = 0;
    if (mciSendStringW(cmd3, ret, 32, 0) != 0) ok = 0;
    if (!(ret[0] == '0' && ret[1] == 0)) ok = 0;
    if (mciSendStringW(cmd4, ret, 32, 0) != 0) ok = 0;
    if (ok) bits |= 0x4000u;
  }
  // waveIn device count: no capture hook is installed in the test binary.
  if (waveInGetNumDevs() == 0) bits |= 0x10000u;
  // timeGetTime is monotonic (non-decreasing across a spin).
  {
    const u32 t0 = timeGetTime();
    spin_ms(5);
    const u32 t1 = timeGetTime();
    if (t1 >= t0) bits |= 0x200000u;
  }

  // ===== msacm32 =====
  {
    u8 src[18] = {0}, dst[18] = {0};
    u16* s = (u16*)src;
    s[0] = 1; s[1] = 2;
    u32* ds = (u32*)(src + 4);
    ds[0] = 44100; ds[1] = 176400;
    u16* ts = (u16*)(src + 12);
    ts[0] = 4; ts[1] = 16;
    for (int i = 0; i < 18; ++i) dst[i] = src[i];
    void* stream = 0;
    if (acmStreamOpen(&stream, 0, src, dst, 0, 0, 0, 0) == 0 && stream) {
      static u16 in_pcm[1024] = {0};
      static u16 out_pcm[1024] = {0};
      for (int i = 0; i < 1024; ++i) in_pcm[i] = (u16)(i & 0x7FFF);
      u8 hdr[144] = {0};
      *(u32*)hdr = 144;
      *(void**)(hdr + 16) = in_pcm;
      *(u32*)(hdr + 24) = sizeof(in_pcm);
      *(void**)(hdr + 40) = out_pcm;
      *(u32*)(hdr + 48) = sizeof(out_pcm);
      if (acmStreamPrepareHeader(stream, hdr, 144) == 0) {
        const u32 st = *(u32*)(hdr + 4);
        // PREPARED set, DONE clear until Convert runs.
        if ((st & 0x00020000u) && !(st & 0x00010000u)) {
          if (acmStreamConvert(stream, hdr, 144) == 0) {
            const u32 st2 = *(u32*)(hdr + 4);
            if (st2 & 0x00010000u) bits |= 0x8000u;
          }
        }
        acmStreamUnprepareHeader(stream, hdr, 144);
      }
      acmStreamClose(stream, 0);
    }
  }

  return bits;
}
