// tiramisu/src/guest/guest_audio.c
// The XAudio2 path a shipping game uses:
//   XAudio2Create -> StartEngine -> CreateMasteringVoice -> CreateSourceVoice
//   (PCM format) -> Start -> SubmitSourceBuffer -> GetState -> Stop.
// Returns a bitmask of what worked.
typedef unsigned int u32;
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned long long u64;
typedef long long i64;
typedef int i32;

// the MSVC linker requires this symbol whenever a floating-point value is used
int _fltused = 1;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

__attribute__((dllimport)) i32 GSTD XAudio2Create(void** out, u32 flags,
                                                  u32 processor);
__attribute__((dllimport)) void GSTD trt_audio_note_submit(u32 bytes);
__attribute__((dllimport)) void GSTD trt_audio_note_start(void);

// read slot N of a COM object's vtable
static void* vmethod(void* obj, u32 slot) {
  void** vtbl = *(void***)obj;
  return vtbl[slot];
}

u32 GSTD audio_boot(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // 1. create + start the engine
  void* engine = 0;
  if (XAudio2Create(&engine, 0, 1) == 0 && engine) bits |= 0x1u;
  if (((i32 GSTD (*)(void*))vmethod(engine, 8))(engine) == 0)  // StartEngine
    bits |= 0x2u;

  // 2. the mastering voice (defaults: 2ch 48kHz)
  void* master = 0;
  if (((i32 GSTD (*)(void*, void**, u32, u32, u32, const u16*, const void*,
                     u8, u8))vmethod(engine, 7))(engine, &master, 2, 48000, 0,
                                                 0, 0, 0, 0) == 0 &&
      master)
    bits |= 0x4u;

  // 3. a PCM source voice (WAVEFORMATEX: PCM 2ch 48000 16-bit)
  u16 fmt[3];
  u32 fmtd[2];
  fmt[0] = 1;      // WAVE_FORMAT_PCM
  fmt[1] = 2;      // channels
  fmtd[0] = 48000; // sample rate
  fmtd[1] = 48000 * 2 * 2;  // avg bytes/sec
  u16* rest = (u16*)(fmtd + 1);
  (void)rest;
  u8 wave[16];
  u16* w = (u16*)wave;
  w[0] = 1; w[1] = 2;
  u32* d = (u32*)(wave + 4);
  d[0] = 48000; d[1] = 192000;
  u16* tail = (u16*)(wave + 8);
  tail[0] = 4;     // block align
  tail[1] = 16;    // bits per sample

  void* voice = 0;
  if (((i32 GSTD (*)(void*, void**, const void*, u32, float, void*,
                     const void*, u32))vmethod(engine, 5))(
          engine, &voice, wave, 0, 1.0f, 0, 0, 0) == 0 &&
      voice)
    bits |= 0x8u;

  // 3b. a FLOAT source voice (WAVEFORMATEX: IEEE float 2ch 44100 32-bit),
  // an 8-bit mono voice, and an extensible-float voice: the Celeste
  // regression (bits/sample read from the wrong WAVEFORMATEX word).
  u8 wave_f[18];
  u16* wf = (u16*)wave_f;
  wf[0] = 3; wf[1] = 2;
  u32* df = (u32*)(wave_f + 4);
  df[0] = 44100; df[1] = 352800;
  u16* tf = (u16*)(wave_f + 12);
  tf[0] = 8; tf[1] = 32;
  void* voice_f = 0;
  if (((i32 GSTD (*)(void*, void**, const void*, u32, float, void*,
                     const void*, u32))vmethod(engine, 5))(
          engine, &voice_f, wave_f, 0, 1.0f, 0, 0, 0) == 0 && voice_f)
    bits |= 0x100u;

  u8 wave_8[18];
  u16* w8 = (u16*)wave_8;
  w8[0] = 1; w8[1] = 1;
  u32* d8 = (u32*)(wave_8 + 4);
  d8[0] = 22050; d8[1] = 22050;
  u16* t8 = (u16*)(wave_8 + 12);
  t8[0] = 1; t8[1] = 8;
  void* voice_8 = 0;
  if (((i32 GSTD (*)(void*, void**, const void*, u32, float, void*,
                     const void*, u32))vmethod(engine, 5))(
          engine, &voice_8, wave_8, 0, 1.0f, 0, 0, 0) == 0 && voice_8)
    bits |= 0x400u;

  u8 wave_x[40] = {0};
  u16* wx = (u16*)wave_x;
  wx[0] = 0xFFFE; wx[1] = 2;
  u32* dx = (u32*)(wave_x + 4);
  dx[0] = 48000; dx[1] = 384000;
  u16* tx = (u16*)(wave_x + 12);
  tx[0] = 8; tx[1] = 32; tx[2] = 22;  // block align, bits, cbSize
  u32* gx = (u32*)(wave_x + 20);
  gx[0] = 3;  // dwChannelMask
  u32* sx = (u32*)(wave_x + 24);
  sx[0] = 3;  // SubFormat GUID first DWORD: KSDATAFORMAT_SUBTYPE_IEEE_FLOAT
  u16* ex = (u16*)(wave_x + 30);
  ex[0] = 0x10;  // GUID tail
  void* voice_x = 0;
  if (((i32 GSTD (*)(void*, void**, const void*, u32, float, void*,
                     const void*, u32))vmethod(engine, 5))(
          engine, &voice_x, wave_x, 0, 1.0f, 0, 0, 0) == 0 && voice_x)
    bits |= 0x1000u;

  // Submit the extra voices first, so the PCM voice below submits LAST
  // and the legacy sink's last-seen values stay the PCM ones.
  if (voice_f) {
    ((i32 GSTD (*)(void*, u32, u32))vmethod(voice_f, 19))(voice_f, 0, 0);
    struct { u32 flags; u32 audio_bytes; const void* data;
             u32 play_begin, play_length, loop_begin, loop_length, loop_count;
             void* context; } buf_f;
    static const float flt[8] = {0.0f, 0.5f, -0.5f, 0.25f, -0.25f, 0.0f, 0.75f, -0.75f};
    buf_f.flags = 1; buf_f.audio_bytes = sizeof(flt); buf_f.data = flt;
    buf_f.play_begin = 0; buf_f.play_length = 0;
    buf_f.loop_begin = 0; buf_f.loop_length = 0; buf_f.loop_count = 0;
    buf_f.context = 0;
    if (((i32 GSTD (*)(void*, const void*, const void*))vmethod(voice_f, 21))(
            voice_f, &buf_f, 0) == 0)
      bits |= 0x200u;
  }
  if (voice_8) {
    ((i32 GSTD (*)(void*, u32, u32))vmethod(voice_8, 19))(voice_8, 0, 0);
    struct { u32 flags; u32 audio_bytes; const void* data;
             u32 play_begin, play_length, loop_begin, loop_length, loop_count;
             void* context; } buf_8;
    static const u8 u8pcm[8] = {128, 160, 96, 192, 64, 128, 224, 32};
    buf_8.flags = 1; buf_8.audio_bytes = sizeof(u8pcm); buf_8.data = u8pcm;
    buf_8.play_begin = 0; buf_8.play_length = 0;
    buf_8.loop_begin = 0; buf_8.loop_length = 0; buf_8.loop_count = 0;
    buf_8.context = 0;
    if (((i32 GSTD (*)(void*, const void*, const void*))vmethod(voice_8, 21))(
            voice_8, &buf_8, 0) == 0)
      bits |= 0x800u;
  }
  if (voice_x) {
    ((i32 GSTD (*)(void*, u32, u32))vmethod(voice_x, 19))(voice_x, 0, 0);
    struct { u32 flags; u32 audio_bytes; const void* data;
             u32 play_begin, play_length, loop_begin, loop_length, loop_count;
             void* context; } buf_x;
    static const float flt_x[8] = {0.0f, 0.25f, -0.25f, 0.5f, -0.5f, 0.0f, 0.75f, -0.75f};
    buf_x.flags = 1; buf_x.audio_bytes = sizeof(flt_x); buf_x.data = flt_x;
    buf_x.play_begin = 0; buf_x.play_length = 0;
    buf_x.loop_begin = 0; buf_x.loop_length = 0; buf_x.loop_count = 0;
    buf_x.context = 0;
    if (((i32 GSTD (*)(void*, const void*, const void*))vmethod(voice_x, 21))(
            voice_x, &buf_x, 0) == 0)
      bits |= 0x2000u;
  }

  // 4. start it and submit a PCM buffer
  if (voice) {
    ((i32 GSTD (*)(void*, u32, u32))vmethod(voice, 19))(voice, 0, 0); // Start
    trt_audio_note_start();

    // XAUDIO2_BUFFER
    struct { u32 flags; u32 audio_bytes; const void* data;
             u32 play_begin, play_length, loop_begin, loop_length, loop_count;
             void* context; } buf;
    static const u16 pcm[256] = {0};
    buf.flags = 1;  // END_OF_STREAM
    buf.audio_bytes = sizeof(pcm);
    buf.data = pcm;
    buf.play_begin = 0; buf.play_length = 0;
    buf.loop_begin = 0; buf.loop_length = 0; buf.loop_count = 0;
    buf.context = 0;
    if (((i32 GSTD (*)(void*, const void*, const void*))vmethod(voice, 21))(
            voice, &buf, 0) == 0)
      bits |= 0x10u;
    trt_audio_note_submit(buf.audio_bytes);

    // 5. GetState reflects the queue
    struct { void* ctx; u32 queued; u32 pad; u64 played; } state;
    ((void GSTD (*)(void*, void*, u32))vmethod(voice, 25))(voice, &state, 0);
    bits |= (state.queued == 1) ? 0x20u : 0u;

    // 6. flush empties the queue
    if (((i32 GSTD (*)(void*))vmethod(voice, 22))(voice) == 0) {  // Flush
      ((void GSTD (*)(void*, void*, u32))vmethod(voice, 25))(voice, &state, 0);
      bits |= (state.queued == 0) ? 0x40u : 0u;
    }

    // 7. stop
    if (((i32 GSTD (*)(void*, u32, u32))vmethod(voice, 20))(voice, 0, 0) == 0)
      bits |= 0x80u;
  }

  return bits;
}
