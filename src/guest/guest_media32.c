// tiramisu/src/guest/guest_media32.c
// PE32 probe for the DirectDraw7, DirectSound8 and WinMM waveOut bridges.
typedef unsigned int u32;
typedef int i32;
typedef unsigned char u8;
typedef unsigned short u16;

#define GAPI __attribute__((dllimport))
#define GSTD __stdcall

GAPI u32 GSTD DirectDrawCreateEx(void* guid, void** out_dd, const void* iid,
                                 void* unk) __asm__("_DirectDrawCreateEx");
GAPI u32 GSTD DirectSoundCreate8(const void* guid, void** out_ds,
                                 void* unk) __asm__("_DirectSoundCreate8");
GAPI u32 GSTD timeGetTime(void) __asm__("_timeGetTime");
GAPI u32 GSTD waveOutGetNumDevs(void) __asm__("_waveOutGetNumDevs");
GAPI u32 GSTD waveOutGetDevCapsA(u32 dev, void* caps, u32 size)
    __asm__("_waveOutGetDevCapsA");
GAPI u32 GSTD waveOutOpen(u32* out, u32 dev, void* fmt, u32 cb, u32 inst,
                          u32 flags) __asm__("_waveOutOpen");
GAPI u32 GSTD waveOutPrepareHeader(u32 hwo, void* hdr, u32 cb)
    __asm__("_waveOutPrepareHeader");
GAPI u32 GSTD waveOutUnprepareHeader(u32 hwo, void* hdr, u32 cb)
    __asm__("_waveOutUnprepareHeader");
GAPI u32 GSTD waveOutWrite(u32 hwo, void* hdr, u32 cb)
    __asm__("_waveOutWrite");
GAPI u32 GSTD waveOutGetPosition(u32 hwo, void* time, u32 size)
    __asm__("_waveOutGetPosition");
GAPI u32 GSTD waveOutReset(u32 hwo) __asm__("_waveOutReset");
GAPI u32 GSTD waveOutClose(u32 hwo) __asm__("_waveOutClose");

static int _fltused = 1;

static void* vmethod(void* obj, u32 slot) {
  void** vtbl = *(void***)obj;
  return vtbl[slot];
}

static const u8 iid_dd7[16] = {0xC0,0x5E,0xE6,0x15,0x9C,0x3B,0xD2,0x11,
                               0xB9,0x2F,0x00,0x60,0x97,0x97,0xEA,0x5B};
static const u8 iid_surf7[16] = {0x80,0x5A,0x67,0x06,0x9B,0x3B,0xD2,0x11,
                                 0xB9,0x2F,0x00,0x60,0x97,0x97,0xEA,0x5B};
static const u8 iid_iunknown[16] = {0,0,0,0,0,0,0,0,0xC0,0,0,0,0,0,0,0x46};

typedef struct {
  u32 dwSize, dwFlags, dwHeight, dwWidth, lPitch, dwBackBufferCount;
  u32 dwRefreshRate, dwAlphaBitDepth, dwReserved, lpSurface;
  u32 ckDestOverlay[2], ckDestBlt[2], ckSrcOverlay[2], ckSrcBlt[2];
  u32 pf[8];
  u32 caps[4];
  u32 textureStage;
} DESC2;

typedef char desc2_size_check[(sizeof(DESC2) == 124) ? 1 : -1];

static void make_desc(DESC2* d, u32 w, u32 h, u32 caps) {
  u8* p = (u8*)d;
  for (u32 i = 0; i < sizeof(*d); ++i) p[i] = 0;
  d->dwSize = sizeof(*d);
  d->dwFlags = 0x00001007u;
  d->dwHeight = h;
  d->dwWidth = w;
  d->pf[0] = 32;
  d->pf[1] = 0x40;
  d->pf[3] = 32;
  d->pf[4] = 0x00FF0000u;
  d->pf[5] = 0x0000FF00u;
  d->pf[6] = 0x000000FFu;
  d->caps[0] = caps;
}

static volatile u32 g_wave_cb_count;
static volatile u32 g_wave_cb_msg;

