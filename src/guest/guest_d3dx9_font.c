// tiramisu/src/guest/guest_d3dx9_font.c
// Proves the D3DX9 font/text/line/render-target port (Wine font.c, line.c,
// render.c, mesh.c CreateText) through the IAT and real COM vtables, on a
// real bridge device. Returns a bitmask; the host test also checks the
// draws and copies the hooks saw.
//   0x0001 CreateFontIndirectA + GetDescA + GetTextMetricsA
//   0x0002 DrawTextA DT_CALCRECT measures "Hi" exactly
//   0x0004 DT_WORDBREAK wraps to three lines, width kept
//   0x0008 DrawTextA draws and returns the height drawn
//   0x0010 GetGlyphData: the atlas really has 'A' coverage in its box
//   0x0020 CreateFontIndirectW + metrics W + DrawTextW + GetDC
//   0x0040 Preload / OnLostDevice / OnResetDevice / QueryInterface
//   0x0080 ID3DXLine state: width, pattern, scale, antialias, GL lines
//   0x0100 Line Begin/Draw (dashed)/DrawTransform/End, second End refused
//   0x0200 RenderToSurface onto a render target, target restored
//   0x0400 RenderToSurface onto a plain surface (temporary target + copy)
//   0x0800 RenderToEnvMap cube faces, BeginSphere honestly E_NOTIMPL
//   0x1000 CreateTextA extruded mesh + adjacency + glyph metrics
//   0x2000 CreateTextW flat mesh
//   0x4000 invalid arguments refused
//
// Links against d3dx9_font.lib (d3dx9_43.dll) AND d3d9.lib, since the
// device has to come from somewhere.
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

#define D3DERR_INVALIDCALL 0x8876086cu
#define E_NOTIMPL_ 0x80004001u
#define DT_WORDBREAK 0x10u
#define DT_NOCLIP 0x100u
#define DT_CALCRECT 0x400u

