// tiramisu/src/guest/guest_d3dx9_surface.c
// Proves the D3DX9 surface/cube/volume/TX/helpers port (Wine
// dlls/d3dx9_36/texture.c + surface.c + volume.c + preshader.c +
// mesh.c) with real pixel checks through the IAT.  Returns a bitmask:
//   0x0001 FVF/declaration helpers, exact values
//   0x0002 LoadSurfaceFromMemory: rect, colour key, format conversion
//   0x0004 LoadSurfaceFromFileInMemory: BMP pixels + image info
//   0x0008 POINT and LINEAR scaling
//   0x0010 cube DDS in memory (host test verifies every face upload)
//   0x0020 volume DDS in memory, both slices
//   0x0040 FillTextureTX: preshader texels + a SetFloat constant
//   0x0080 FillCubeTextureTX + FillVolumeTextureTX
//   0x0100 ComputeNormalMap: flat and gradient height fields
//   0x0200 SHProjectCubeMap on a constant cube
//   0x0400 LoadVolumeFromMemory + LoadVolumeFromVolume boxes
//   0x0800 SaveVolumeToFileInMemory DDS round trip + PNG
//   0x1000 file round trips (surface BMP W/A, volume DDS A/W)
//   0x2000 cube/volume FromFile and FromFileEx forms
//   0x4000 invalid arguments fail, nothing crashes
//   0x8000 DXT1 DDS decoded into a surface
typedef unsigned int u32;
typedef int i32;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned long long u64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

typedef struct { u32 w, h, depth, mips, fmt, rtype, ifmt; } dx_image_info;
typedef struct { i32 l, t, r, b; } dx_rect;
typedef struct { u32 l, t, r, b, f, back; } dx_box;

__attribute__((dllimport)) void* GSTD Direct3DCreate9(u32 sdk);

__attribute__((dllimport)) u32 GSTD D3DXGetDeclLength(const void* decl);
__attribute__((dllimport)) u32 GSTD D3DXGetDeclVertexSize(const void* decl,
                                                           u32 stream);
__attribute__((dllimport)) u32 GSTD D3DXGetFVFVertexSize(u32 fvf);
__attribute__((dllimport)) i32 GSTD D3DXFVFFromDeclarator(const void* decl,
                                                           u32* fvf);
__attribute__((dllimport)) i32 GSTD D3DXComputeNormalMap(
    void* tex, void* src, const void* palette, u32 flags, u32 channel,
    float amplitude);