static u32 GSTD wave_proc(u32 hwo, u32 msg, u32 inst, u32 p1, u32 p2) {
  (void)hwo; (void)inst; (void)p1; (void)p2;
  g_wave_cb_msg = msg;
  if (msg == 0x3BDu) ++g_wave_cb_count;
  return 0;
}

static u8 g_wfx[18];
static void make_wfx(u16 channels, u32 rate, u16 bits) {
  for (u32 i = 0; i < 18; ++i) g_wfx[i] = 0;
  *(u16*)(g_wfx + 0) = 1;
  *(u16*)(g_wfx + 2) = channels;
  *(u32*)(g_wfx + 4) = rate;
  *(u32*)(g_wfx + 8) = rate * channels * (bits / 8);
  *(u16*)(g_wfx + 12) = (u16)(channels * (bits / 8));
  *(u16*)(g_wfx + 14) = bits;
}

typedef struct {
  u32 lpData, dwBufferLength, dwBytesRecorded, dwUser;
  u32 dwFlags, dwLoops, lpNext, reserved;
} WAVEHDR32;

static u8 g_wave_pcm[2400];

u32 guest_media32_main(u32 a, u32 b, u32 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  void* dd = 0;
  if (DirectDrawCreateEx(0, &dd, iid_dd7, 0) == 0 && dd) bits |= 0x1u;
  if (dd) {
    if (((u32 GSTD (*)(void*, void*, u32))vmethod(dd, 20))(dd, 0, 0x8) == 0 &&
        ((u32 GSTD (*)(void*, u32, u32, u32, u32, u32))vmethod(dd, 21))(
            dd, 32, 32, 32, 0, 0) == 0)
      bits |= 0x2u;

    DESC2 desc;
    void* prim = 0;
    make_desc(&desc, 32, 32, 0x200u);
    if (((u32 GSTD (*)(void*, void*, void**, void*))vmethod(dd, 6))(
            dd, &desc, &prim, 0) == 0 && prim)
      bits |= 0x4u;

    void* off = 0;
    make_desc(&desc, 8, 8, 0x40u);
    if (((u32 GSTD (*)(void*, void*, void**, void*))vmethod(dd, 6))(
            dd, &desc, &off, 0) == 0 && off)
      bits |= 0x20u;

    if (prim) {
      void* qis = 0;
      if (((u32 GSTD (*)(void*, const void*, void**))vmethod(prim, 0))(
              prim, iid_iunknown, &qis) == 0 && qis == prim) {
        ((u32 GSTD (*)(void*))vmethod(qis, 2))(qis);
        bits |= 0x400u;
      }
      DESC2 lockd;
      make_desc(&lockd, 0, 0, 0);
      lockd.dwFlags = 0;
      lockd.lpSurface = 0;
      const u32 hr = ((u32 GSTD (*)(void*, void*, void*, u32, void*))
                      vmethod(prim, 25))(prim, 0, &lockd, 0, 0);
      u32 pix = lockd.lpSurface;
      if (hr == 0 && pix && lockd.lPitch >= 32u * 4u) {
        bits |= 0x8u;
        u8* base = (u8*)pix;
        for (u32 y = 0; y < 32; ++y) {
          for (u32 x = 0; x < 32; ++x) {
            u32 v = 0xFF000000u | ((x & 0xFF) << 16) |
                    ((y & 0xFF) << 8) | 0x40u;
            if (x == 0 && y == 0) v = 0xFF102030u;
            *(u32*)(base + y * lockd.lPitch + x * 4) = v;
          }
        }
        if (((u32 GSTD (*)(void*, void*))vmethod(prim, 32))(prim, 0) == 0)
          bits |= 0x10u;
      }
      if (off) {
        DESC2 od;
        make_desc(&od, 0, 0, 0);
        od.dwFlags = 0;
        u32 hr2 = ((u32 GSTD (*)(void*, void*, void*, u32, void*))
                   vmethod(off, 25))(off, 0, &od, 0, 0);
        if (hr2 == 0 && od.lpSurface && od.lPitch >= 8u * 4u) {
          u8* sb = (u8*)od.lpSurface;
          for (u32 y = 0; y < 8; ++y)
            for (u32 x = 0; x < 8; ++x)
              *(u32*)(sb + y * od.lPitch + x * 4) = 0xFF00FF00u;
          ((u32 GSTD (*)(void*, void*))vmethod(off, 32))(off, 0);
          if (((u32 GSTD (*)(void*, u32, u32, void*, void*, u32))
               vmethod(prim, 7))(prim, 4, 4, off, 0, 0) == 0)
            bits |= 0x40u;
          u8 fx[100];
          for (u32 i = 0; i < 100; ++i) fx[i] = 0;
          *(u32*)(fx + 0) = 100;
          *(u32*)(fx + 80) = 0xFF0000FFu;
          struct { i32 l, t, r, b; } dr = {0, 0, 2, 2};
          if (((u32 GSTD (*)(void*, void*, void*, void*, u32, void*))
               vmethod(prim, 5))(prim, &dr, 0, 0, 0x00000400u | 0x01000000u,
                                 fx) == 0)
            bits |= 0x80u;
          struct { i32 l, t, r, b; } sr = {0, 0, 8, 8};
          struct { i32 l, t, r, b; } dr2 = {8, 8, 16, 16};
          if (((u32 GSTD (*)(void*, void*, void*, void*, u32, void*))
               vmethod(prim, 5))(prim, &dr2, off, &sr, 0x01000000u, 0) == 0)
            bits |= 0x800u;
          if (((u32 GSTD (*)(void*, void*, u32))vmethod(prim, 11))(
                  prim, 0, 0) == 0)
            bits |= 0x100u;
        }
      }
      u32 fm[8];
      for (u32 i = 0; i < 8; ++i) fm[i] = 0;
      if (((u32 GSTD (*)(void*, void*))vmethod(prim, 21))(prim, fm) == 0 &&
          fm[3] == 32 && fm[4] == 0x00FF0000u)
        bits |= 0x200u;
      DESC2 gd;
      make_desc(&gd, 0, 0, 0);
      gd.dwFlags = 0;
      if (((u32 GSTD (*)(void*, void*))vmethod(prim, 22))(prim, &gd) == 0 &&
          gd.dwSize == 124 && gd.dwWidth == 32 && gd.dwHeight == 32)
        bits |= 0x1000u;
      ((u32 GSTD (*)(void*))vmethod(prim, 2))(prim);
    }
    if (off) ((u32 GSTD (*)(void*))vmethod(off, 2))(off);
    ((u32 GSTD (*)(void*))vmethod(dd, 2))(dd);
  }

  void* ds = 0;
  if (DirectSoundCreate8(0, &ds, 0) == 0 && ds) bits |= 0x2000u;
  if (ds) {
    u8 caps[32];
    for (u32 i = 0; i < 32; ++i) caps[i] = 0;
    *(u32*)(caps + 0) = 32;
    if (((u32 GSTD (*)(void*, void*))vmethod(ds, 4))(ds, caps) == 0 &&
        (*(u32*)(caps + 4) & 0x200u))
      bits |= 0x4000u;
    make_wfx(2, 44100, 16);
    u8 bd[36];
    for (u32 i = 0; i < 36; ++i) bd[i] = 0;
    *(u32*)(bd + 0) = 36;
    *(u32*)(bd + 4) = 0x00008000u;
    *(u32*)(bd + 8) = 4096;
    *(u32*)(bd + 16) = (u32)g_wfx;
    void* buf = 0;
    if (((u32 GSTD (*)(void*, const void*, void**, void*))vmethod(ds, 3))(
            ds, bd, &buf, 0) == 0 && buf)
      bits |= 0x8000u;
    if (buf) {
      void* p1 = 0;
      u32 b1 = 0;
      void* p2 = 0;
      u32 b2 = 0;
      const u32 hrl = ((u32 GSTD (*)(void*, u32, u32, void**, u32*, void**,
                                     u32*, u32))vmethod(buf, 11))(
          buf, 0, 0, &p1, &b1, &p2, &b2, 0);
      if (hrl == 0 && p1 && b1 >= 1024) {
        bits |= 0x10000u;
        u8* pcm = (u8*)p1;
        for (u32 i = 0; i < b1; ++i) pcm[i] = (u8)((i * 7u + 3u) & 0xFF);
        if (((u32 GSTD (*)(void*, void*, u32, void*, u32))vmethod(buf, 19))(
                buf, p1, b1, p2, b2) == 0)
          bits |= 0x20000u;
        if (((u32 GSTD (*)(void*, u32, u32, u32))vmethod(buf, 12))(
                buf, 0, 0, 0) == 0)
          bits |= 0x40000u;
        u32 st = 0;
        if (((u32 GSTD (*)(void*, u32*))vmethod(buf, 9))(buf, &st) == 0 &&
            (st & 1u))
          bits |= 0x80000u;
        const u32 t0 = timeGetTime();
        while ((timeGetTime() - t0) < 35u) {}
        u32 pp = 0, wp = 0;
        if (((u32 GSTD (*)(void*, u32*, u32*))vmethod(buf, 4))(buf, &pp, &wp) ==
                0 &&
            pp > 0 && pp <= 4096)
          bits |= 0x100000u;
        u8 gf[24];
        for (u32 i = 0; i < 24; ++i) gf[i] = 0;
        u32 gw = 0;
        if (((u32 GSTD (*)(void*, void*, u32, u32*))vmethod(buf, 5))(
                buf, gf, 18, &gw) == 0 &&
            gw == 18 && *(u16*)(gf + 0) == 1 && *(u16*)(gf + 2) == 2 &&
            *(u32*)(gf + 4) == 44100 && *(u16*)(gf + 14) == 16)
          bits |= 0x200000u;
        ((u32 GSTD (*)(void*))vmethod(buf, 18))(buf);
      }
      ((u32 GSTD (*)(void*))vmethod(buf, 2))(buf);
    }
    ((u32 GSTD (*)(void*))vmethod(ds, 2))(ds);
  }

  if (waveOutGetNumDevs() == 1) bits |= 0x400000u;
  u8 wcaps[52];
  for (u32 i = 0; i < 52; ++i) wcaps[i] = 0;
  if (waveOutGetDevCapsA(0, wcaps, 52) == 0 && *(u16*)(wcaps + 44) == 2)
    bits |= 0x800000u;
  make_wfx(2, 48000, 16);
  u32 hwo = 0;
  if (waveOutOpen(&hwo, 0xFFFFFFFFu, g_wfx, (u32)&wave_proc, 0x1234u,
                  0x00030000u) == 0 && hwo) {
    bits |= 0x1000000u;
    for (u32 i = 0; i < sizeof(g_wave_pcm); ++i)
      g_wave_pcm[i] = (u8)((i * 5u + 1u) & 0xFF);
    WAVEHDR32 hdr;
    hdr.lpData = (u32)g_wave_pcm;
    hdr.dwBufferLength = (u32)sizeof(g_wave_pcm);
    hdr.dwBytesRecorded = 0;
    hdr.dwUser = 0x55AAu;
    hdr.dwFlags = 0;
    hdr.dwLoops = 0;
    hdr.lpNext = 0;
    hdr.reserved = 0;
    if (waveOutPrepareHeader(hwo, &hdr, sizeof(hdr)) == 0 &&
        (hdr.dwFlags & 0x02u)) {
      bits |= 0x2000000u;
      const u32 wr = waveOutWrite(hwo, &hdr, sizeof(hdr));
      if (wr == 0 && (hdr.dwFlags & 0x01u) && g_wave_cb_count == 1 &&
          g_wave_cb_msg == 0x3BDu)
        bits |= 0x4000000u;
    }
    u8 mm[12];
    for (u32 i = 0; i < 12; ++i) mm[i] = 0;
    if (waveOutGetPosition(hwo, mm, 12) == 0 && *(u32*)(mm + 4) > 0)
      bits |= 0x8000000u;
    if (waveOutReset(hwo) == 0 &&
        waveOutUnprepareHeader(hwo, &hdr, sizeof(hdr)) == 0 &&
        (hdr.dwFlags & 0x02u) == 0) {
      bits |= 0x10000000u;
    }
    if (waveOutClose(hwo) == 0) bits |= 0x20000000u;
  }

  return bits;
}