__attribute__((dllimport)) void* GSTD Direct3DCreate9(u32 sdk);
__attribute__((dllimport)) i32 GSTD D3DXCreateFontIndirectA(void* dev,
                                                             const void* desc,
                                                             void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateFontIndirectW(void* dev,
                                                             const void* desc,
                                                             void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateLine(void* dev, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateRenderToSurface(
    void* dev, u32 w, u32 h, u32 fmt, i32 ds, u32 ds_fmt, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateRenderToEnvMap(
    void* dev, u32 size, u32 mips, u32 fmt, i32 ds, u32 ds_fmt, void** out);
__attribute__((dllimport)) i32 GSTD D3DXCreateTextA(void* dev, void* hdc,
                                                     const char* text,
                                                     float deviation,
                                                     float extrusion,
                                                     void** mesh,
                                                     void** adjacency,
                                                     void* metrics);
__attribute__((dllimport)) i32 GSTD D3DXCreateTextW(void* dev, void* hdc,
                                                     const u16* text,
                                                     float deviation,
                                                     float extrusion,
                                                     void** mesh,
                                                     void** adjacency,
                                                     void* metrics);

static void* vm(void* obj, u32 slot) { return (*(void***)obj)[slot]; }
static i32 call0(void* o, u32 s) { return ((i32 GSTD (*)(void*))vm(o, s))(o); }
static void release(void* o) {
  if (o) ((u32 GSTD (*)(void*))vm(o, 2))(o);
}
static void zero(void* p, u32 n) {
  u8* b = (u8*)p;
  for (u32 i = 0; i < n; ++i) b[i] = 0;
}

u32 GSTD guest_d3dx9_font_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  void* d3d = Direct3DCreate9(32);
  void* dev = 0;
  if (d3d) {
    u32 pp[16];
    zero(pp, sizeof(pp));
    pp[0] = 1280; pp[1] = 720; pp[2] = 21; pp[10] = 1;
    ((i32 GSTD (*)(void*, u32, u32, void*, u32, void*, void**))vm(d3d, 16))(
        d3d, 0, 1, 0, 0, pp, &dev);
  }
  if (!dev) return 0;

  // ---- font, ANSI -------------------------------------------------------
  // D3DXFONT_DESCA: Height, Width, Weight, MipLevels, Italic, 4 BYTEs,
  // FaceName[32] at +24.
  u8 desc[56];
  zero(desc, sizeof(desc));
  *(i32*)(desc + 0) = 32;   // height; width 0 -> the face's 8:16, so 16
  *(u32*)(desc + 8) = 700;  // bold
  desc[24] = 'A'; desc[25] = 'r'; desc[26] = 'i'; desc[27] = 'a'; desc[28] = 'l';
  void* font = 0;
  if (D3DXCreateFontIndirectA(dev, desc, &font) == 0 && font) {
    u8 got[56];
    i32 tm[14];
    zero(got, sizeof(got));
    zero(tm, sizeof(tm));
    if (((i32 GSTD (*)(void*, void*))vm(font, 4))(font, got) == 0 &&
        *(i32*)got == 32 && got[24] == 'A' && got[28] == 'l' &&
        ((i32 GSTD (*)(void*, void*))vm(font, 6))(font, tm) == 1 &&
        tm[0] == 32 && tm[1] > 0 && tm[1] + tm[2] == 32 && tm[5] == 16 &&
        tm[6] == 16)
      bits |= 0x0001u;
  }
  if (!font) return bits;

  // DrawTextA is slot 14: (sprite, string, count, rect, format, color)
  typedef i32 GSTD (*draw_a_fn)(void*, void*, const char*, i32, void*, u32, u32);
  draw_a_fn draw_a = (draw_a_fn)vm(font, 14);
  {
    i32 r[4] = {10, 20, 10, 20};
    const i32 h = draw_a(font, 0, "Hi", -1, r, DT_CALCRECT, 0xFFFFFFFFu);
    if (h == 32 && r[0] == 10 && r[1] == 20 && r[2] == 42 && r[3] == 52)
      bits |= 0x0002u;
  }
  {
    i32 r[4] = {0, 0, 48, 0};  // three 16px characters per line
    const i32 h = draw_a(font, 0, "aa bb cc", -1, r, DT_CALCRECT | DT_WORDBREAK,
                         0xFFFFFFFFu);
    if (h == 96 && r[2] == 48 && r[3] == 96) bits |= 0x0004u;
  }
  {
    i32 r[4] = {100, 100, 400, 200};
    if (draw_a(font, 0, "Hello, Tiramisu", -1, r, 0, 0xFFFF8000u) == 32 &&
        draw_a(font, 0, "", -1, r, 0, 0xFFFFFFFFu) == 0)
      bits |= 0x0008u;
  }
  {
    // GetGlyphData (9), then lock the atlas and look for real coverage.
    void* tex = 0;
    i32 box[4] = {0, 0, 0, 0};
    i32 cell[2] = {-1, -1};
    if (((i32 GSTD (*)(void*, u32, void**, void*, void*))vm(font, 9))(
            font, 'A', &tex, box, cell) == 0 &&
        tex && box[2] > box[0] && box[3] > box[1] && cell[0] == 0) {
      u8 lr[16];
      zero(lr, sizeof(lr));
      if (((i32 GSTD (*)(void*, u32, void*, const void*, u32))vm(tex, 19))(
              tex, 0, lr, 0, 0) == 0) {
        const i32 pitch = *(i32*)lr;
        u8* px = *(u8**)(lr + 8);
        u32 ink = 0, blank = 0;
        for (i32 y = box[1]; y < box[3]; ++y)
          for (i32 x = box[0]; x < box[2]; ++x) {
            if (px[y * pitch + x * 4 + 3] > 128) ++ink; else ++blank;
          }
        // An 'A' is neither an empty cell nor a solid block.
        if (ink > 20 && blank > 20) bits |= 0x0010u;
        ((i32 GSTD (*)(void*, u32))vm(tex, 20))(tex, 0);
      }
      release(tex);
    }
  }

  // ---- font, wide -------------------------------------------------------
  void* hdc = 0;
  {
    u8 wdesc[88];
    zero(wdesc, sizeof(wdesc));
    *(i32*)(wdesc + 0) = 16;
    ((u16*)(wdesc + 24))[0] = 'T';
    ((u16*)(wdesc + 24))[1] = 'a';
    ((u16*)(wdesc + 24))[2] = 'h';
    ((u16*)(wdesc + 24))[3] = 'o';
    ((u16*)(wdesc + 24))[4] = 'm';
    ((u16*)(wdesc + 24))[5] = 'a';
    void* wfont = 0;
    if (D3DXCreateFontIndirectW(dev, wdesc, &wfont) == 0 && wfont) {
      i32 tm[15];
      zero(tm, sizeof(tm));
      const u16 text[5] = {'W', 'i', 'd', 'e', 0};
      i32 r[4] = {0, 0, 0, 0};
      typedef i32 GSTD (*draw_w_fn)(void*, void*, const u16*, i32, void*, u32,
                                    u32);
      draw_w_fn draw_w = (draw_w_fn)vm(wfont, 15);
      hdc = ((void* GSTD (*)(void*))vm(wfont, 8))(wfont);
      if (((i32 GSTD (*)(void*, void*))vm(wfont, 7))(wfont, tm) == 1 &&
          tm[0] == 16 && tm[5] == 8 && hdc &&
          draw_w(wfont, 0, text, -1, r, DT_CALCRECT, 0xFFFFFFFFu) == 16 &&
          r[2] == 32 && draw_w(wfont, 0, text, 4, r, DT_NOCLIP, 0xFF00FF00u) == 16)
        bits |= 0x0020u;
      // hdc belongs to wfont and CreateText needs it below, so wfont is
      // deliberately not released.
    }
  }
  {
    // PreloadCharacters (10), PreloadTextA (12), OnLost (16), OnReset (17)
    static const u8 iid_font[16] = {0x70, 0xbb, 0x9d, 0xd7, 0x21, 0x5f, 0x36,
                                    0x4d, 0xbb, 0xc2, 0xff, 0x52, 0x5c, 0x21,
                                    0x3c, 0xdc};
    void* qi = 0;
    if (((i32 GSTD (*)(void*, u32, u32))vm(font, 10))(font, 32, 127) == 0 &&
        ((i32 GSTD (*)(void*, const char*, i32))vm(font, 12))(font, "abc", -1) == 0 &&
        call0(font, 16) == 0 && call0(font, 17) == 0 &&
        ((i32 GSTD (*)(void*, const void*, void**))vm(font, 0))(font, iid_font,
                                                                &qi) == 0 &&
        qi == font) {
      i32 r[4] = {0, 0, 200, 64};
      if (draw_a(font, 0, "back", -1, r, 0, 0xFFFFFFFFu) == 32) bits |= 0x0040u;
      release(qi);
    }
  }

  // ---- line -------------------------------------------------------------
  void* line = 0;
  if (D3DXCreateLine(dev, &line) == 0 && line) {
    const float w0 = ((float GSTD (*)(void*))vm(line, 12))(line);
    const u32 p0 = ((u32 GSTD (*)(void*))vm(line, 8))(line);
    i32 ok = 1;
    ok &= ((i32 GSTD (*)(void*, float))vm(line, 11))(line, 3.5f) == 0;
    ok &= ((i32 GSTD (*)(void*, u32))vm(line, 7))(line, 0xFF00FF00u) == 0;
    ok &= ((i32 GSTD (*)(void*, float))vm(line, 9))(line, 4.0f) == 0;
    ok &= ((i32 GSTD (*)(void*, i32))vm(line, 13))(line, 1) == 0;
    ok &= ((i32 GSTD (*)(void*, i32))vm(line, 15))(line, 1) == 0;
    if (ok && w0 == 1.0f && p0 == 0xFFFFFFFFu &&
        ((float GSTD (*)(void*))vm(line, 12))(line) == 3.5f &&
        ((u32 GSTD (*)(void*))vm(line, 8))(line) == 0xFF00FF00u &&
        ((float GSTD (*)(void*))vm(line, 10))(line) == 4.0f &&
        call0(line, 14) == 1 && call0(line, 16) == 1 &&
        (u32)((i32 GSTD (*)(void*, float))vm(line, 11))(line, 0.0f) ==
            D3DERR_INVALIDCALL)
      bits |= 0x0080u;

    const float pts[6] = {10.0f, 10.0f, 300.0f, 10.0f, 300.0f, 200.0f};
    const float pts3[6] = {-0.5f, 0.0f, 0.5f, 0.5f, 0.25f, 0.5f};
    float identity[16];
    zero(identity, sizeof(identity));
    identity[0] = identity[5] = identity[10] = identity[15] = 1.0f;
    if (call0(line, 4) == 0 &&  // Begin
        ((i32 GSTD (*)(void*, const float*, u32, u32))vm(line, 5))(
            line, pts, 3, 0xFFFF0000u) == 0 &&
        ((i32 GSTD (*)(void*, u32))vm(line, 7))(line, 0xFFFFFFFFu) == 0 &&
        ((i32 GSTD (*)(void*, const float*, u32, const float*, u32))vm(line, 6))(
            line, pts3, 2, identity, 0xFF0000FFu) == 0 &&
        call0(line, 17) == 0 &&  // End
        (u32)call0(line, 17) == D3DERR_INVALIDCALL)
      bits |= 0x0100u;
  }

  // ---- render to surface ------------------------------------------------
  {
    void* surf = 0;
    // CreateRenderTarget (device 28)
    ((i32 GSTD (*)(void*, u32, u32, u32, u32, u32, i32, void**, void**))vm(
        dev, 28))(dev, 64, 64, 21, 0, 0, 0, &surf, 0);
    void* rts = 0;
    if (surf && D3DXCreateRenderToSurface(dev, 64, 64, 21, 1, 75, &rts) == 0 &&
        rts) {
      u32 d[5] = {0, 0, 0, 0, 0};
      void* bound = 0;
      void* after = 0;
      i32 ok = ((i32 GSTD (*)(void*, void*))vm(rts, 4))(rts, d) == 0 &&
               d[0] == 64 && d[1] == 64 && d[2] == 21 && d[3] == 1 && d[4] == 75;
      ok &= ((i32 GSTD (*)(void*, void*, const void*))vm(rts, 5))(rts, surf, 0) ==
            0;
      ((i32 GSTD (*)(void*, u32, void**))vm(dev, 38))(dev, 0, &bound);
      ok &= bound == surf;
      ok &= ((i32 GSTD (*)(void*, u32))vm(rts, 6))(rts, 0) == 0;
      ((i32 GSTD (*)(void*, u32, void**))vm(dev, 38))(dev, 0, &after);
      ok &= after != 0 && after != surf;  // the backbuffer is back
      ok &= (u32)((i32 GSTD (*)(void*, u32))vm(rts, 6))(rts, 0) ==
            D3DERR_INVALIDCALL;
      if (ok) bits |= 0x0200u;
      release(bound);
      release(after);
    }
  }
  {
    void* surf = 0;
    // CreateOffscreenPlainSurface (device 36): not a render target, so the
    // helper has to make a temporary one and copy back.
    ((i32 GSTD (*)(void*, u32, u32, u32, u32, void**, void**))vm(dev, 36))(
        dev, 32, 32, 21, 2, &surf, 0);
    void* rts = 0;
    if (surf && D3DXCreateRenderToSurface(dev, 32, 32, 21, 0, 0, &rts) == 0 &&
        rts) {
      void* bound = 0;
      if (((i32 GSTD (*)(void*, void*, const void*))vm(rts, 5))(rts, surf, 0) ==
              0 &&
          ((i32 GSTD (*)(void*, u32, void**))vm(dev, 38))(dev, 0, &bound) == 0 &&
          bound != 0 && bound != surf &&
          ((i32 GSTD (*)(void*, u32))vm(rts, 6))(rts, 2) == 0)
        bits |= 0x0400u;
      release(bound);
    }
  }

  // ---- render to env map ------------------------------------------------
  {
    void* cube = 0;
    // CreateCubeTexture (device 25), D3DUSAGE_RENDERTARGET
    ((i32 GSTD (*)(void*, u32, u32, u32, u32, u32, void**, void**))vm(dev, 25))(
        dev, 64, 1, 1, 21, 0, &cube, 0);
    void* rte = 0;
    if (cube && D3DXCreateRenderToEnvMap(dev, 64, 1, 21, 1, 75, &rte) == 0 &&
        rte) {
      u32 d[5] = {0, 0, 0, 0, 0};
      i32 ok = ((i32 GSTD (*)(void*, void*))vm(rte, 4))(rte, d) == 0 &&
               d[0] == 64 && d[2] == 21 && d[3] == 1;
      ok &= (u32)((i32 GSTD (*)(void*, u32, u32))vm(rte, 9))(rte, 0, 0) ==
            D3DERR_INVALIDCALL;  // Face before BeginCube
      ok &= ((i32 GSTD (*)(void*, void*))vm(rte, 5))(rte, cube) == 0;
      ok &= ((i32 GSTD (*)(void*, u32, u32))vm(rte, 9))(rte, 0, 0) == 0;
      ok &= ((i32 GSTD (*)(void*, u32, u32))vm(rte, 9))(rte, 1, 0) == 0;
      ok &= ((i32 GSTD (*)(void*, u32))vm(rte, 10))(rte, 0) == 0;
      ok &= (u32)((i32 GSTD (*)(void*, void*))vm(rte, 6))(rte, cube) == E_NOTIMPL_;
      if (ok) bits |= 0x0800u;
    }
  }

  // ---- create text ------------------------------------------------------
  if (hdc) {
    void* mesh = 0;
    void* adjacency = 0;
    float gm[12];
    zero(gm, sizeof(gm));
    if (D3DXCreateTextA(dev, hdc, "Hi", 0.0f, 0.2f, &mesh, &adjacency, gm) ==
            0 &&
        mesh && adjacency) {
      // ID3DXBaseMesh: GetNumFaces 4, GetNumVertices 5, GetFVF 6,
      // GetNumBytesPerVertex 8
      const u32 faces = ((u32 GSTD (*)(void*))vm(mesh, 4))(mesh);
      const u32 verts = ((u32 GSTD (*)(void*))vm(mesh, 5))(mesh);
      const u32 fvf = ((u32 GSTD (*)(void*))vm(mesh, 6))(mesh);
      const u32 stride = ((u32 GSTD (*)(void*))vm(mesh, 8))(mesh);
      const u32 adj_bytes = ((u32 GSTD (*)(void*))vm(adjacency, 4))(adjacency);
      u32* adj = (u32*)((void* GSTD (*)(void*))vm(adjacency, 3))(adjacency);
      u32 shared = 0;
      for (u32 i = 0; adj && i < faces * 3; ++i)
        if (adj[i] != 0xFFFFFFFFu && adj[i] < faces) ++shared;
      if (faces > 40 && verts > 40 && verts < 65536 && fvf == 0x12u &&
          stride == 24 && adj_bytes == faces * 12 && shared >= faces &&
          gm[0] > 0.1f && gm[1] > 0.3f && gm[4] == 0.5f && gm[10] == 0.5f)
        bits |= 0x1000u;
    }
    {
      const u16 text[3] = {'A', 'b', 0};
      void* flat = 0;
      if (D3DXCreateTextW(dev, hdc, text, 0.05f, 0.0f, &flat, 0, 0) == 0 &&
          flat && ((u32 GSTD (*)(void*))vm(flat, 4))(flat) > 10 &&
          ((u32 GSTD (*)(void*))vm(flat, 5))(flat) > 10)
        bits |= 0x2000u;
    }
  }

  // ---- invalid arguments ------------------------------------------------
  {
    void* p = 0;
    i32 ok = 1;
    ok &= (u32)D3DXCreateFontIndirectA(dev, 0, &p) == D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateFontIndirectW(0, desc, &p) == D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateLine(0, &p) == D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateLine(dev, 0) == D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateRenderToSurface(dev, 8, 8, 21, 0, 0, 0) ==
          D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateRenderToEnvMap(0, 8, 1, 21, 0, 0, &p) ==
          D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateTextA(dev, 0, "Hi", 0.0f, 0.1f, &p, 0, 0) ==
          D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateTextA(dev, hdc, 0, 0.0f, 0.1f, &p, 0, 0) ==
          D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateTextA(dev, hdc, " ", 0.0f, 0.1f, &p, 0, 0) ==
          D3DERR_INVALIDCALL;
    ok &= (u32)D3DXCreateTextA(dev, hdc, "Hi", 0.0f, -1.0f, &p, 0, 0) ==
          D3DERR_INVALIDCALL;
    if (ok) bits |= 0x4000u;
  }

  return bits;
}