__attribute__((dllimport)) i32 GSTD D3DXCreateCubeTextureFromFileInMemory(
    void* dev, const void* data, u32 bytes, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateCubeTextureFromFileA(
    void* dev, const char* path, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateCubeTextureFromFileW(
    void* dev, const u16* path, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateCubeTextureFromFileExA(
    void* dev, const char* path, u32 size, u32 mips, u32 usage, u32 fmt,
    u32 pool, u32 filter, u32 mip_filter, u32 key, void* info, void* palette,
    void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateCubeTextureFromFileExW(
    void* dev, const u16* path, u32 size, u32 mips, u32 usage, u32 fmt,
    u32 pool, u32 filter, u32 mip_filter, u32 key, void* info, void* palette,
    void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateVolumeTextureFromFileInMemory(
    void* dev, const void* data, u32 bytes, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateVolumeTextureFromFileA(
    void* dev, const char* path, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateVolumeTextureFromFileW(
    void* dev, const u16* path, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateVolumeTextureFromFileExA(
    void* dev, const char* path, u32 w, u32 h, u32 d, u32 mips, u32 usage,
    u32 fmt, u32 pool, u32 filter, u32 mip_filter, u32 key, void* info,
    void* palette, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateVolumeTextureFromFileExW(
    void* dev, const u16* path, u32 w, u32 h, u32 d, u32 mips, u32 usage,
    u32 fmt, u32 pool, u32 filter, u32 mip_filter, u32 key, void* info,
    void* palette, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateTextureShader(const u32* fn,
                                                             void** out);
__attribute__((dllimport)) i32 GSTD D3DXFillTextureTX(void* tex, void* shader);
__attribute__((dllimport)) i32 GSTD D3DXFillCubeTextureTX(void* tex,
                                                           void* shader);
__attribute__((dllimport)) i32 GSTD D3DXFillVolumeTextureTX(void* tex,
                                                             void* shader);
__attribute__((dllimport)) i32 GSTD D3DXLoadSurfaceFromMemory(
    void* dst, const void* dst_pal, const void* dst_rect, const void* src,
    u32 src_fmt, u32 src_pitch, const void* src_pal, const void* src_rect,
    u32 filter, u32 key);
__attribute__((dllimport)) i32 GSTD D3DXLoadSurfaceFromFileInMemory(
    void* dst, const void* pal, const void* dst_rect, const void* data,
    u32 bytes, const void* src_rect, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadSurfaceFromFileA(
    void* dst, const void* pal, const void* dst_rect, const char* path,
    const void* src_rect, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadSurfaceFromFileW(
    void* dst, const void* pal, const void* dst_rect, const u16* path,
    const void* src_rect, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadSurfaceFromResourceA(
    void* dst, const void* pal, const void* dst_rect, void* module,
    const char* name, const void* src_rect, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadSurfaceFromResourceW(
    void* dst, const void* pal, const void* dst_rect, void* module,
    const u16* name, const void* src_rect, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadVolumeFromMemory(
    void* dst, const void* dst_pal, const void* dst_box, const void* src,
    u32 src_fmt, u32 row_pitch, u32 slice_pitch, const void* src_pal,
    const void* src_box, u32 filter, u32 key);
__attribute__((dllimport)) i32 GSTD D3DXLoadVolumeFromFileInMemory(
    void* dst, const void* pal, const void* dst_box, const void* data,
    u32 bytes, const void* src_box, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadVolumeFromFileA(
    void* dst, const void* pal, const void* dst_box, const char* path,
    const void* src_box, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadVolumeFromFileW(
    void* dst, const void* pal, const void* dst_box, const u16* path,
    const void* src_box, u32 filter, u32 key, void* info);
__attribute__((dllimport)) i32 GSTD D3DXLoadVolumeFromVolume(
    void* dst, const void* dst_pal, const void* dst_box, void* src,
    const void* src_pal, const void* src_box, u32 filter, u32 key);
__attribute__((dllimport)) i32 GSTD D3DXSaveSurfaceToFileA(
    const char* path, u32 format, void* surface, const void* palette,
    const void* rect);
__attribute__((dllimport)) i32 GSTD D3DXSaveSurfaceToFileW(
    const u16* path, u32 format, void* surface, const void* palette,
    const void* rect);
__attribute__((dllimport)) i32 GSTD D3DXSaveVolumeToFileA(
    const char* path, u32 format, void* volume, const void* palette,
    const void* box);
__attribute__((dllimport)) i32 GSTD D3DXSaveVolumeToFileW(
    const u16* path, u32 format, void* volume, const void* palette,
    const void* box);
__attribute__((dllimport)) i32 GSTD D3DXSaveVolumeToFileInMemory(
    void** buffer, u32 format, void* volume, const void* palette,
    const void* box);
__attribute__((dllimport)) i32 GSTD D3DXSHProjectCubeMap(u32 order, void* cube,
                                                          float* r, float* g,
                                                          float* b);

#define FMT_A8R8G8B8 21
#define FILTER_NONE 1
#define FILTER_POINT 2
#define FILTER_LINEAR 3
#define D3DX_DEFAULT 0xffffffffu

static void* vmethod(void* obj, u32 slot) { return (*(void***)obj)[slot]; }
static void zero(void* p, u32 n) {
  u8* b = (u8*)p;
  for (u32 i = 0; i < n; ++i) b[i] = 0;
}
static void widen(u16* out, const char* s) {
  u32 i = 0;
  while (s[i]) {
    out[i] = (u8)s[i];
    ++i;
  }
  out[i] = 0;
}
static int near_f(float v, float want, float eps) {
  const float d = v - want;
  return (d < 0 ? -d : d) <= eps;
}

// COM helpers (bridge_d3d9.cpp slots)
static void* make_surface(void* dev, u32 w, u32 h, u32 fmt) {
  void* s = 0;
  ((i32 GSTD (*)(void*, u32, u32, u32, u32, void**, void**))vmethod(dev, 36))(
      dev, w, h, fmt, 3, &s, 0);
  return s;
}
static void* make_texture(void* dev, u32 w, u32 h, u32 levels) {
  void* t = 0;
  ((i32 GSTD (*)(void*, u32, u32, u32, u32, u32, u32, void**))vmethod(dev, 23))(
      dev, w, h, levels, 0, FMT_A8R8G8B8, 1, &t);
  return t;
}
static void* make_cube(void* dev, u32 edge, u32 levels) {
  void* t = 0;
  ((i32 GSTD (*)(void*, u32, u32, u32, u32, u32, void**, void**))vmethod(
      dev, 25))(dev, edge, levels, 0, FMT_A8R8G8B8, 1, &t, 0);
  return t;
}
static void* make_volume_tex(void* dev, u32 w, u32 h, u32 d, u32 levels) {
  void* t = 0;
  ((i32 GSTD (*)(void*, u32, u32, u32, u32, u32, u32, u32, void**, void**))
       vmethod(dev, 24))(dev, w, h, d, levels, 0, FMT_A8R8G8B8, 1, &t, 0);
  return t;
}
static void* volume_level(void* tex) {
  void* v = 0;
  ((i32 GSTD (*)(void*, u32, void**))vmethod(tex, 18))(tex, 0, &v);
  return v;
}
// Read one BGRA texel from a locked surface into px[4]; 1 on success.
static int surface_px(void* s, u32 x, u32 y, u8* px) {
  u8 lr[16];
  zero(lr, 16);
  if (((i32 GSTD (*)(void*, void*, const void*, u32))vmethod(s, 13))(
          s, lr, 0, 0x10) != 0)
    return 0;
  const i32 pitch = *(i32*)lr;
  const u8* bits = (const u8*)*(u64*)(lr + 8);
  for (int i = 0; i < 4; ++i) px[i] = bits[y * pitch + x * 4 + i];
  ((i32 GSTD (*)(void*))vmethod(s, 14))(s);
  return 1;
}
static int texture_px(void* t, u32 x, u32 y, u8* px) {
  u8 lr[16];
  zero(lr, 16);
  if (((i32 GSTD (*)(void*, u32, void*, const void*, u32))vmethod(t, 19))(
          t, 0, lr, 0, 0x10) != 0)
    return 0;
  const i32 pitch = *(i32*)lr;
  const u8* bits = (const u8*)*(u64*)(lr + 8);
  for (int i = 0; i < 4; ++i) px[i] = bits[y * pitch + x * 4 + i];
  ((i32 GSTD (*)(void*, u32))vmethod(t, 20))(t, 0);
  return 1;
}
static int volume_px(void* v, u32 x, u32 y, u32 z, u8* px) {
  u8 lb[24];
  zero(lb, 24);
  if (((i32 GSTD (*)(void*, void*, const void*, u32))vmethod(v, 9))(
          v, lb, 0, 0x10) != 0)
    return 0;
  const i32 row = *(i32*)lb;
  const i32 slice = *(i32*)(lb + 4);
  const u8* bits = (const u8*)*(u64*)(lb + 8);
  for (int i = 0; i < 4; ++i)
    px[i] = bits[z * slice + y * row + x * 4 + i];
  ((i32 GSTD (*)(void*))vmethod(v, 10))(v);
  return 1;
}
static int px_is(const u8* px, u32 b, u32 g, u32 r, u32 a) {
  return px[0] == b && px[1] == g && px[2] == r && px[3] == a;
}

// Uncompressed A8R8G8B8 DDS header; pixels follow at +128.
static void dds_header(u8* d, u32 w, u32 h, u32 depth, u32 caps2) {
  zero(d, 128);
  d[0] = 'D'; d[1] = 'D'; d[2] = 'S'; d[3] = ' ';
  *(u32*)(d + 4) = 124;
  *(u32*)(d + 8) = 0x100f;
  *(u32*)(d + 12) = h;
  *(u32*)(d + 16) = w;
  *(u32*)(d + 20) = w * 4;
  *(u32*)(d + 24) = depth;
  *(u32*)(d + 28) = 1;
  *(u32*)(d + 76) = 32;
  *(u32*)(d + 80) = 0x41;
  *(u32*)(d + 88) = 32;
  *(u32*)(d + 92) = 0x00ff0000u;
  *(u32*)(d + 96) = 0x0000ff00u;
  *(u32*)(d + 100) = 0x000000ffu;
  *(u32*)(d + 104) = 0xff000000u;
  *(u32*)(d + 108) = 0x1000;
  *(u32*)(d + 112) = caps2;
}

static u8 g_cube_dds[128 + 6 * 4 * 4 * 4];
static u8 g_vol_dds[128 + 2 * 4 * 4 * 4];
static u8 g_dxt_dds[128 + 8];
static u8 g_bmp[54 + 4 * 4 * 4];

u32 GSTD guest_d3dx9_surface_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;
  u8 px[4], px2[4];

  // ---- 0x0001 helpers ----
  {
    // POSITION FLOAT3, NORMAL FLOAT3, COLOR0, TEXCOORD0 FLOAT2, END
    static const u8 decl[] = {
        0,0, 0,0, 2,0,0,0,   0,0, 12,0, 2,0,3,0,
        0,0, 24,0, 4,0,10,0, 0,0, 28,0, 1,0,5,0,
        0xff,0, 0,0, 17,0,0,0};
    u32 fvf = 0;
    if (D3DXGetDeclLength(decl) == 4 &&
        D3DXGetDeclVertexSize(decl, 0) == 36 &&
        D3DXGetDeclVertexSize(decl, 1) == 0 &&
        D3DXGetFVFVertexSize(0x152) == 36 &&          // XYZ|N|DIFFUSE|TEX1
        D3DXGetFVFVertexSize(0x144) == 28 &&          // XYZRHW|DIFFUSE|TEX1
        D3DXGetFVFVertexSize(0x002 | 0x200 | (3u << 16)) == 24 &&
        D3DXGetFVFVertexSize(0x00e | 0x1000) == 32 && // XYZB5|LASTBETA
        D3DXFVFFromDeclarator(decl, &fvf) == 0 && fvf == 0x152)
      bits |= 0x0001u;
  }

  void* d3d = Direct3DCreate9(32);
  void* dev = 0;
  if (d3d) {
    u32 pp[16];
    zero(pp, sizeof(pp));
    pp[0] = 1280; pp[1] = 720; pp[2] = 22; pp[10] = 1;
    ((i32 GSTD (*)(void*, u32, u32, void*, u32, void*, void**))vmethod(d3d, 16))(
        d3d, 0, 1, 0, 0, pp, &dev);
  }
  if (!dev) return bits;

  // ---- 0x0002 LoadSurfaceFromMemory ----
  {
    u8 src[4 * 4 * 4];
    zero(src, sizeof(src));
    for (u32 i = 0; i < 16; ++i) src[i * 4 + 3] = 0xff;
    src[0] = 0xff; src[2] = 0xff;              // (0,0) magenta, the key
    src[4 + 2] = 0xff;                         // (1,0) red
    src[(2 * 4 + 3) * 4 + 1] = 0x80;           // (3,2) green 128
    void* s = make_surface(dev, 4, 4, FMT_A8R8G8B8);
    const dx_rect rect = {0, 0, 4, 4};
    if (s && D3DXLoadSurfaceFromMemory(s, 0, 0, src, FMT_A8R8G8B8, 16, 0,
                                       &rect, FILTER_NONE, 0xffff00ffu) == 0 &&
        surface_px(s, 0, 0, px) && px_is(px, 0, 0, 0, 0) &&
        surface_px(s, 1, 0, px) && px_is(px, 0, 0, 255, 255) &&
        surface_px(s, 3, 2, px) && px_is(px, 0, 128, 0, 255)) {
      // R5G6B5 source into a sub-rect: format conversion + dst rect.
      u16 rgb565[4] = {0xf800, 0x07e0, 0x001f, 0xffff};
      const dx_rect sr = {0, 0, 2, 2};
      const dx_rect dr = {2, 2, 4, 4};
      if (D3DXLoadSurfaceFromMemory(s, 0, &dr, rgb565, 23, 4, 0, &sr,
                                    FILTER_NONE, 0) == 0 &&
          surface_px(s, 2, 2, px) && px_is(px, 0, 0, 255, 255) &&
          surface_px(s, 3, 3, px) && px_is(px, 255, 255, 255, 255))
        bits |= 0x0002u;
    }
  }

  // ---- 0x0004 BMP in memory ----
  {
    zero(g_bmp, sizeof(g_bmp));
    g_bmp[0] = 'B'; g_bmp[1] = 'M';
    *(u32*)(g_bmp + 2) = sizeof(g_bmp);
    *(u32*)(g_bmp + 10) = 54;
    *(u32*)(g_bmp + 14) = 40;
    *(i32*)(g_bmp + 18) = 4;
    *(i32*)(g_bmp + 22) = 4;  // bottom-up
    *(u16*)(g_bmp + 26) = 1;
    *(u16*)(g_bmp + 28) = 32;
    // File row 3 is image row 0: red at (0,0), blue at (3,0).
    u8* top = g_bmp + 54 + 3 * 16;
    top[2] = 0xff; top[3] = 0xff;
    top[12] = 0xff; top[15] = 0xff;
    void* s = make_surface(dev, 4, 4, FMT_A8R8G8B8);
    dx_image_info info;
    zero(&info, sizeof(info));
    if (s && D3DXLoadSurfaceFromFileInMemory(s, 0, 0, g_bmp, sizeof(g_bmp), 0,
                                             FILTER_NONE, 0, &info) == 0 &&
        info.w == 4 && info.h == 4 && info.fmt == FMT_A8R8G8B8 &&
        info.ifmt == 0 && info.rtype == 3 && surface_px(s, 0, 0, px) &&
        px_is(px, 0, 0, 255, 255) && surface_px(s, 3, 0, px) &&
        px_is(px, 255, 0, 0, 255))
      bits |= 0x0004u;
  }

  // ---- 0x0008 scaling ----
  {
    // 2x1 black|white -> 4x1: POINT gives BBWW, LINEAR a ramp.
    u8 src[8] = {0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff};
    const dx_rect sr = {0, 0, 2, 1};
    void* sp = make_surface(dev, 4, 1, FMT_A8R8G8B8);
    void* sl = make_surface(dev, 4, 1, FMT_A8R8G8B8);
    if (sp && sl &&
        D3DXLoadSurfaceFromMemory(sp, 0, 0, src, FMT_A8R8G8B8, 8, 0, &sr,
                                  FILTER_POINT, 0) == 0 &&
        D3DXLoadSurfaceFromMemory(sl, 0, 0, src, FMT_A8R8G8B8, 8, 0, &sr,
                                  FILTER_LINEAR, 0) == 0 &&
        surface_px(sp, 1, 0, px) && px[2] == 0 && surface_px(sp, 2, 0, px) &&
        px[2] == 255 && surface_px(sl, 1, 0, px) && px[2] > 20 &&
        px[2] < 120 && surface_px(sl, 2, 0, px2) && px2[2] > px[2] &&
        px2[2] < 240)
      bits |= 0x0008u;
  }

  // ---- 0x0010 cube DDS ----
  void* cube = 0;
  {
    dds_header(g_cube_dds, 4, 4, 0, 0x200 | 0xfc00);
    for (u32 f = 0; f < 6; ++f)
      for (u32 i = 0; i < 16; ++i) {
        u8* p = g_cube_dds + 128 + (f * 16 + i) * 4;
        p[0] = (u8)(f * 30);
        p[1] = (u8)(200 - f * 30);
        p[2] = (u8)(10 + f * 40);
        p[3] = 0xff;
      }
    u32 desc[8];
    zero(desc, sizeof(desc));
    if (D3DXCreateCubeTextureFromFileInMemory(dev, g_cube_dds,
                                              sizeof(g_cube_dds), &cube) == 0 &&
        cube &&
        ((i32 GSTD (*)(void*, u32, void*))vmethod(cube, 17))(cube, 0, desc) ==
            0 &&
        desc[0] == FMT_A8R8G8B8 && desc[6] == 4 && desc[7] == 4 &&
        ((u32 GSTD (*)(void*))vmethod(cube, 13))(cube) == 3)
      bits |= 0x0010u;  // host test checks the six face uploads
  }

  // ---- 0x0020 volume DDS ----
  void* vol_tex = 0;
  {
    dds_header(g_vol_dds, 4, 4, 2, 0x200000);
    for (u32 i = 0; i < 16; ++i) {
      u8* p0 = g_vol_dds + 128 + i * 4;
      u8* p1 = g_vol_dds + 128 + 64 + i * 4;
      p0[2] = 0xff; p0[3] = 0xff;  // slice 0 red
      p1[1] = 0xff; p1[3] = 0xff;  // slice 1 green
    }
    if (D3DXCreateVolumeTextureFromFileInMemory(
            dev, g_vol_dds, sizeof(g_vol_dds), &vol_tex) == 0 &&
        vol_tex) {
      void* v = volume_level(vol_tex);
      u32 desc[7];
      zero(desc, sizeof(desc));
      if (v && ((i32 GSTD (*)(void*, void*))vmethod(v, 8))(v, desc) == 0 &&
          desc[4] == 4 && desc[5] == 4 && desc[6] == 2 &&
          volume_px(v, 0, 0, 0, px) && px_is(px, 0, 0, 255, 255) &&
          volume_px(v, 3, 3, 1, px) && px_is(px, 0, 255, 0, 255))
        bits |= 0x0020u;
    }
  }

  // ---- 0x0040/0x0080 texture shaders ----
  // TX_1 preshader: out = (coord.x, coord.y, k, 1), k a CTAB float
  // constant defaulting to 0.25.  CLIT doubles, FXLC instructions
  // (mov), CTAB, END -- the real preshader encoding (Wine preshader.c).
  void* shader = 0;
  {
    u32 code[64];
    u32 n = 0;
    zero(code, sizeof(code));
    code[n++] = 0x54580100u;                       // TX_1
    code[n++] = (10u << 16) | 0xfffeu;             // comment, 10 dwords
    code[n++] = 0x54494c43u;                       // CLIT
    code[n++] = 4;                                 // 4 doubles
    code[n++] = 0; code[n++] = 0x3ff00000u;        // 1.0
    n += 6;                                        // 0, 0, 0
    code[n++] = (26u << 16) | 0xfffeu;             // comment, 26 dwords
    code[n++] = 0x434c5846u;                       // FXLC
    code[n++] = 3;                                 // 3 instructions
    // mov oc0.xy, v0   (tables: 1 imm, 2 const, 3 input, 4 oconst)
    code[n++] = (0x100u << 20) | 2; code[n++] = 1;
    code[n++] = 0; code[n++] = 3; code[n++] = 0;
    code[n++] = 0; code[n++] = 4; code[n++] = 0;
    // mov oc0.z, c0.x
    code[n++] = (0x100u << 20) | 1; code[n++] = 1;
    code[n++] = 0; code[n++] = 2; code[n++] = 0;
    code[n++] = 0; code[n++] = 4; code[n++] = 2;
    // mov oc0.w, imm0
    code[n++] = (0x100u << 20) | 1; code[n++] = 1;
    code[n++] = 0; code[n++] = 1; code[n++] = 0;
    code[n++] = 0; code[n++] = 4; code[n++] = 3;
    code[n++] = (19u << 16) | 0xfffeu;             // comment, 19 dwords
    code[n++] = 0x42415443u;                       // CTAB
    const u32 ctab = n;
    code[ctab + 0] = 28;                           // header size
    code[ctab + 3] = 1;                            // constants
    code[ctab + 4] = 28;                           // constant info offset
    code[ctab + 7] = 64;                           // name offset
    code[ctab + 8] = 2;                            // FLOAT4 set, index 0
    code[ctab + 9] = 1;                            // register count
    code[ctab + 10] = 48;                          // type info offset
    code[ctab + 11] = 68;                          // default offset
    code[ctab + 12] = 3;                           // FLOAT, SCALAR
    code[ctab + 13] = 0x00010001u;                 // rows 1, cols 1
    code[ctab + 16] = 'k';
    code[ctab + 17] = 0x3e800000u;                 // default 0.25f
    n = ctab + 18;
    code[n++] = 0x0000ffffu;                       // END

    if (D3DXCreateTextureShader(code, &shader) == 0 && shader) {
      void* handle = ((void* GSTD (*)(void*, const void*, const char*))vmethod(
          shader, 8))(shader, 0, "k");
      const i32 set =
          handle ? ((i32 GSTD (*)(void*, const void*, float))vmethod(shader,
                                                                     16))(
                       shader, handle, 0.5f)
                 : -1;
      void* tex = make_texture(dev, 4, 4, 1);
      // Texel (0,0) centre is (0.125, 0.125): BGRA (128, 32, 32, 255);
      // (3,3) is (0.875, 0.875) -> 223.
      if (set == 0 && tex && D3DXFillTextureTX(tex, shader) == 0 &&
          texture_px(tex, 0, 0, px) && px_is(px, 128, 32, 32, 255) &&
          texture_px(tex, 3, 3, px) && px_is(px, 128, 223, 223, 255))
        bits |= 0x0040u;
    }
    if (shader) {
      void* vt = make_volume_tex(dev, 4, 4, 2, 1);
      void* ct = make_cube(dev, 4, 1);
      void* v = vt ? volume_level(vt) : 0;
      u8 lr[16];
      zero(lr, 16);
      int cube_ok = 0;
      if (ct && D3DXFillCubeTextureTX(ct, shader) == 0 &&
          ((i32 GSTD (*)(void*, u32, u32, void*, const void*, u32))vmethod(
              ct, 19))(ct, 4, 0, lr, 0, 0x10) == 0) {
        const u8* bits_p = (const u8*)*(u64*)(lr + 8);
        // Every cube texel carries k=0.5 in blue and opaque alpha.
        cube_ok = bits_p[0] == 128 && bits_p[3] == 255;
        ((i32 GSTD (*)(void*, u32, u32))vmethod(ct, 20))(ct, 4, 0);
      }
      if (cube_ok && vt && v && D3DXFillVolumeTextureTX(vt, shader) == 0 &&
          volume_px(v, 0, 0, 0, px) && px_is(px, 128, 32, 32, 255) &&
          volume_px(v, 3, 3, 1, px) && px_is(px, 128, 223, 223, 255))
        bits |= 0x0080u;
    }
  }

  // ---- 0x0100 normal map ----
  {
    void* src = make_texture(dev, 4, 4, 1);
    void* dst = make_texture(dev, 4, 4, 1);
    u8 lr[16];
    int ok = 0;
    if (src && dst) {
      zero(lr, 16);
      if (((i32 GSTD (*)(void*, u32, void*, const void*, u32))vmethod(src, 19))(
              src, 0, lr, 0, 0) == 0) {
        u8* p = (u8*)*(u64*)(lr + 8);
        const i32 pitch = *(i32*)lr;
        for (u32 y = 0; y < 4; ++y)
          for (u32 x = 0; x < 4; ++x) {
            u8* t = p + y * pitch + x * 4;
            t[0] = t[1] = 0;
            t[2] = (u8)(x * 64);  // height rising in +x
            t[3] = 0xff;
          }
        ((i32 GSTD (*)(void*, u32))vmethod(src, 20))(src, 0);
        ok = D3DXComputeNormalMap(dst, src, 0, 0, 1 /*RED*/, 1.0f) == 0 &&
             texture_px(dst, 1, 1, px) && px[2] < 115 && px[2] > 70 &&
             px[1] > 120 && px[1] < 136 && px[0] > 200;
      }
      // Flat field -> straight out of the surface.
      zero(lr, 16);
      if (ok && ((i32 GSTD (*)(void*, u32, void*, const void*, u32))vmethod(
                     src, 19))(src, 0, lr, 0, 0) == 0) {
        u8* p = (u8*)*(u64*)(lr + 8);
        const i32 pitch = *(i32*)lr;
        for (u32 y = 0; y < 4; ++y)
          for (u32 x = 0; x < 4; ++x) {
            u8* t = p + y * pitch + x * 4;
            t[0] = t[1] = t[2] = 128;
            t[3] = 0xff;
          }
        ((i32 GSTD (*)(void*, u32))vmethod(src, 20))(src, 0);
        if (D3DXComputeNormalMap(dst, src, 0, 0, 0x10 /*LUMINANCE*/, 2.0f) ==
                0 &&
            texture_px(dst, 2, 2, px) && px_is(px, 255, 128, 128, 255))
          bits |= 0x0100u;
      }
    }
  }

  // ---- 0x0200 SH projection ----
  {
    void* ct = make_cube(dev, 4, 1);
    int ok = ct != 0;
    for (u32 f = 0; ok && f < 6; ++f) {
      u8 lr[16];
      zero(lr, 16);
      if (((i32 GSTD (*)(void*, u32, u32, void*, const void*, u32))vmethod(
              ct, 19))(ct, f, 0, lr, 0, 0) != 0) {
        ok = 0;
        break;
      }
      u8* p = (u8*)*(u64*)(lr + 8);
      const i32 pitch = *(i32*)lr;
      for (u32 y = 0; y < 4; ++y)
        for (u32 x = 0; x < 4; ++x) {
          u8* t = p + y * pitch + x * 4;
          t[0] = t[1] = t[2] = t[3] = 0xff;  // constant white cube
        }
      ((i32 GSTD (*)(void*, u32, u32))vmethod(ct, 20))(ct, f, 0);
    }
    float r[4], g[4], bb[4];
    // Constant 1: DC = 4*pi/(2*sqrt(pi)) = 3.5449, the rest vanish.
    if (ok && D3DXSHProjectCubeMap(2, ct, r, g, bb) == 0 &&
        near_f(r[0], 3.5449f, 0.05f) && near_f(g[0], 3.5449f, 0.05f) &&
        near_f(bb[0], 3.5449f, 0.05f) && near_f(r[1], 0, 0.05f) &&
        near_f(r[2], 0, 0.05f) && near_f(r[3], 0, 0.05f))
      bits |= 0x0200u;
  }

  // ---- 0x0400 volume memory + volume-to-volume ----
  void* work_vol = 0;
  {
    void* vt = make_volume_tex(dev, 4, 4, 2, 1);
    void* v = vt ? volume_level(vt) : 0;
    work_vol = v;
    u8 src[2 * 4 * 4 * 4];
    zero(src, sizeof(src));
    for (u32 i = 0; i < 32; ++i) src[i * 4 + 3] = 0xff;
    src[2] = 0xff;                 // slice 0 (0,0) red
    src[64 + (3 * 4 + 3) * 4] = 0xff;  // slice 1 (3,3) blue
    const dx_box box = {0, 0, 4, 4, 0, 2};
    void* vt2 = make_volume_tex(dev, 4, 4, 2, 1);
    void* v2 = vt2 ? volume_level(vt2) : 0;
    if (v && v2 &&
        D3DXLoadVolumeFromMemory(v, 0, 0, src, FMT_A8R8G8B8, 16, 64, 0, &box,
                                 FILTER_NONE, 0) == 0 &&
        volume_px(v, 0, 0, 0, px) && px_is(px, 0, 0, 255, 255) &&
        D3DXLoadVolumeFromVolume(v2, 0, 0, v, 0, 0, FILTER_NONE, 0) == 0 &&
        volume_px(v2, 0, 0, 0, px) && px_is(px, 0, 0, 255, 255) &&
        volume_px(v2, 3, 3, 1, px) && px_is(px, 255, 0, 0, 255))
      bits |= 0x0400u;
  }

  // ---- 0x0800 save volume in memory: DDS round trip + PNG ----
  if (work_vol) {
    void* buffer = 0;
    int ok = 0;
    if (D3DXSaveVolumeToFileInMemory(&buffer, 4 /*DDS*/, work_vol, 0, 0) ==
            0 &&
        buffer) {
      const u8* data =
          (const u8*)((void* GSTD (*)(void*))vmethod(buffer, 3))(buffer);
      const u32 size = ((u32 GSTD (*)(void*))vmethod(buffer, 4))(buffer);
      void* vt = make_volume_tex(dev, 4, 4, 2, 1);
      void* v = vt ? volume_level(vt) : 0;
      dx_image_info info;
      zero(&info, sizeof(info));
      ok = data && size == 128 + 128 && data[0] == 'D' && data[3] == ' ' && v &&
           D3DXLoadVolumeFromFileInMemory(v, 0, 0, data, size, 0, FILTER_NONE,
                                          0, &info) == 0 &&
           info.depth == 2 && info.rtype == 4 && volume_px(v, 0, 0, 0, px) &&
           px_is(px, 0, 0, 255, 255) && volume_px(v, 3, 3, 1, px) &&
           px_is(px, 255, 0, 0, 255);
    }
    void* png = 0;
    if (ok && D3DXSaveVolumeToFileInMemory(&png, 3 /*PNG*/, work_vol, 0, 0) ==
                      0 &&
        png) {
      const u8* data =
          (const u8*)((void* GSTD (*)(void*))vmethod(png, 3))(png);
      const u32 size = ((u32 GSTD (*)(void*))vmethod(png, 4))(png);
      void* s = make_surface(dev, 4, 4, FMT_A8R8G8B8);
      if (data && data[0] == 0x89 && data[1] == 'P' && s &&
          D3DXLoadSurfaceFromFileInMemory(s, 0, 0, data, size, 0, FILTER_NONE,
                                          0, 0) == 0 &&
          surface_px(s, 0, 0, px) && px_is(px, 0, 0, 255, 255))
        bits |= 0x0800u;
    }
  }

  // ---- 0x1000 file round trips ----
  {
    static const char* bmp_path = "Q:/tiramisu-d3dx9-surface-test.bmp";
    static const char* dds_path = "Q:/tiramisu-d3dx9-surface-test.dds";
    u16 bmp_w[64], dds_w[64];
    widen(bmp_w, bmp_path);
    widen(dds_w, dds_path);
    void* s = make_surface(dev, 4, 4, FMT_A8R8G8B8);
    int ok = 0;
    if (s && D3DXLoadSurfaceFromFileInMemory(s, 0, 0, g_bmp, sizeof(g_bmp), 0,
                                             FILTER_NONE, 0, 0) == 0 &&
        D3DXSaveSurfaceToFileW(bmp_w, 0 /*BMP*/, s, 0, 0) == 0 &&
        D3DXSaveSurfaceToFileA("Q:/ansi.bmp", 0, s, 0, 0) == 0 &&
        D3DXSaveSurfaceToFileA("Y:/absent.bmp", 0, s, 0, 0) != 0) {
      void* sa = make_surface(dev, 4, 4, FMT_A8R8G8B8);
      void* sw = make_surface(dev, 4, 4, FMT_A8R8G8B8);
      ok = sa && sw &&
           D3DXLoadSurfaceFromFileA(sa, 0, 0, bmp_path, 0, FILTER_NONE, 0,
                                    0) == 0 &&
           D3DXLoadSurfaceFromFileW(sw, 0, 0, bmp_w, 0, FILTER_NONE, 0, 0) ==
               0 &&
           surface_px(sa, 0, 0, px) && px_is(px, 0, 0, 255, 255) &&
           surface_px(sw, 3, 0, px) && px_is(px, 255, 0, 0, 255);
    }
    if (ok && work_vol &&
        D3DXSaveVolumeToFileA(dds_path, 4, work_vol, 0, 0) == 0 &&
        D3DXSaveVolumeToFileW(dds_w, 4, work_vol, 0, 0) == 0) {
      void* vt = make_volume_tex(dev, 4, 4, 2, 1);
      void* v = vt ? volume_level(vt) : 0;
      void* vt2 = make_volume_tex(dev, 4, 4, 2, 1);
      void* v2 = vt2 ? volume_level(vt2) : 0;
      if (v && v2 &&
          D3DXLoadVolumeFromFileA(v, 0, 0, dds_path, 0, FILTER_NONE, 0, 0) ==
              0 &&
          D3DXLoadVolumeFromFileW(v2, 0, 0, dds_w, 0, FILTER_NONE, 0, 0) ==
              0 &&
          volume_px(v, 3, 3, 1, px) && px_is(px, 255, 0, 0, 255) &&
          volume_px(v2, 0, 0, 0, px) && px_is(px, 0, 0, 255, 255))
        bits |= 0x1000u;
    }

    // ---- 0x2000 FromFile / FromFileEx creation forms ----
    void* t1 = 0;
    void* t2 = 0;
    void* t3 = 0;
    void* t4 = 0;
    void* t5 = 0;
    void* t6 = 0;
    dx_image_info info;
    zero(&info, sizeof(info));
    if (D3DXCreateVolumeTextureFromFileA(dev, dds_path, &t1) == 0 && t1 &&
        D3DXCreateVolumeTextureFromFileW(dev, dds_w, &t2) == 0 && t2 &&
        D3DXCreateVolumeTextureFromFileExA(dev, dds_path, 4, 4, 2, 1, 0,
                                           FMT_A8R8G8B8, 1, FILTER_POINT,
                                           D3DX_DEFAULT, 0, &info, 0, &t3) ==
            0 &&
        t3 && info.w == 4 && info.depth == 2 &&
        D3DXCreateVolumeTextureFromFileExW(dev, dds_w, D3DX_DEFAULT,
                                           D3DX_DEFAULT, D3DX_DEFAULT, 1, 0, 0,
                                           1, D3DX_DEFAULT, D3DX_DEFAULT, 0, 0,
                                           0, &t4) == 0 &&
        t4 && D3DXCreateCubeTextureFromFileA(dev, dds_path, &t5) == 0 && t5 &&
        D3DXCreateCubeTextureFromFileW(dev, dds_w, &t6) == 0 && t6) {
      void* c1 = 0;
      void* c2 = 0;
      u32 desc[8];
      zero(desc, sizeof(desc));
      void* v = volume_level(t3);
      if (v && volume_px(v, 3, 3, 1, px) && px_is(px, 255, 0, 0, 255) &&
          D3DXCreateCubeTextureFromFileExA(dev, dds_path, 8, 1, 0,
                                           FMT_A8R8G8B8, 1, FILTER_POINT,
                                           D3DX_DEFAULT, 0, 0, 0, &c1) == 0 &&
          c1 &&
          D3DXCreateCubeTextureFromFileExW(dev, dds_w, D3DX_DEFAULT, 1, 0, 0,
                                           1, D3DX_DEFAULT, D3DX_DEFAULT, 0, 0,
                                           0, &c2) == 0 &&
          c2 &&
          ((i32 GSTD (*)(void*, u32, void*))vmethod(c1, 17))(c1, 0, desc) ==
              0 &&
          desc[6] == 8 && desc[7] == 8)
        bits |= 0x2000u;
    }
  }

  // ---- 0x4000 invalid arguments ----
  {
    void* s = make_surface(dev, 4, 4, FMT_A8R8G8B8);
    void* out = 0;
    u32 bad_code[2] = {0x12345678u, 0x0000ffffu};
    u16 name_w[16];
    widen(name_w, "nope");
    float r[4];
    const dx_rect rect = {0, 0, 4, 4};
    u8 src[64];
    zero(src, sizeof(src));
    if (s && D3DXLoadSurfaceFromMemory(0, 0, 0, src, 21, 16, 0, &rect,
                                       FILTER_NONE, 0) != 0 &&
        D3DXLoadSurfaceFromMemory(s, 0, 0, src, 21, 16, 0, &rect, 0, 0) != 0 &&
        D3DXLoadSurfaceFromMemory(s, 0, 0, src, 0, 16, 0, &rect, FILTER_NONE,
                                  0) != 0 &&
        D3DXLoadSurfaceFromFileInMemory(s, 0, 0, src, 64, 0, FILTER_NONE, 0,
                                        0) != 0 &&
        D3DXLoadSurfaceFromResourceA(s, 0, 0, 0, "nope", 0, FILTER_NONE, 0,
                                     0) != 0 &&
        D3DXLoadSurfaceFromResourceW(s, 0, 0, 0, name_w, 0, FILTER_NONE, 0,
                                     0) != 0 &&
        D3DXCreateTextureShader(bad_code, &out) != 0 && !out &&
        D3DXCreateCubeTextureFromFileInMemory(dev, src, 64, &out) != 0 &&
        D3DXSHProjectCubeMap(1, cube, r, 0, 0) != 0 &&
        D3DXSHProjectCubeMap(2, 0, r, 0, 0) != 0 &&
        D3DXSaveVolumeToFileInMemory(&out, 1 /*JPG*/, work_vol, 0, 0) != 0 &&
        D3DXFillTextureTX(0, shader) != 0 &&
        D3DXComputeNormalMap(0, 0, 0, 0, 1, 1.0f) != 0)
      bits |= 0x4000u;
  }

  // ---- 0x8000 DXT1 ----
  {
    dds_header(g_dxt_dds, 4, 4, 0, 0);
    *(u32*)(g_dxt_dds + 80) = 0x4;             // DDPF_FOURCC
    *(u32*)(g_dxt_dds + 84) = 0x31545844u;     // DXT1
    *(u32*)(g_dxt_dds + 88) = 0;
    *(u16*)(g_dxt_dds + 128) = 0xf800;         // endpoint 0: red
    *(u16*)(g_dxt_dds + 130) = 0x0000;
    *(u32*)(g_dxt_dds + 132) = 0;              // every texel endpoint 0
    void* s = make_surface(dev, 4, 4, FMT_A8R8G8B8);
    dx_image_info info;
    zero(&info, sizeof(info));
    if (s && D3DXLoadSurfaceFromFileInMemory(s, 0, 0, g_dxt_dds,
                                             sizeof(g_dxt_dds), 0, FILTER_NONE,
                                             0, &info) == 0 &&
        info.fmt == 0x31545844u && surface_px(s, 0, 0, px) &&
        px_is(px, 0, 0, 255, 255) && surface_px(s, 3, 3, px) &&
        px_is(px, 0, 0, 255, 255))
      bits |= 0x8000u;
  }

  return bits;
}
