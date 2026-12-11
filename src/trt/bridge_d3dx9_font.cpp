// bridge_d3dx9_font.cpp -- D3DX9 font / text / line / render targets.
//
// Ported from Wine 12.0-rc1 (commit 42c95e6, https://github.com/wine-mirror/wine)
//   dlls/d3dx9_36/font.c   (D3DXCreateFontIndirectA/W, ID3DXFont)
//   dlls/d3dx9_36/line.c   (D3DXCreateLine, ID3DXLine)
//   dlls/d3dx9_36/render.c (D3DXCreateRenderToSurface / RenderToEnvMap)
//   dlls/d3dx9_36/mesh.c   (D3DXCreateTextA/W argument rules, FVF, metrics)
//   include/d3dx9core.h    (interface order, D3DXFONT_DESC*, D3DXRT*_DESC, IIDs)
//
// Tiramisu adaptation: there is no GDI outline font behind the bridge, so
// glyphs come from the font asset already in the tree, gdi_font8x16.h
// (DejaVu Sans Mono 8x16 coverage, Latin-1, freely redistributable; see
// that header). It is resampled with bilinear coverage at the requested
// size (weight >= 600 dilates the coverage, italic shears it), so the
// face name is stored and reported back but every face renders as that
// monospace face, and code points outside Latin-1 render as '?'. That is
// the honest limit of the font path; metrics, layout and pixels are real.
//
// Rendering goes through the guest device's own COM vtable, never around
// it: the atlas is a device CreateTexture object filled through LockRect,
// text and lines are XYZRHW|DIFFUSE[|TEX1] triangle lists submitted with
// DrawPrimitiveUP (the host backend's RHW path, d3d9_backend.hpp), and the
// device state we touch (FVF, texture 0, shaders, render states) is saved
// and restored around every draw. Sampler filter state for stage 0 is set
// to linear and cannot be restored: the bridge device has no
// GetSamplerState.
//
// Where Wine is a stub this file does the work instead (ID3DXLine::Draw /
// DrawTransform / pattern / antialias, D3DXCreateText adjacency); where
// Wine returns an honest error for a whole mode we match it
// (ID3DXRenderToEnvMap::BeginSphere / BeginHemisphere / BeginParabolic
// are E_NOTIMPL in Wine and here).
//
// SPDX-License-Identifier: LGPL-2.1-or-later (Wine portions)

#include "trt.h"
#include "bridge_d3d9.h"
#include "gdi_font8x16.h"

#include <array>
#include <map>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <utility>
#include <vector>

// Mesh worker's contract (bridge_d3dx9_mesh.h). The header did not exist
// when this file was written, so fall back to the exact declaration from
// the shared contract; once the header lands it wins, linkage included.
#if defined(__has_include) && __has_include("bridge_d3dx9_mesh.h")
#include "bridge_d3dx9_mesh.h"
#else
extern "C" int trt_d3dx9_mesh_from_data(void* device, const void* verts,
                                        unsigned vert_count, unsigned fvf,
                                        const unsigned short* indices,
                                        unsigned face_count, void** out);
#endif

extern "C" {
// bridge_d3dx9.cpp / bridge_d3dx9_io.cpp
int TRT_GUEST_ABI dx_CreateBuffer(u32 bytes, void** pp_buffer);
int TRT_GUEST_ABI dx_CheckTextureRequirements(void* dev, u32* w, u32* h,
                                              u32* levels, u32 usage,
                                              u32* fmt, u32 pool);
// bridge_gdi.cpp: a real GDI DC + font object behind ID3DXFont::GetDC,
// so a game that measures through GDI gets a live DC, not a fake handle.
void* TRT_GUEST_ABI trt_CreateCompatibleDC(void* hdc);
int TRT_GUEST_ABI trt_DeleteDC(void* hdc);
void* TRT_GUEST_ABI trt_CreateFontW(int cHeight, int cWidth, int cEscapement,
                                    int cOrientation, int cWeight,
                                    u32 bItalic, u32 bUnderline,
                                    u32 bStrikeOut, u32 iCharSet,
                                    u32 iOutPrecision, u32 iClipPrecision,
                                    u32 iQuality, u32 iPitchAndFamily,
                                    const u16* pszFaceName);
void* TRT_GUEST_ABI trt_SelectObject(void* hdc, void* hobj);
int TRT_GUEST_ABI trt_DeleteObject(void* hobj);
}  // extern "C"

namespace {

constexpr int S_OK_ = 0;
constexpr int E_NOTIMPL_ = (int)0x80004001u;
constexpr int E_NOINTERFACE_ = (int)0x80004002u;
constexpr int E_OUTOFMEMORY_ = (int)0x8007000eu;
constexpr int D3DERR_INVALIDCALL_ = (int)0x8876086cu;
constexpr int D3DXERR_INVALIDDATA_ = (int)0x88760b59u;

constexpr u32 D3DFMT_A8R8G8B8_ = 21;
constexpr u32 D3DUSAGE_RENDERTARGET_ = 0x00000001u;
constexpr u32 D3DPOOL_DEFAULT_ = 0;
constexpr u32 D3DPOOL_MANAGED_ = 1;
constexpr u32 D3DPT_TRIANGLELIST_ = 4;
constexpr u32 FVF_TEXT = 0x144u;  // XYZRHW | DIFFUSE | TEX1
constexpr u32 FVF_LINE = 0x044u;  // XYZRHW | DIFFUSE
constexpr u32 FVF_MESH = 0x012u;  // XYZ | NORMAL (Wine mesh.c CreateText)

// DT_* (winuser.h)
constexpr u32 DT_CENTER_ = 0x00000001u;
constexpr u32 DT_RIGHT_ = 0x00000002u;
constexpr u32 DT_VCENTER_ = 0x00000004u;
constexpr u32 DT_BOTTOM_ = 0x00000008u;
constexpr u32 DT_WORDBREAK_ = 0x00000010u;
constexpr u32 DT_SINGLELINE_ = 0x00000020u;
constexpr u32 DT_EXPANDTABS_ = 0x00000040u;
constexpr u32 DT_NOCLIP_ = 0x00000100u;
constexpr u32 DT_CALCRECT_ = 0x00000400u;
constexpr u32 DT_NOPREFIX_ = 0x00000800u;

// IDirect3DDevice9 slots (bridge_d3d9.cpp g_dev9_vtbl, SDK order).
enum {
  DEV_CreateTexture = 23,
  DEV_CreateRenderTarget = 28,
  DEV_CreateDepthStencilSurface = 29,
  DEV_StretchRect = 34,
  DEV_SetRenderTarget = 37,
  DEV_GetRenderTarget = 38,
  DEV_SetDepthStencilSurface = 39,
  DEV_GetDepthStencilSurface = 40,
  DEV_BeginScene = 41,
  DEV_EndScene = 42,
  DEV_SetViewport = 47,
  DEV_GetViewport = 48,
  DEV_SetRenderState = 57,
  DEV_GetRenderState = 58,
  DEV_GetTexture = 64,
  DEV_SetTexture = 65,
  DEV_SetSamplerState = 69,
  DEV_DrawPrimitiveUP = 83,
  DEV_SetFVF = 89,
  DEV_GetFVF = 90,
  DEV_SetVertexShader = 92,
  DEV_GetVertexShader = 93,
  DEV_SetPixelShader = 107,
  DEV_GetPixelShader = 108,
};
// Texture / cube / surface slots (bridge_d3d9.cpp).
enum {
  TEX_GetLevelDesc = 17,
  TEX_GetCubeMapSurface = 18,
  TEX_LockRect = 19,
  TEX_UnlockRect = 20,
  SURF_GetDesc = 12,
};

struct guid {
  u32 d1;
  u16 d2, d3;
  u8 d4[8];
};
const guid IID_IUnknown_ = {0x00000000u, 0x0000, 0x0000,
                            {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const guid IID_ID3DXFont_ = {0xd79dbb70u, 0x5f21, 0x4d36,
                             {0xbb, 0xc2, 0xff, 0x52, 0x5c, 0x21, 0x3c, 0xdc}};
const guid IID_ID3DXLine_ = {0xd379ba7fu, 0x9042, 0x4ac4,
                             {0x9f, 0x5e, 0x58, 0x19, 0x2a, 0x4c, 0x6b, 0xd8}};
const guid IID_ID3DXRenderToEnvMap_ = {
    0x313f1b4bu, 0xc7b0, 0x4fa2, {0x9d, 0x9d, 0x8d, 0x38, 0x0b, 0x64, 0x38, 0x5e}};
const guid IID_ID3DXRenderToSurface_ = {
    0x6985f346u, 0x2c3d, 0x43b3, {0xbe, 0x8b, 0xda, 0xae, 0x8a, 0x03, 0xd8, 0x94}};

bool guid_eq(const void* a, const guid& b) {
  return a && memcmp(a, &b, sizeof(guid)) == 0;
}

// ---- COM vtable calls ----------------------------------------------------
// Everything reaches the device the way the game does. A null object or a
// null slot is an invalid call, never a crash.

void** vtbl_of(void* o) { return o ? *(void***)o : nullptr; }

int com0(void* o, int slot) {
  void** vt = vtbl_of(o);
  if (!vt || !vt[slot]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*)>(vt[slot])(o);
}
u32 com_addref(void* o) {
  void** vt = vtbl_of(o);
  if (!vt || !vt[1]) return 0;
  return reinterpret_cast<u32 (TRT_GUEST_ABI*)(void*)>(vt[1])(o);
}
u32 com_release(void* o) {
  void** vt = vtbl_of(o);
  if (!vt || !vt[2]) return 0;
  return reinterpret_cast<u32 (TRT_GUEST_ABI*)(void*)>(vt[2])(o);
}
int dev_u32(void* dev, int slot, u32 a) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[slot]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32)>(vt[slot])(dev, a);
}
int dev_u32_u32(void* dev, int slot, u32 a, u32 b) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[slot]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32)>(vt[slot])(dev,
                                                                           a, b);
}
int dev_ptr(void* dev, int slot, void* a) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[slot]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, void*)>(vt[slot])(dev, a);
}
int dev_u32_ptr(void* dev, int slot, u32 a, void* b) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[slot]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, void*)>(vt[slot])(
      dev, a, b);
}
int dev_out(void* dev, int slot, void** out) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[slot]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, void**)>(vt[slot])(dev,
                                                                         out);
}
int dev_u32_out(void* dev, int slot, u32 a, void** out) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[slot]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, void**)>(vt[slot])(
      dev, a, out);
}

int dev_create_texture(void* dev, u32 w, u32 h, u32 levels, u32 usage,
                       u32 fmt, u32 pool, void** out) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[DEV_CreateTexture]) return D3DERR_INVALIDCALL_;
  auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32,
                                                  u32, u32, void**, void**)>(
      vt[DEV_CreateTexture]);
  return fn(dev, w, h, levels, usage, fmt, pool, out, nullptr);
}
int dev_create_render_target(void* dev, u32 w, u32 h, u32 fmt, u32 ms,
                             u32 msq, int lockable, void** out) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[DEV_CreateRenderTarget]) return D3DERR_INVALIDCALL_;
  auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32,
                                                  u32, int, void**, void**)>(
      vt[DEV_CreateRenderTarget]);
  return fn(dev, w, h, fmt, ms, msq, lockable, out, nullptr);
}
int dev_create_depth_stencil(void* dev, u32 w, u32 h, u32 fmt, u32 ms,
                             u32 msq, int discard, void** out) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[DEV_CreateDepthStencilSurface]) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  // SDK signature first: (w, h, fmt, ms, msq, discard, out, shared).
  auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32,
                                                  u32, int, void**, void**)>(
      vt[DEV_CreateDepthStencilSurface]);
  int hr = fn(dev, w, h, fmt, ms, msq, discard, out, nullptr);
  if (hr >= 0 && *out) return hr;
  // The bridge device as of this writing takes one extra int before the
  // out pointer (dev_CreateDepthStencilSurface in bridge_d3d9.cpp has a
  // "zenable" the SDK does not), so the SDK call above lands the shared
  // handle in its out slot and fails cleanly. Retry in the bridge's shape
  // rather than failing every depth-stencil render target; if the bridge
  // is fixed to the SDK shape the first call succeeds and this never runs.
  *out = nullptr;
  auto fn2 = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32,
                                                   u32, int, int, void**)>(
      vt[DEV_CreateDepthStencilSurface]);
  hr = fn2(dev, w, h, fmt, ms, msq, discard, 0, out);
  return (hr >= 0 && *out) ? hr : D3DERR_INVALIDCALL_;
}
int dev_draw_up(void* dev, u32 prim_count, const void* verts, u32 stride) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[DEV_DrawPrimitiveUP] || !prim_count) return S_OK_;
  auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, const void*,
                                                  u32)>(vt[DEV_DrawPrimitiveUP]);
  return fn(dev, D3DPT_TRIANGLELIST_, prim_count, verts, stride);
}
// D3DXLoadSurfaceFromSurface is still E_NOTIMPL in the registry, so the
// copy-back Wine does with it goes through the device's StretchRect, which
// the bridge implements for real (CPU copy + host copy_rect hook).
int dev_stretch_rect(void* dev, void* src, void* dst, u32 filter) {
  void** vt = vtbl_of(dev);
  if (!vt || !vt[DEV_StretchRect]) return D3DERR_INVALIDCALL_;
  auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, void*, const void*,
                                                  void*, const void*, u32)>(
      vt[DEV_StretchRect]);
  // D3DX filter flags are not D3DTEXTUREFILTERTYPE; any filtering request
  // becomes LINEAR (2), none becomes POINT (1). The bridge copies 1:1
  // either way -- source and destination are the same size here by
  // construction, so there is nothing to filter.
  return fn(dev, src, nullptr, dst, nullptr, filter ? 2u : 1u);
}

// ---- 2D device state save / setup / restore -------------------------------

const u32 k_saved_rs[] = {
    7,   // ZENABLE
    8,   // FILLMODE
    9,   // SHADEMODE
    14,  // ZWRITEENABLE
    15,  // ALPHATESTENABLE
    19,  // SRCBLEND
    20,  // DESTBLEND
    22,  // CULLMODE
    24,  // ALPHAREF
    25,  // ALPHAFUNC
    27,  // ALPHABLENDENABLE
    28,  // FOGENABLE
    52,  // STENCILENABLE
    137, // LIGHTING
    141, // COLORVERTEX
    161, // MULTISAMPLEANTIALIAS
    174, // SCISSORTESTENABLE
    176, // ANTIALIASEDLINEENABLE
};
constexpr int k_saved_rs_count = (int)(sizeof(k_saved_rs) / sizeof(k_saved_rs[0]));

struct state2d {
  bool valid = false;
  u32 fvf = 0;
  void* tex0 = nullptr;
  void* vs = nullptr;
  void* ps = nullptr;
  u32 rs[k_saved_rs_count] = {};
};

void state2d_save(void* dev, state2d* s) {
  *s = state2d();
  s->valid = true;
  void** vt = vtbl_of(dev);
  if (vt && vt[DEV_GetFVF])
    reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32*)>(vt[DEV_GetFVF])(dev,
                                                                        &s->fvf);
  dev_u32_out(dev, DEV_GetTexture, 0, &s->tex0);
  dev_out(dev, DEV_GetVertexShader, &s->vs);
  dev_out(dev, DEV_GetPixelShader, &s->ps);
  for (int i = 0; i < k_saved_rs_count; ++i) {
    if (vt && vt[DEV_GetRenderState])
      reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32*)>(
          vt[DEV_GetRenderState])(dev, k_saved_rs[i], &s->rs[i]);
  }
}

void state2d_setup(void* dev, u32 fvf, void* tex, int antialias) {
  dev_ptr(dev, DEV_SetVertexShader, nullptr);
  dev_ptr(dev, DEV_SetPixelShader, nullptr);
  struct rs { u32 state, value; };
  const rs setup[] = {
      {7, 0},    // ZENABLE off: RHW UI is not depth tested
      {8, 3},    // FILLMODE solid
      {9, 2},    // SHADEMODE gouraud (line feathering needs it)
      {14, 0},   // ZWRITEENABLE off
      {15, 1},   // ALPHATESTENABLE
      {19, 5},   // SRCBLEND srcalpha
      {20, 6},   // DESTBLEND invsrcalpha
      {22, 1},   // CULLMODE none
      {24, 0},   // ALPHAREF 0
      {25, 5},   // ALPHAFUNC greater
      {27, 1},   // ALPHABLENDENABLE
      {28, 0},   // FOGENABLE off
      {52, 0},   // STENCILENABLE off
      {137, 0},  // LIGHTING off
      {141, 1},  // COLORVERTEX on
      {161, antialias ? 1u : 0u},
      {174, 0},  // SCISSORTESTENABLE off (we clip quads ourselves)
      {176, antialias ? 1u : 0u},
  };
  for (const rs& r : setup) dev_u32_u32(dev, DEV_SetRenderState, r.state, r.value);
  dev_u32_ptr(dev, DEV_SetTexture, 0, tex);
  if (tex) {
    // D3DSAMP_MAGFILTER=5, MINFILTER=6, MIPFILTER=7; LINEAR=2, NONE=0.
    // The atlas has one level, so no mip filter.
    void** vt = vtbl_of(dev);
    if (vt && vt[DEV_SetSamplerState]) {
      auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, u32)>(
          vt[DEV_SetSamplerState]);
      fn(dev, 0, 5, 2);
      fn(dev, 0, 6, 2);
      fn(dev, 0, 7, 0);
    }
  }
  dev_u32(dev, DEV_SetFVF, fvf);
}

void state2d_restore(void* dev, state2d* s) {
  if (!s->valid) return;
  for (int i = 0; i < k_saved_rs_count; ++i)
    dev_u32_u32(dev, DEV_SetRenderState, k_saved_rs[i], s->rs[i]);
  dev_u32_ptr(dev, DEV_SetTexture, 0, s->tex0);
  dev_ptr(dev, DEV_SetVertexShader, s->vs);
  dev_ptr(dev, DEV_SetPixelShader, s->ps);
  dev_u32(dev, DEV_SetFVF, s->fvf);
  // The getters AddRef'd; the device holds its own reference again.
  com_release(s->tex0);
  com_release(s->vs);
  com_release(s->ps);
  *s = state2d();
}

// ---- glyph coverage (gdi_font8x16.h) --------------------------------------

// Code point -> the Latin-1 cell we actually have. Controls are blank,
// anything else missing (including everything above Latin-1) is '?', the
// same substitution the metrics advertise as tmDefaultChar.
int glyph_cell(u32 cp) {
  if (cp < 32 || (cp >= 127 && cp < 160)) return 32;
  if (cp > 255) return '?';
  if (trt_font8x16::kGlyphIndex[cp] == trt_font8x16::kGlyphMissing) return '?';
  return (int)cp;
}

float coverage_at(int cell, int x, int y) {
  const int g = trt_font8x16::kGlyphIndex[cell & 255];
  if (g == trt_font8x16::kGlyphMissing) return 0.0f;
  if (x < 0 || y < 0 || x >= trt_font8x16::kGlyphW || y >= trt_font8x16::kGlyphH)
    return 0.0f;
  return (float)trt_font8x16::kGlyphCoverage[g][y][x];
}

// Bilinear coverage at cell coordinates (fx in [0,8], fy in [0,16]),
// with the bold dilation and italic shear the descriptor asked for.
float sample_glyph(int cell, float fx, float fy, int bold, int italic) {
  if (italic) fx -= ((float)trt_font8x16::kGlyphH - fy) * 0.18f;
  auto bilinear = [&](float sx, float sy) {
    const float x = sx - 0.5f, y = sy - 0.5f;
    const int x0 = (int)floorf(x), y0 = (int)floorf(y);
    const float tx = x - (float)x0, ty = y - (float)y0;
    const float a = coverage_at(cell, x0, y0), b = coverage_at(cell, x0 + 1, y0);
    const float c = coverage_at(cell, x0, y0 + 1), d = coverage_at(cell, x0 + 1, y0 + 1);
    return (a * (1 - tx) + b * tx) * (1 - ty) + (c * (1 - tx) + d * tx) * ty;
  };
  float v = bilinear(fx, fy);
  if (bold) {
    // A real bold face is wider stems, not darker ones: dilate by most of
    // a source pixel in x (and a little in y) and keep the max.
    const float l = bilinear(fx - 0.8f, fy);
    const float r = bilinear(fx + 0.8f, fy);
    const float u = bilinear(fx, fy - 0.4f);
    if (l > v) v = l;
    if (r > v) v = r;
    if (u > v) v = u;
  }
  return v > 255.0f ? 255.0f : v;
}

// ============================================================================
// ID3DXFont (Wine font.c)
// ============================================================================

struct font_desc {
  i32 height = 0;
  u32 width = 0, weight = 0, mip_levels = 0;
  int italic = 0;
  u8 charset = 0, output_precision = 0, quality = 0, pitch_and_family = 0;
  u16 face[32] = {};
};

struct font_obj {
  const void* vtbl;
  u32 ref;
  void* dev;
  font_desc desc;
  int px_w;  // advance and cell width in pixels
  int px_h;  // cell height in pixels (tmHeight)
  void* atlas;       // device texture, 16x16 cells, created on first use
  int cell_w, cell_h;  // atlas cell size (raster size, capped)
  void* hdc;
  void* hfont;
};

int font_ascent(const font_obj* f) {
  return (f->px_h * trt_font8x16::kGlyphAscent + 8) / trt_font8x16::kGlyphH;
}

// Build (once) the 16x16 Latin-1 atlas as a real device texture. The
// raster cell is capped at 64 px tall: a 256 px font still measures and
// positions at 256 px, its glyphs are the 64 px coverage scaled up, which
// is all an 8x16 source can honestly give.
int font_ensure_atlas(font_obj* f) {
  if (f->atlas) return S_OK_;
  int ch = f->px_h > 64 ? 64 : f->px_h;
  if (ch < 1) ch = 1;
  int cw = (f->px_w * ch + f->px_h / 2) / (f->px_h ? f->px_h : 1);
  if (cw < 1) cw = 1;
  if (cw > 64) cw = 64;
  f->cell_w = cw;
  f->cell_h = ch;
  void* tex = nullptr;
  int hr = dev_create_texture(f->dev, (u32)(16 * cw), (u32)(16 * ch), 1, 0,
                              D3DFMT_A8R8G8B8_, D3DPOOL_MANAGED_, &tex);
  if (hr < 0 || !tex) return hr < 0 ? hr : D3DERR_INVALIDCALL_;

  // D3DLOCKED_RECT { INT Pitch; void* pBits; } -- pBits at +8 on x64.
  u8 lr[16] = {};
  void** vt = vtbl_of(tex);
  if (!vt || !vt[TEX_LockRect]) { com_release(tex); return D3DERR_INVALIDCALL_; }
  hr = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, void*, const void*, u32)>(
      vt[TEX_LockRect])(tex, 0, lr, nullptr, 0);
  const i32 pitch = *(i32*)lr;
  u8* bits = *(u8**)(lr + 8);
  if (hr < 0 || !bits || pitch < 16 * cw * 4) {
    com_release(tex);
    return D3DXERR_INVALIDDATA_;
  }
  const int bold = f->desc.weight >= 600;
  for (int cp = 0; cp < 256; ++cp) {
    const int cell = glyph_cell((u32)cp);
    const int ox = (cp & 15) * cw, oy = (cp >> 4) * ch;
    for (int y = 0; y < ch; ++y) {
      u8* row = bits + (size_t)(oy + y) * (size_t)pitch + (size_t)ox * 4;
      const float fy = ((float)y + 0.5f) * (float)trt_font8x16::kGlyphH / (float)ch;
      for (int x = 0; x < cw; ++x) {
        const float fx = ((float)x + 0.5f) * (float)trt_font8x16::kGlyphW / (float)cw;
        const float cov = sample_glyph(cell, fx, fy, bold, f->desc.italic);
        // White with coverage in alpha; the diffuse colour tints it.
        row[x * 4 + 0] = 255;  // B
        row[x * 4 + 1] = 255;  // G
        row[x * 4 + 2] = 255;  // R
        row[x * 4 + 3] = (u8)(cov + 0.5f);
      }
    }
  }
  if (vt[TEX_UnlockRect])
    reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32)>(vt[TEX_UnlockRect])(tex, 0);
  f->atlas = tex;
  return S_OK_;
}

// ---- text layout -----------------------------------------------------------
// Wine lays out through GDI + Uniscribe (read_line / word_break /
// compute_rect in font.c). The face here is monospace Latin-1, so the same
// decisions are made directly: prefix handling, tabs, hard lines, word
// wrap with a hard break for a word that cannot fit, alignment, clipping.

struct text_line {
  std::vector<u16> chars;
  int width = 0;
};

std::vector<u16> text_prepare(const u16* s, int count, u32 format) {
  std::vector<u16> out;
  for (int i = 0; i < count; ++i) {
    u16 c = s[i];
    if (c >= 0xD800 && c <= 0xDFFF) {  // surrogate: one '?' per pair
      if (c <= 0xDBFF && i + 1 < count && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) ++i;
      out.push_back('?');
      continue;
    }
    if (c == '\r') continue;
    if (c == '&' && !(format & DT_NOPREFIX_) && i + 1 < count) {
      // "&x" underlines x (we draw x, no underline rule), "&&" is a
      // literal ampersand. Either way the marker itself is not drawn.
      if (s[i + 1] == '&') { out.push_back('&'); ++i; }
      continue;
    }
    if (c == '\t') {
      const int n = (format & DT_EXPANDTABS_) ? 4 : 1;
      for (int k = 0; k < n; ++k) out.push_back(' ');
      continue;
    }
    if (c == '\n' && (format & DT_SINGLELINE_)) c = ' ';
    out.push_back(c);
  }
  return out;
}

void wrap_paragraph(const font_obj* f, const std::vector<u16>& p, int width,
                    u32 format, std::vector<text_line>* lines) {
  const bool wrap = (format & DT_WORDBREAK_) && !(format & DT_SINGLELINE_) &&
                    width > 0;
  if (!wrap || p.empty()) {
    text_line l;
    l.chars = p;
    l.width = (int)p.size() * f->px_w;
    lines->push_back(l);
    return;
  }
  int max_chars = width / f->px_w;
  if (max_chars < 1) max_chars = 1;
  size_t i = 0;
  while (i < p.size()) {
    size_t take = p.size() - i;
    size_t next = p.size();
    if (take > (size_t)max_chars) {
      // Break at the last space that fits; a word longer than the line is
      // hard-broken, which is what Wine's word_break falls back to.
      size_t br = 0;
      for (size_t k = 0; k <= (size_t)max_chars && i + k < p.size(); ++k)
        if (p[i + k] == ' ') br = k;
      if (br > 0) {
        take = br;
        next = i + br + 1;  // the break space itself is consumed
      } else {
        take = (size_t)max_chars;
        next = i + take;
      }
    }
    text_line l;
    l.chars.assign(p.begin() + (long)i, p.begin() + (long)(i + take));
    while (!l.chars.empty() && l.chars.back() == ' ') l.chars.pop_back();
    l.width = (int)l.chars.size() * f->px_w;
    lines->push_back(l);
    i = next;
    while (i < p.size() && p[i] == ' ' && next != p.size()) ++i;
  }
}

std::vector<text_line> text_layout(const font_obj* f, const u16* s, int count,
                                   int width, u32 format) {
  const std::vector<u16> prepared = text_prepare(s, count, format);
  std::vector<text_line> lines;
  std::vector<u16> para;
  for (size_t i = 0; i <= prepared.size(); ++i) {
    if (i == prepared.size() || prepared[i] == '\n') {
      // A trailing newline does not add an empty last line.
      if (i == prepared.size() && para.empty() && !lines.empty()) break;
      wrap_paragraph(f, para, width, format, &lines);
      para.clear();
    } else {
      para.push_back(prepared[i]);
    }
  }
  if (lines.empty()) lines.push_back(text_line());
  return lines;
}

struct vert_text {
  float x, y, z, rhw;
  u32 color;
  float u, v;
};

// One glyph quad, clipped to the clip rect (in pixels) when one is given,
// with the UVs moved by the same fraction so clipping cuts the glyph
// rather than squashing it.
void push_glyph(std::vector<vert_text>* verts, float x, float y, float w,
                float h, float u0, float v0, float u1, float v1, u32 color,
                const i32* clip) {
  float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
  if (clip && (x1 <= (float)clip[0] || x0 >= (float)clip[2] ||
               y1 <= (float)clip[1] || y0 >= (float)clip[3]))
    return;
  if (clip) {
    if (x0 < (float)clip[0]) { u0 += (u1 - u0) * ((float)clip[0] - x0) / (x1 - x0); x0 = (float)clip[0]; }
    if (x1 > (float)clip[2]) { u1 -= (u1 - u0) * (x1 - (float)clip[2]) / (x1 - x0); x1 = (float)clip[2]; }
    if (y0 < (float)clip[1]) { v0 += (v1 - v0) * ((float)clip[1] - y0) / (y1 - y0); y0 = (float)clip[1]; }
    if (y1 > (float)clip[3]) { v1 -= (v1 - v0) * (y1 - (float)clip[3]) / (y1 - y0); y1 = (float)clip[3]; }
  }
  if (x1 <= x0 || y1 <= y0) return;
  const vert_text q[6] = {
      {x0, y0, 0.0f, 1.0f, color, u0, v0}, {x1, y0, 0.0f, 1.0f, color, u1, v0},
      {x1, y1, 0.0f, 1.0f, color, u1, v1}, {x0, y0, 0.0f, 1.0f, color, u0, v0},
      {x1, y1, 0.0f, 1.0f, color, u1, v1}, {x0, y1, 0.0f, 1.0f, color, u0, v1},
  };
  verts->insert(verts->end(), q, q + 6);
}

// Wine's DrawTextW shape: DT_CALCRECT measures into the rect and draws
// nothing; otherwise glyphs are drawn line by line and the height drawn
// is returned. The sprite argument is accepted and ignored: the bridge
// sprite batches bare texture handles from its own registry and drops COM
// textures (bridge_d3dx9.cpp dxs_Draw), so delegating would draw nothing.
// Drawing directly loses a sprite transform a game may have set, which the
// bridge sprite does not apply either.
int font_draw_text(font_obj* f, const u16* s, int count, i32* rect, u32 format,
                   u32 color) {
  if (!s) return 0;
  if (count < 0) {
    count = 0;
    while (s[count]) ++count;
  }
  if (!count) return 0;
  if (format & DT_CALCRECT_) format |= DT_NOCLIP_;
  if (format & DT_SINGLELINE_) format &= ~DT_WORDBREAK_;

  i32 local[4] = {0, 0, 0, 0};
  if (!rect) {
    rect = local;
    format |= DT_NOCLIP_;
  }
  const i32 top0 = rect[1];
  const int avail_w = (int)(rect[2] - rect[0]);
  const std::vector<text_line> lines = text_layout(f, s, count, avail_w, format);
  int max_w = 0;
  for (const text_line& l : lines) if (l.width > max_w) max_w = l.width;
  const int total_h = (int)lines.size() * f->px_h;

  if (format & DT_CALCRECT_) {
    // Wine compute_rect: alignment decides which edges move. With
    // DT_WORDBREAK the caller gave the width, so it stays.
    if (!(format & DT_WORDBREAK_) || avail_w <= 0) {
      if (format & DT_CENTER_) {
        rect[0] += (avail_w - max_w) / 2;
        rect[2] = rect[0] + max_w;
      } else if (format & DT_RIGHT_) {
        rect[0] = rect[2] - max_w;
      } else {
        rect[2] = rect[0] + max_w;
      }
    }
    if (format & DT_VCENTER_) {
      rect[1] += ((int)(rect[3] - rect[1]) - total_h) / 2;
      rect[3] = rect[1] + total_h;
    } else if (format & DT_BOTTOM_) {
      rect[1] = rect[3] - total_h;
    } else {
      rect[3] = rect[1] + total_h;
    }
    return (int)(rect[3] - top0);
  }

  if (font_ensure_atlas(f) < 0) return 0;
  int y = (int)rect[1];
  if (format & DT_VCENTER_) y += ((int)(rect[3] - rect[1]) - total_h) / 2;
  else if (format & DT_BOTTOM_) y = (int)rect[3] - total_h;

  const i32* clip = (format & DT_NOCLIP_) ? nullptr : rect;
  std::vector<vert_text> verts;
  int drawn_h = 0;
  for (const text_line& l : lines) {
    int x = (int)rect[0];
    if (format & DT_CENTER_) x = (int)(rect[0] + rect[2] - l.width) / 2;
    else if (format & DT_RIGHT_) x = (int)rect[2] - l.width;
    for (size_t i = 0; i < l.chars.size(); ++i) {
      const int cp = glyph_cell(l.chars[i]);
      if (cp != 32) {
        const float u0 = (float)(cp & 15) / 16.0f, v0 = (float)(cp >> 4) / 16.0f;
        push_glyph(&verts, (float)(x + (int)i * f->px_w), (float)y,
                   (float)f->px_w, (float)f->px_h, u0, v0, u0 + 1.0f / 16.0f,
                   v0 + 1.0f / 16.0f, color, clip);
      }
    }
    y += f->px_h;
    drawn_h += f->px_h;
    if (!(format & DT_NOCLIP_) && y > (int)rect[3]) break;  // Wine's rule
  }
  if (!verts.empty()) {
    state2d saved;
    state2d_save(f->dev, &saved);
    state2d_setup(f->dev, FVF_TEXT, f->atlas, 0);
    dev_draw_up(f->dev, (u32)(verts.size() / 3), verts.data(),
                (u32)sizeof(vert_text));
    state2d_restore(f->dev, &saved);
  }
  return drawn_h;
}

// ---- ID3DXFont methods (d3dx9core.h order, 18 slots) ----------------------

int TRT_GUEST_ABI font_QI(void* self, const void* riid, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  if (guid_eq(riid, IID_ID3DXFont_) || guid_eq(riid, IID_IUnknown_)) {
    ++((font_obj*)self)->ref;
    *out = self;
    return S_OK_;
  }
  *out = nullptr;
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI font_AR(void* self) { return ++((font_obj*)self)->ref; }
u32 TRT_GUEST_ABI font_Rel(void* self) {
  font_obj* f = (font_obj*)self;
  if (f->ref) --f->ref;
  if (f->ref) return f->ref;
  com_release(f->atlas);
  if (f->hdc) trt_DeleteDC(f->hdc);
  if (f->hfont) trt_DeleteObject(f->hfont);
  com_release(f->dev);
  delete f;
  return 0;
}
int TRT_GUEST_ABI font_GetDevice(void* self, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  font_obj* f = (font_obj*)self;
  com_addref(f->dev);
  *out = f->dev;
  return S_OK_;
}

// D3DXFONT_DESCA/W share everything up to FaceName at +24.
void desc_write_common(const font_desc& d, u8* p) {
  memcpy(p + 0, &d.height, 4);
  memcpy(p + 4, &d.width, 4);
  memcpy(p + 8, &d.weight, 4);
  memcpy(p + 12, &d.mip_levels, 4);
  memcpy(p + 16, &d.italic, 4);
  p[20] = d.charset;
  p[21] = d.output_precision;
  p[22] = d.quality;
  p[23] = d.pitch_and_family;
}
int TRT_GUEST_ABI font_GetDescA(void* self, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  font_obj* f = (font_obj*)self;
  u8* p = (u8*)desc;
  memset(p, 0, 24 + 32);
  desc_write_common(f->desc, p);
  for (int i = 0; i < 32 && f->desc.face[i]; ++i)
    p[24 + i] = f->desc.face[i] < 256 ? (u8)f->desc.face[i] : (u8)'?';
  return S_OK_;
}
int TRT_GUEST_ABI font_GetDescW(void* self, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  font_obj* f = (font_obj*)self;
  u8* p = (u8*)desc;
  memset(p, 0, 24 + 64);
  desc_write_common(f->desc, p);
  memcpy(p + 24, f->desc.face, 64);
  return S_OK_;
}

// TEXTMETRIC: 11 LONGs, then first/last/default/break (BYTEs in A, WCHARs
// in W), then 5 BYTEs. The numbers describe the face that is really drawn.
int font_metrics(font_obj* f, u8* p, int wide) {
  if (!p) return 0;
  memset(p, 0, wide ? 60 : 56);
  const int ascent = font_ascent(f);
  const i32 v[11] = {f->px_h,
                     ascent,
                     f->px_h - ascent,
                     f->px_h / 8,  // internal leading
                     0,            // external leading
                     f->px_w,
                     f->px_w,  // monospace: average == maximum
                     f->desc.weight ? (i32)f->desc.weight : 400,
                     0,
                     96,
                     96};
  memcpy(p, v, sizeof(v));
  u8* tail;
  if (wide) {
    const u16 chars[4] = {32, 255, '?', 32};
    memcpy(p + 44, chars, 8);
    tail = p + 52;
  } else {
    p[44] = 32; p[45] = 255; p[46] = '?'; p[47] = 32;
    tail = p + 48;
  }
  tail[0] = f->desc.italic ? 1 : 0;
  tail[1] = 0;  // underlined
  tail[2] = 0;  // struck out
  tail[3] = f->desc.pitch_and_family;
  tail[4] = f->desc.charset;
  return 1;
}
int TRT_GUEST_ABI font_GetTextMetricsA(void* self, void* m) {
  return font_metrics((font_obj*)self, (u8*)m, 0);
}
int TRT_GUEST_ABI font_GetTextMetricsW(void* self, void* m) {
  return font_metrics((font_obj*)self, (u8*)m, 1);
}
void* TRT_GUEST_ABI font_GetDC(void* self) { return ((font_obj*)self)->hdc; }

// Glyph indices here are code points (the atlas is indexed by them), so
// PreloadGlyphs and PreloadCharacters cover the same set. Preloading is
// real work -- the whole atlas is rasterised -- it is just not incremental.
int TRT_GUEST_ABI font_GetGlyphData(void* self, u32 glyph, void** texture,
                                    void* black_box, void* cell_inc) {
  font_obj* f = (font_obj*)self;
  const int hr = font_ensure_atlas(f);
  if (hr < 0) return hr;
  const int cp = glyph_cell(glyph);
  if (black_box) {
    i32* r = (i32*)black_box;
    r[0] = (cp & 15) * f->cell_w;
    r[1] = (cp >> 4) * f->cell_h;
    r[2] = r[0] + f->cell_w;
    r[3] = r[1] + f->cell_h;
  }
  if (cell_inc) {
    // Wine's cell_inc is the offset of the black box inside the cell; the
    // box here is the whole cell, so the offset is zero.
    i32* pt = (i32*)cell_inc;
    pt[0] = 0;
    pt[1] = 0;
  }
  if (texture) {
    com_addref(f->atlas);
    *texture = f->atlas;
  }
  return S_OK_;
}
int TRT_GUEST_ABI font_PreloadCharacters(void* self, u32 first, u32 last) {
  if (last < first) return S_OK_;  // Wine font.c
  return font_ensure_atlas((font_obj*)self);
}
int TRT_GUEST_ABI font_PreloadGlyphs(void* self, u32 first, u32 last) {
  if (last < first) return S_OK_;
  return font_ensure_atlas((font_obj*)self);
}
int TRT_GUEST_ABI font_PreloadTextA(void* self, const char* s, int count) {
  if (!s && !count) return S_OK_;  // Wine font.c
  if (!s) return D3DERR_INVALIDCALL_;
  return font_ensure_atlas((font_obj*)self);
}
int TRT_GUEST_ABI font_PreloadTextW(void* self, const u16* s, int count) {
  if (!s && !count) return S_OK_;
  if (!s) return D3DERR_INVALIDCALL_;
  return font_ensure_atlas((font_obj*)self);
}
int TRT_GUEST_ABI font_DrawTextA(void* self, void* sprite, const char* s,
                                 int count, void* rect, u32 format, u32 color) {
  (void)sprite;
  if (!s || !count) return 0;  // Wine font.c
  if (count < 0) count = (int)strlen(s);
  std::vector<u16> w((size_t)count);
  for (int i = 0; i < count; ++i) w[(size_t)i] = (u8)s[i];
  return font_draw_text((font_obj*)self, w.data(), count, (i32*)rect, format,
                        color);
}
int TRT_GUEST_ABI font_DrawTextW(void* self, void* sprite, const u16* s,
                                 int count, void* rect, u32 format, u32 color) {
  (void)sprite;
  return font_draw_text((font_obj*)self, s, count, (i32*)rect, format, color);
}
int TRT_GUEST_ABI font_OnLostDevice(void* self) {
  font_obj* f = (font_obj*)self;
  com_release(f->atlas);
  f->atlas = nullptr;
  return S_OK_;
}
int TRT_GUEST_ABI font_OnResetDevice(void* self) {
  return font_ensure_atlas((font_obj*)self);
}

const void* k_font_vtbl[18] = {
    (const void*)&font_QI,               // 0
    (const void*)&font_AR,               // 1
    (const void*)&font_Rel,              // 2
    (const void*)&font_GetDevice,        // 3
    (const void*)&font_GetDescA,         // 4
    (const void*)&font_GetDescW,         // 5
    (const void*)&font_GetTextMetricsA,  // 6
    (const void*)&font_GetTextMetricsW,  // 7
    (const void*)&font_GetDC,            // 8
    (const void*)&font_GetGlyphData,     // 9
    (const void*)&font_PreloadCharacters,  // 10
    (const void*)&font_PreloadGlyphs,    // 11
    (const void*)&font_PreloadTextA,     // 12
    (const void*)&font_PreloadTextW,     // 13
    (const void*)&font_DrawTextA,        // 14
    (const void*)&font_DrawTextW,        // 15
    (const void*)&font_OnLostDevice,     // 16
    (const void*)&font_OnResetDevice,    // 17
};

int font_create(void* dev, const font_desc& d, void** out) {
  font_obj* f = new font_obj();
  f->vtbl = k_font_vtbl;
  f->ref = 1;
  f->dev = dev;
  f->desc = d;
  // GDI: height 0 is a default size, negative is the character height and
  // positive the cell height. With one 8x16 source both are taken as the
  // cell height; width 0 asks for the face's own aspect (8:16).
  int h = d.height < 0 ? -(int)d.height : (int)d.height;
  if (!h) h = 16;
  if (h > 256) h = 256;
  int w = d.width ? (int)d.width : (h + 1) / 2;
  if (w < 1) w = 1;
  if (w > 256) w = 256;
  f->px_h = h;
  f->px_w = w;
  f->atlas = nullptr;
  f->cell_w = f->cell_h = 0;
  f->hdc = trt_CreateCompatibleDC(nullptr);
  f->hfont = trt_CreateFontW(d.height, (int)d.width, 0, 0, (int)d.weight,
                             d.italic ? 1u : 0u, 0, 0, d.charset,
                             d.output_precision, 0, d.quality,
                             d.pitch_and_family, d.face);
  if (f->hdc && f->hfont) trt_SelectObject(f->hdc, f->hfont);
  com_addref(dev);
  *out = f;
  return S_OK_;
}

font_desc desc_read_common(const u8* p) {
  font_desc d;
  memcpy(&d.height, p + 0, 4);
  memcpy(&d.width, p + 4, 4);
  memcpy(&d.weight, p + 8, 4);
  memcpy(&d.mip_levels, p + 12, 4);
  memcpy(&d.italic, p + 16, 4);
  d.charset = p[20];
  d.output_precision = p[21];
  d.quality = p[22];
  d.pitch_and_family = p[23];
  return d;
}

// ============================================================================
// ID3DXLine (Wine line.c, whose Draw/DrawTransform/pattern/antialias are
// E_NOTIMPL stubs; the geometry below is what those stubs stand in for)
// ============================================================================

struct line_obj {
  const void* vtbl;
  u32 ref;
  void* dev;
  float width;
  u32 pattern;
  float pattern_scale;
  int antialias;
  int gl_lines;
  int begun;
  state2d saved;
};

struct vert_line {
  float x, y, z, rhw;
  u32 color;
};
struct pt3 {
  float x, y, z;
  int valid;
};

void push_tri(std::vector<vert_line>* v, pt3 a, pt3 b, pt3 c, u32 ca, u32 cb,
              u32 cc) {
  const vert_line t[3] = {{a.x, a.y, a.z, 1.0f, ca},
                          {b.x, b.y, b.z, 1.0f, cb},
                          {c.x, c.y, c.z, 1.0f, cc}};
  v->insert(v->end(), t, t + 3);
}
void push_quad(std::vector<vert_line>* v, pt3 a, pt3 b, pt3 c, pt3 d, u32 ca,
               u32 cb, u32 cc, u32 cd) {
  push_tri(v, a, b, c, ca, cb, cc);
  push_tri(v, a, c, d, ca, cc, cd);
}

// One solid piece of a segment: a width-wide ribbon, plus a one-pixel
// alpha feather on each side when antialiasing is on (the ribbon is
// narrowed by the feather so the covered width stays the width asked for).
void push_segment(std::vector<vert_line>* v, pt3 a, pt3 b, float width,
                  u32 color, int antialias) {
  const float dx = b.x - a.x, dy = b.y - a.y;
  const float len = sqrtf(dx * dx + dy * dy);
  if (len < 1e-6f) return;
  const float nx = -dy / len, ny = dx / len;
  float half = width * 0.5f;
  float feather = 0.0f;
  if (antialias && width > 1.0f) {
    feather = 0.5f;
    half -= feather;
  } else if (antialias) {
    feather = 0.5f;  // a 1px line still gets soft edges, slightly wider
  }
  auto off = [&](pt3 p, float d) {
    return pt3{p.x + nx * d, p.y + ny * d, p.z, 1};
  };
  push_quad(v, off(a, half), off(b, half), off(b, -half), off(a, -half), color,
            color, color, color);
  if (feather > 0.0f) {
    const u32 clear = color & 0x00FFFFFFu;
    push_quad(v, off(a, half + feather), off(b, half + feather), off(b, half),
              off(a, half), clear, clear, color, color);
    push_quad(v, off(a, -half), off(b, -half), off(b, -half - feather),
              off(a, -half - feather), color, color, clear, clear);
  }
}

// A strip of screen-space points. The 32-bit pattern is walked along the
// whole strip (distance does not restart at each vertex, so dashes stay
// even through a corner), one bit per pattern_scale pixels, most
// significant bit first. Solid strips get a round join at every interior
// vertex so a corner has no notch; dashed ones do not, since a join disc
// would fill a gap the pattern asked for.
int line_draw_points(line_obj* l, const std::vector<pt3>& pts, u32 color) {
  if (pts.size() < 2) return D3DERR_INVALIDCALL_;
  std::vector<vert_line> verts;
  const int solid = l->pattern == 0xFFFFFFFFu;
  double travelled = 0.0;
  for (size_t i = 0; i + 1 < pts.size(); ++i) {
    const pt3 a = pts[i], b = pts[i + 1];
    if (!a.valid || !b.valid) continue;
    const float dx = b.x - a.x, dy = b.y - a.y;
    const double len = sqrt((double)dx * dx + (double)dy * dy);
    if (len < 1e-6) continue;
    if (solid) {
      push_segment(&verts, a, b, l->width, color, l->antialias);
    } else if (l->pattern != 0) {
      const double bit = l->pattern_scale > 0.0f ? (double)l->pattern_scale : 1.0;
      double t = 0.0;
      while (t < len) {
        const double pos = travelled + t;
        const long idx = (long)floor(pos / bit);
        double end = (double)(idx + 1) * bit - travelled;
        if (end > len) end = len;
        if (end <= t) end = len;  // float dust: never spin
        if (l->pattern & (0x80000000u >> (unsigned)(idx & 31))) {
          auto at = [&](double d) {
            const float k = (float)(d / len);
            return pt3{a.x + dx * k, a.y + dy * k, a.z + (b.z - a.z) * k, 1};
          };
          push_segment(&verts, at(t), at(end), l->width, color, l->antialias);
        }
        t = end;
      }
    }
    travelled += len;
  }
  if (solid) {
    const float r = l->width * 0.5f;
    for (size_t i = 1; i + 1 < pts.size(); ++i) {
      if (!pts[i].valid || !pts[i - 1].valid || !pts[i + 1].valid) continue;
      for (int k = 0; k < 12; ++k) {
        const float a0 = (float)k * 0.5235988f, a1 = (float)(k + 1) * 0.5235988f;
        push_tri(&verts, pts[i],
                 pt3{pts[i].x + cosf(a0) * r, pts[i].y + sinf(a0) * r, pts[i].z, 1},
                 pt3{pts[i].x + cosf(a1) * r, pts[i].y + sinf(a1) * r, pts[i].z, 1},
                 color, color, color);
      }
    }
  }
  if (verts.empty()) return S_OK_;  // e.g. an all-zero pattern: nothing drawn
  if (l->begun) {
    return dev_draw_up(l->dev, (u32)(verts.size() / 3), verts.data(),
                       (u32)sizeof(vert_line));
  }
  // D3DX wants Begin first; drawing anyway with our own saved state is
  // kinder than dropping a game's lines, and leaves no state behind.
  state2d saved;
  state2d_save(l->dev, &saved);
  state2d_setup(l->dev, FVF_LINE, nullptr, l->antialias);
  const int hr = dev_draw_up(l->dev, (u32)(verts.size() / 3), verts.data(),
                             (u32)sizeof(vert_line));
  state2d_restore(l->dev, &saved);
  return hr;
}

int TRT_GUEST_ABI line_QI(void* self, const void* riid, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  if (guid_eq(riid, IID_ID3DXLine_) || guid_eq(riid, IID_IUnknown_)) {
    ++((line_obj*)self)->ref;
    *out = self;
    return S_OK_;
  }
  *out = nullptr;
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI line_AR(void* self) { return ++((line_obj*)self)->ref; }
u32 TRT_GUEST_ABI line_Rel(void* self) {
  line_obj* l = (line_obj*)self;
  if (l->ref) --l->ref;
  if (l->ref) return l->ref;
  if (l->begun) state2d_restore(l->dev, &l->saved);
  com_release(l->dev);
  delete l;
  return 0;
}
int TRT_GUEST_ABI line_GetDevice(void* self, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  line_obj* l = (line_obj*)self;
  com_addref(l->dev);
  *out = l->dev;
  return S_OK_;
}
// Wine's Begin captures a state block and installs an ortho projection over
// the viewport. The vertices here are already RHW screen space, so the
// projection would be a no-op; the state capture and the render states
// Wine sets (lighting and fog off, alpha blending on) are the same.
int TRT_GUEST_ABI line_Begin(void* self) {
  line_obj* l = (line_obj*)self;
  if (l->begun) return D3DERR_INVALIDCALL_;  // Wine line.c
  state2d_save(l->dev, &l->saved);
  state2d_setup(l->dev, FVF_LINE, nullptr, l->antialias);
  l->begun = 1;
  return S_OK_;
}
int TRT_GUEST_ABI line_Draw(void* self, const float* points, u32 count,
                            u32 color) {
  if (!points || count < 2) return D3DERR_INVALIDCALL_;
  std::vector<pt3> pts(count);
  for (u32 i = 0; i < count; ++i)
    pts[i] = pt3{points[i * 2], points[i * 2 + 1], 0.0f, 1};
  return line_draw_points((line_obj*)self, pts, color);
}
int TRT_GUEST_ABI line_DrawTransform(void* self, const float* points, u32 count,
                                     const float* m, u32 color) {
  line_obj* l = (line_obj*)self;
  if (!points || !m || count < 2) return D3DERR_INVALIDCALL_;
  // D3DVIEWPORT9 { X, Y, Width, Height, MinZ, MaxZ }
  u8 vp[24] = {};
  if (dev_ptr(l->dev, DEV_GetViewport, vp) < 0) return D3DERR_INVALIDCALL_;
  const u32* v = (const u32*)vp;
  const float vx = (float)v[0], vy = (float)v[1];
  const float vw = v[2] ? (float)v[2] : 1280.0f;
  const float vh = v[3] ? (float)v[3] : 720.0f;
  std::vector<pt3> pts(count);
  for (u32 i = 0; i < count; ++i) {
    const float x = points[i * 3], y = points[i * 3 + 1], z = points[i * 3 + 2];
    // D3DXMATRIX is row-major and D3DX transforms row vectors.
    const float cx = x * m[0] + y * m[4] + z * m[8] + m[12];
    const float cy = x * m[1] + y * m[5] + z * m[9] + m[13];
    const float cz = x * m[2] + y * m[6] + z * m[10] + m[14];
    const float cw = x * m[3] + y * m[7] + z * m[11] + m[15];
    if (cw <= 1e-6f) {
      // Behind the eye: the segments touching it are dropped rather than
      // mirrored across the screen. Real clipping would cut them at the
      // near plane; that is the limit here.
      pts[i] = pt3{0, 0, 0, 0};
      continue;
    }
    pts[i] = pt3{vx + (cx / cw + 1.0f) * 0.5f * vw,
                 vy + (1.0f - cy / cw) * 0.5f * vh, cz / cw, 1};
  }
  return line_draw_points(l, pts, color);
}
int TRT_GUEST_ABI line_SetPattern(void* self, u32 pattern) {
  ((line_obj*)self)->pattern = pattern;
  return S_OK_;
}
u32 TRT_GUEST_ABI line_GetPattern(void* self) { return ((line_obj*)self)->pattern; }
int TRT_GUEST_ABI line_SetPatternScale(void* self, float scale) {
  if (!(scale > 0.0f)) return D3DERR_INVALIDCALL_;
  ((line_obj*)self)->pattern_scale = scale;
  return S_OK_;
}
float TRT_GUEST_ABI line_GetPatternScale(void* self) {
  return ((line_obj*)self)->pattern_scale;
}
int TRT_GUEST_ABI line_SetWidth(void* self, float width) {
  if (!(width > 0.0f)) return D3DERR_INVALIDCALL_;  // Wine line.c
  ((line_obj*)self)->width = width;
  return S_OK_;
}
float TRT_GUEST_ABI line_GetWidth(void* self) { return ((line_obj*)self)->width; }
int TRT_GUEST_ABI line_SetAntialias(void* self, int aa) {
  line_obj* l = (line_obj*)self;
  l->antialias = aa ? 1 : 0;
  if (l->begun) {
    dev_u32_u32(l->dev, DEV_SetRenderState, 176, l->antialias ? 1u : 0u);
    dev_u32_u32(l->dev, DEV_SetRenderState, 161, l->antialias ? 1u : 0u);
  }
  return S_OK_;
}
int TRT_GUEST_ABI line_GetAntialias(void* self) { return ((line_obj*)self)->antialias; }
// GL lines only change how a pattern is anchored in D3DX (OpenGL's stipple
// rules); the state is kept and reported, the pattern walk above is the
// Direct3D one either way.
int TRT_GUEST_ABI line_SetGLLines(void* self, int gl) {
  ((line_obj*)self)->gl_lines = gl ? 1 : 0;
  return S_OK_;
}
int TRT_GUEST_ABI line_GetGLLines(void* self) { return ((line_obj*)self)->gl_lines; }
int TRT_GUEST_ABI line_End(void* self) {
  line_obj* l = (line_obj*)self;
  if (!l->begun) return D3DERR_INVALIDCALL_;  // Wine line.c
  state2d_restore(l->dev, &l->saved);
  l->begun = 0;
  return S_OK_;
}
int TRT_GUEST_ABI line_OnLostDevice(void* self) {
  line_obj* l = (line_obj*)self;
  if (l->begun) { state2d_restore(l->dev, &l->saved); l->begun = 0; }
  return S_OK_;  // no device resources are held between draws
}
int TRT_GUEST_ABI line_OnResetDevice(void*) { return S_OK_; }

const void* k_line_vtbl[20] = {
    (const void*)&line_QI,              // 0
    (const void*)&line_AR,              // 1
    (const void*)&line_Rel,             // 2
    (const void*)&line_GetDevice,       // 3
    (const void*)&line_Begin,           // 4
    (const void*)&line_Draw,            // 5
    (const void*)&line_DrawTransform,   // 6
    (const void*)&line_SetPattern,      // 7
    (const void*)&line_GetPattern,      // 8
    (const void*)&line_SetPatternScale, // 9
    (const void*)&line_GetPatternScale, // 10
    (const void*)&line_SetWidth,        // 11
    (const void*)&line_GetWidth,        // 12
    (const void*)&line_SetAntialias,    // 13
    (const void*)&line_GetAntialias,    // 14
    (const void*)&line_SetGLLines,      // 15
    (const void*)&line_GetGLLines,      // 16
    (const void*)&line_End,             // 17
    (const void*)&line_OnLostDevice,    // 18
    (const void*)&line_OnResetDevice,   // 19
};

// ============================================================================
// ID3DXRenderToSurface / ID3DXRenderToEnvMap (Wine render.c)
// ============================================================================
// Wine sizes its saved render-target array from caps.NumSimultaneousRTs;
// the bridge device has four target slots and answers GetRenderTarget for
// each, so four is the number that matters here.
//
// Bridge limit, stated plainly: the host hook is
// set_render_target(slot, handle) with no subresource, so when a cube face
// surface is bound the host sees the cube texture's handle and not which
// face. The COM-level state (which surface is bound, what is restored) is
// exact; per-face host rendering needs a subresource in that hook.

struct device_state {
  u8 viewport[24] = {};
  void* targets[4] = {};
  void* depth_stencil = nullptr;
  int captured = 0;
};

void device_state_capture(void* dev, device_state* s) {
  *s = device_state();
  s->captured = 1;
  dev_ptr(dev, DEV_GetViewport, s->viewport);
  for (u32 i = 0; i < 4; ++i) {
    if (dev_u32_out(dev, DEV_GetRenderTarget, i, &s->targets[i]) < 0)
      s->targets[i] = nullptr;
  }
  if (dev_out(dev, DEV_GetDepthStencilSurface, &s->depth_stencil) < 0)
    s->depth_stencil = nullptr;
}
void device_state_restore(void* dev, device_state* s) {
  if (!s->captured) return;
  for (u32 i = 0; i < 4; ++i) {
    dev_u32_ptr(dev, DEV_SetRenderTarget, i, s->targets[i]);
    com_release(s->targets[i]);
  }
  dev_ptr(dev, DEV_SetDepthStencilSurface, s->depth_stencil);
  com_release(s->depth_stencil);
  dev_ptr(dev, DEV_SetViewport, s->viewport);
  *s = device_state();
}

// D3DSURFACE_DESC: Format, Type, Usage, Pool, MultiSampleType,
// MultiSampleQuality, Width, Height.
int surface_desc(void* surf, u32 d[8]) {
  void** vt = vtbl_of(surf);
  if (!vt || !vt[SURF_GetDesc]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, void*)>(vt[SURF_GetDesc])(
      surf, d);
}
int texture_level_desc(void* tex, u32 level, u32 d[8]) {
  void** vt = vtbl_of(tex);
  if (!vt || !vt[TEX_GetLevelDesc]) return D3DERR_INVALIDCALL_;
  return reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, void*)>(
      vt[TEX_GetLevelDesc])(tex, level, d);
}

struct rts_obj {
  const void* vtbl;
  u32 ref;
  void* dev;
  u32 width, height, format;
  int depth_stencil_wanted;
  u32 depth_stencil_format;
  void* dst_surface;
  void* render_target;  // temporary, when the destination is not an RT
  void* depth_stencil;
  device_state previous;
};

int TRT_GUEST_ABI rts_QI(void* self, const void* riid, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  if (guid_eq(riid, IID_ID3DXRenderToSurface_) || guid_eq(riid, IID_IUnknown_)) {
    ++((rts_obj*)self)->ref;
    *out = self;
    return S_OK_;
  }
  *out = nullptr;
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI rts_AR(void* self) { return ++((rts_obj*)self)->ref; }
u32 TRT_GUEST_ABI rts_Rel(void* self) {
  rts_obj* r = (rts_obj*)self;
  if (r->ref) --r->ref;
  if (r->ref) return r->ref;
  com_release(r->dst_surface);
  com_release(r->render_target);
  com_release(r->depth_stencil);
  device_state_restore(r->dev, &r->previous);
  com_release(r->dev);
  delete r;
  return 0;
}
int TRT_GUEST_ABI rts_GetDevice(void* self, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  rts_obj* r = (rts_obj*)self;
  com_addref(r->dev);
  *out = r->dev;
  return S_OK_;
}
int TRT_GUEST_ABI rts_GetDesc(void* self, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  rts_obj* r = (rts_obj*)self;
  u32* d = (u32*)desc;  // D3DXRTS_DESC
  d[0] = r->width;
  d[1] = r->height;
  d[2] = r->format;
  d[3] = r->depth_stencil_wanted ? 1u : 0u;
  d[4] = r->depth_stencil_format;
  return S_OK_;
}
int TRT_GUEST_ABI rts_BeginScene(void* self, void* surface,
                                 const void* viewport) {
  rts_obj* r = (rts_obj*)self;
  if (!surface || r->dst_surface) return D3DERR_INVALIDCALL_;  // Wine
  u32 sd[8] = {};
  if (surface_desc(surface, sd) < 0) return D3DERR_INVALIDCALL_;
  if (sd[0] != r->format || sd[6] != r->width || sd[7] != r->height)
    return D3DERR_INVALIDCALL_;
  const u32* vp = (const u32*)viewport;
  if (vp) {
    if (vp[0] > r->width || vp[1] > r->height || vp[0] + vp[2] > r->width ||
        vp[1] + vp[3] > r->height)
      return D3DERR_INVALIDCALL_;
    if (!(sd[2] & D3DUSAGE_RENDERTARGET_) &&
        (vp[0] || vp[1] || vp[2] != r->width || vp[3] != r->height))
      return D3DERR_INVALIDCALL_;
  }

  device_state_capture(r->dev, &r->previous);
  for (u32 i = 1; i < 4; ++i) dev_u32_ptr(r->dev, DEV_SetRenderTarget, i, nullptr);

  int hr;
  u32 ms = 0, msq = 0;
  if (sd[2] & D3DUSAGE_RENDERTARGET_) {
    hr = dev_u32_ptr(r->dev, DEV_SetRenderTarget, 0, surface);
    ms = sd[4];
    msq = sd[5];
  } else {
    hr = dev_create_render_target(r->dev, r->width, r->height, r->format, ms,
                                  msq, 0, &r->render_target);
    if (hr >= 0)
      hr = dev_u32_ptr(r->dev, DEV_SetRenderTarget, 0, r->render_target);
  }
  if (hr >= 0 && r->depth_stencil_wanted)
    hr = dev_create_depth_stencil(r->dev, r->width, r->height,
                                  r->depth_stencil_format, ms, msq, 1,
                                  &r->depth_stencil);
  if (hr >= 0)
    hr = dev_ptr(r->dev, DEV_SetDepthStencilSurface, r->depth_stencil);
  if (hr < 0) {
    device_state_restore(r->dev, &r->previous);
    com_release(r->render_target);
    r->render_target = nullptr;
    com_release(r->depth_stencil);
    r->depth_stencil = nullptr;
    return hr;
  }
  if (vp) dev_ptr(r->dev, DEV_SetViewport, (void*)viewport);
  com_addref(surface);
  r->dst_surface = surface;
  return com0(r->dev, DEV_BeginScene);
}
int TRT_GUEST_ABI rts_EndScene(void* self, u32 filter) {
  rts_obj* r = (rts_obj*)self;
  if (!r->dst_surface) return D3DERR_INVALIDCALL_;  // Wine
  int hr = com0(r->dev, DEV_EndScene);
  if (r->render_target) {
    const int copy = dev_stretch_rect(r->dev, r->render_target, r->dst_surface,
                                      filter);
    if (copy < 0) hr = copy;
  }
  device_state_restore(r->dev, &r->previous);
  com_release(r->render_target);
  r->render_target = nullptr;
  com_release(r->depth_stencil);
  r->depth_stencil = nullptr;
  com_release(r->dst_surface);
  r->dst_surface = nullptr;
  return hr;
}
int TRT_GUEST_ABI rts_OnLostDevice(void*) { return S_OK_; }
int TRT_GUEST_ABI rts_OnResetDevice(void*) { return S_OK_; }
// The two above hold nothing to lose: the temporary target and depth
// stencil exist only between BeginScene and EndScene, which is also why
// Wine's versions are empty.

const void* k_rts_vtbl[9] = {
    (const void*)&rts_QI,            // 0
    (const void*)&rts_AR,            // 1
    (const void*)&rts_Rel,           // 2
    (const void*)&rts_GetDevice,     // 3
    (const void*)&rts_GetDesc,       // 4
    (const void*)&rts_BeginScene,    // 5
    (const void*)&rts_EndScene,       // 6
    (const void*)&rts_OnLostDevice,  // 7
    (const void*)&rts_OnResetDevice, // 8
};

struct rte_obj {
  const void* vtbl;
  u32 ref;
  void* dev;
  u32 size, mip_levels, format;
  int depth_stencil_wanted;
  u32 depth_stencil_format;
  int state;  // 0 initial, 1 cube begun, 2 inside a face
  device_state previous;
  u32 face;
  u32 filter;
  void* render_target;
  void* depth_stencil;
  void* dst_cube;
  void* bound_face;  // held while bound: the bridge device does not
                     // AddRef what SetRenderTarget is given
};

void rte_copy_face(rte_obj* r) {
  void** vt = vtbl_of(r->dst_cube);
  if (!vt || !vt[TEX_GetCubeMapSurface] || !r->render_target) return;
  void* face_surf = nullptr;
  const int hr = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, void**)>(
      vt[TEX_GetCubeMapSurface])(r->dst_cube, r->face, 0, &face_surf);
  if (hr >= 0 && face_surf) {
    dev_stretch_rect(r->dev, r->render_target, face_surf, r->filter);
    com_release(face_surf);
  }
}

int TRT_GUEST_ABI rte_QI(void* self, const void* riid, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  if (guid_eq(riid, IID_ID3DXRenderToEnvMap_) || guid_eq(riid, IID_IUnknown_)) {
    ++((rte_obj*)self)->ref;
    *out = self;
    return S_OK_;
  }
  *out = nullptr;
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI rte_AR(void* self) { return ++((rte_obj*)self)->ref; }
u32 TRT_GUEST_ABI rte_Rel(void* self) {
  rte_obj* r = (rte_obj*)self;
  if (r->ref) --r->ref;
  if (r->ref) return r->ref;
  device_state_restore(r->dev, &r->previous);
  com_release(r->bound_face);
  com_release(r->render_target);
  com_release(r->depth_stencil);
  com_release(r->dst_cube);
  com_release(r->dev);
  delete r;
  return 0;
}
int TRT_GUEST_ABI rte_GetDevice(void* self, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  rte_obj* r = (rte_obj*)self;
  com_addref(r->dev);
  *out = r->dev;
  return S_OK_;
}
int TRT_GUEST_ABI rte_GetDesc(void* self, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  rte_obj* r = (rte_obj*)self;
  u32* d = (u32*)desc;  // D3DXRTE_DESC
  d[0] = r->size;
  d[1] = r->mip_levels;
  d[2] = r->format;
  d[3] = r->depth_stencil_wanted ? 1u : 0u;
  d[4] = r->depth_stencil_format;
  return S_OK_;
}
int TRT_GUEST_ABI rte_BeginCube(void* self, void* texture) {
  rte_obj* r = (rte_obj*)self;
  if (!texture || r->state != 0) return D3DERR_INVALIDCALL_;  // Wine
  u32 ld[8] = {};
  if (texture_level_desc(texture, 0, ld) < 0) return D3DERR_INVALIDCALL_;
  if (ld[0] != r->format || ld[6] != r->size) return D3DERR_INVALIDCALL_;

  int hr = S_OK_;
  if (!(ld[2] & D3DUSAGE_RENDERTARGET_))
    hr = dev_create_render_target(r->dev, ld[6], ld[7], ld[0], ld[4], ld[5], 1,
                                  &r->render_target);
  if (hr >= 0 && r->depth_stencil_wanted)
    hr = dev_create_depth_stencil(r->dev, ld[6], ld[7], r->depth_stencil_format,
                                  ld[4], ld[5], 1, &r->depth_stencil);
  if (hr < 0) {
    com_release(r->render_target);
    r->render_target = nullptr;
    com_release(r->depth_stencil);
    r->depth_stencil = nullptr;
    return hr;
  }
  com_addref(texture);
  r->dst_cube = texture;
  r->state = 1;
  return S_OK_;
}
// Wine render.c returns E_NOTIMPL for these three modes; sphere and
// parabolic mapping need a reprojection pass the bridge has no shader
// path for, so the honest answer is the same.
int TRT_GUEST_ABI rte_BeginSphere(void*, void*) { return E_NOTIMPL_; }
int TRT_GUEST_ABI rte_BeginHemisphere(void*, void*, void*) { return E_NOTIMPL_; }
int TRT_GUEST_ABI rte_BeginParabolic(void*, void*, void*) { return E_NOTIMPL_; }
int TRT_GUEST_ABI rte_Face(void* self, u32 face, u32 filter) {
  rte_obj* r = (rte_obj*)self;
  if (face >= 6) return D3DERR_INVALIDCALL_;
  if (r->state == 2) {
    com0(r->dev, DEV_EndScene);
    rte_copy_face(r);
    device_state_restore(r->dev, &r->previous);
    com_release(r->bound_face);
    r->bound_face = nullptr;
    r->state = 1;
  } else if (r->state != 1) {
    return D3DERR_INVALIDCALL_;  // Wine
  }
  device_state_capture(r->dev, &r->previous);
  for (u32 i = 1; i < 4; ++i) dev_u32_ptr(r->dev, DEV_SetRenderTarget, i, nullptr);

  int hr;
  if (!r->render_target) {
    void** vt = vtbl_of(r->dst_cube);
    void* face_surf = nullptr;
    if (!vt || !vt[TEX_GetCubeMapSurface]) return D3DERR_INVALIDCALL_;
    hr = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, void**)>(
        vt[TEX_GetCubeMapSurface])(r->dst_cube, face, 0, &face_surf);
    if (hr >= 0) {
      hr = dev_u32_ptr(r->dev, DEV_SetRenderTarget, 0, face_surf);
      // Wine releases its reference here because a real device AddRefs
      // the target it is given. The bridge device stores the bare
      // pointer, so the reference is kept until the state is restored.
      if (hr >= 0) r->bound_face = face_surf;
      else com_release(face_surf);
    }
  } else {
    hr = dev_u32_ptr(r->dev, DEV_SetRenderTarget, 0, r->render_target);
  }
  if (hr >= 0) hr = dev_ptr(r->dev, DEV_SetDepthStencilSurface, r->depth_stencil);
  if (hr < 0) {
    device_state_restore(r->dev, &r->previous);
    return hr;
  }
  // A cube face is square and the viewport Wine leaves alone is the
  // backbuffer's; D3DX sets it to the face, so we do too.
  u32 vp[6] = {0, 0, r->size, r->size, 0, 0};
  const float max_z = 1.0f;
  memcpy(&vp[5], &max_z, 4);
  dev_ptr(r->dev, DEV_SetViewport, vp);
  r->state = 2;
  r->face = face;
  r->filter = filter;
  return com0(r->dev, DEV_BeginScene);
}
int TRT_GUEST_ABI rte_End(void* self, u32 filter) {
  rte_obj* r = (rte_obj*)self;
  (void)filter;  // Wine filters the mip chain here; the bridge cube has
                 // no host mip generation to call (D3DXFilterTexture in
                 // bridge_d3dx9.cpp is itself a no-op success)
  if (r->state == 0) return D3DERR_INVALIDCALL_;  // Wine
  if (r->state == 2) {
    com0(r->dev, DEV_EndScene);
    rte_copy_face(r);
    device_state_restore(r->dev, &r->previous);
    com_release(r->bound_face);
    r->bound_face = nullptr;
  }
  com_release(r->render_target);
  r->render_target = nullptr;
  com_release(r->depth_stencil);
  r->depth_stencil = nullptr;
  com_release(r->dst_cube);
  r->dst_cube = nullptr;
  r->state = 0;
  return S_OK_;
}
int TRT_GUEST_ABI rte_OnLostDevice(void*) { return S_OK_; }
int TRT_GUEST_ABI rte_OnResetDevice(void*) { return S_OK_; }

const void* k_rte_vtbl[13] = {
    (const void*)&rte_QI,              // 0
    (const void*)&rte_AR,              // 1
    (const void*)&rte_Rel,             // 2
    (const void*)&rte_GetDevice,       // 3
    (const void*)&rte_GetDesc,         // 4
    (const void*)&rte_BeginCube,       // 5
    (const void*)&rte_BeginSphere,     // 6
    (const void*)&rte_BeginHemisphere, // 7
    (const void*)&rte_BeginParabolic,  // 8
    (const void*)&rte_Face,            // 9
    (const void*)&rte_End,             // 10
    (const void*)&rte_OnLostDevice,    // 11
    (const void*)&rte_OnResetDevice,   // 12
};

// ============================================================================
// D3DXCreateText (Wine mesh.c)
// ============================================================================
// Wine triangulates the TrueType outline GDI hands it. There is no outline
// behind this bridge, so the glyph shape is the coverage cell thresholded
// on a grid: deviation picks the grid (finer deviation, finer grid), runs
// of filled cells become the front and back faces, and every exposed cell
// edge becomes a side wall. The result is a real closed solid in Wine's
// conventions -- XYZ|NORMAL, EM units (cell height 1, advance 0.5),
// baseline at y = 0, front at z = 0 and the back at z = -extrusion -- but
// its contours are stepped at the grid, not splines, and the DC's selected
// font is not the face drawn. Both limits follow from the font asset.

struct vert_mesh {
  float x, y, z, nx, ny, nz;
};

struct mesh_builder {
  std::vector<vert_mesh> verts;
  std::vector<unsigned short> indices;
  int overflow = 0;

  void quad(vert_mesh a, vert_mesh b, vert_mesh c, vert_mesh d) {
    if (verts.size() + 4 > 65535) { overflow = 1; return; }
    const unsigned short base = (unsigned short)verts.size();
    verts.push_back(a);
    verts.push_back(b);
    verts.push_back(c);
    verts.push_back(d);
    const unsigned short idx[6] = {base, (unsigned short)(base + 1),
                                   (unsigned short)(base + 2), base,
                                   (unsigned short)(base + 2),
                                   (unsigned short)(base + 3)};
    indices.insert(indices.end(), idx, idx + 6);
  }
};

// Filled grid for one glyph at `scale` cells per source pixel.
std::vector<u8> glyph_grid(int cell, int scale, int* gw, int* gh) {
  *gw = trt_font8x16::kGlyphW * scale;
  *gh = trt_font8x16::kGlyphH * scale;
  std::vector<u8> g((size_t)(*gw) * (size_t)(*gh), 0);
  for (int y = 0; y < *gh; ++y)
    for (int x = 0; x < *gw; ++x) {
      const float fx = ((float)x + 0.5f) / (float)scale;
      const float fy = ((float)y + 0.5f) / (float)scale;
      g[(size_t)y * (size_t)(*gw) + (size_t)x] =
          sample_glyph(cell, fx, fy, 0, 0) >= 128.0f ? 1 : 0;
    }
  return g;
}

int build_text_mesh(const std::vector<u16>& text, float extrusion, int scale,
                    mesh_builder* mb) {
  int filled_any = 0;
  for (size_t gi = 0; gi < text.size(); ++gi) {
    const int cell = glyph_cell(text[gi]);
    int gw = 0, gh = 0;
    const std::vector<u8> g = glyph_grid(cell, scale, &gw, &gh);
    auto at = [&](int x, int y) -> int {
      if (x < 0 || y < 0 || x >= gw || y >= gh) return 0;
      return g[(size_t)y * (size_t)gw + (size_t)x];
    };
    // EM units: advance 8/16, ascent 13/16 above the baseline.
    const float ox = (float)gi * 0.5f;
    const float top = (float)trt_font8x16::kGlyphAscent / 16.0f;
    const float cw = 0.5f / (float)gw, ch = 1.0f / (float)gh;
    auto px = [&](int x) { return ox + (float)x * cw; };
    auto py = [&](int y) { return top - (float)y * ch; };  // y down in the grid
    const float zf = 0.0f, zb = -extrusion;

    for (int y = 0; y < gh; ++y) {
      int x = 0;
      while (x < gw) {
        if (!at(x, y)) { ++x; continue; }
        int x1 = x;
        while (x1 < gw && at(x1, y)) ++x1;
        filled_any = 1;
        // Front (+z) and back (-z) for the whole run, wound CCW seen from
        // the side their normal points to.
        mb->quad({px(x), py(y + 1), zf, 0, 0, 1}, {px(x1), py(y + 1), zf, 0, 0, 1},
                 {px(x1), py(y), zf, 0, 0, 1}, {px(x), py(y), zf, 0, 0, 1});
        if (extrusion > 0.0f)
          mb->quad({px(x1), py(y + 1), zb, 0, 0, -1},
                   {px(x), py(y + 1), zb, 0, 0, -1}, {px(x), py(y), zb, 0, 0, -1},
                   {px(x1), py(y), zb, 0, 0, -1});
        x = x1;
      }
    }
    if (extrusion <= 0.0f) continue;  // flat text: front faces only, as Wine
    for (int y = 0; y < gh; ++y) {
      for (int x = 0; x < gw; ++x) {
        if (!at(x, y)) continue;
        if (!at(x - 1, y))  // left wall, normal -x
          mb->quad({px(x), py(y + 1), zb, -1, 0, 0}, {px(x), py(y + 1), zf, -1, 0, 0},
                   {px(x), py(y), zf, -1, 0, 0}, {px(x), py(y), zb, -1, 0, 0});
        if (!at(x + 1, y))  // right wall, +x
          mb->quad({px(x + 1), py(y + 1), zf, 1, 0, 0},
                   {px(x + 1), py(y + 1), zb, 1, 0, 0},
                   {px(x + 1), py(y), zb, 1, 0, 0}, {px(x + 1), py(y), zf, 1, 0, 0});
        if (!at(x, y - 1))  // top wall, +y
          mb->quad({px(x), py(y), zf, 0, 1, 0}, {px(x + 1), py(y), zf, 0, 1, 0},
                   {px(x + 1), py(y), zb, 0, 1, 0}, {px(x), py(y), zb, 0, 1, 0});
        if (!at(x, y + 1))  // bottom wall, -y
          mb->quad({px(x), py(y + 1), zb, 0, -1, 0},
                   {px(x + 1), py(y + 1), zb, 0, -1, 0},
                   {px(x + 1), py(y + 1), zf, 0, -1, 0},
                   {px(x), py(y + 1), zf, 0, -1, 0});
      }
    }
  }
  return filled_any;
}

// Adjacency the way D3DX means it: for each face, the face sharing each of
// its three edges or 0xFFFFFFFF. Vertices are duplicated per face for the
// normals, so edges are matched by position. Wine returns E_NOTIMPL for a
// non-null adjacency here; this computes it.
int mesh_adjacency(const mesh_builder& mb, void** out) {
  const size_t faces = mb.indices.size() / 3;
  void* buf = nullptr;
  const int hr = dx_CreateBuffer((u32)(faces * 3 * 4), &buf);
  if (hr < 0 || !buf) return hr < 0 ? hr : E_OUTOFMEMORY_;
  // ID3DXBuffer: GetBufferPointer is slot 3.
  void** vt = vtbl_of(buf);
  u32* adj = (u32*)reinterpret_cast<void* (TRT_GUEST_ABI*)(void*)>(vt[3])(buf);
  for (size_t i = 0; i < faces * 3; ++i) adj[i] = 0xFFFFFFFFu;

  typedef std::array<u32, 6> edge_key;
  auto pos_bits = [&](unsigned short vi, u32* p) {
    const vert_mesh& v = mb.verts[vi];
    const float f[3] = {v.x, v.y, v.z};
    memcpy(p, f, 12);
    for (int i = 0; i < 3; ++i) if (p[i] == 0x80000000u) p[i] = 0;  // -0 == 0
  };
  std::map<edge_key, std::pair<size_t, int>> seen;
  for (size_t face = 0; face < faces; ++face) {
    for (int e = 0; e < 3; ++e) {
      const unsigned short a = mb.indices[face * 3 + (size_t)e];
      const unsigned short b = mb.indices[face * 3 + (size_t)((e + 1) % 3)];
      u32 pa[3], pb[3];
      pos_bits(a, pa);
      pos_bits(b, pb);
      edge_key key;
      const int swap = memcmp(pa, pb, 12) > 0;
      memcpy(&key[0], swap ? pb : pa, 12);
      memcpy(&key[3], swap ? pa : pb, 12);
      const auto it = seen.find(key);
      if (it == seen.end()) {
        seen[key] = std::make_pair(face, e);
      } else if (it->second.first != face) {
        adj[face * 3 + (size_t)e] = (u32)it->second.first;
        adj[it->second.first * 3 + (size_t)it->second.second] = (u32)face;
      }
    }
  }
  *out = buf;
  return S_OK_;
}

int create_text(void* dev, void* hdc, const std::vector<u16>& text,
                float deviation, float extrusion, void** mesh_out,
                void** adjacency, void* glyph_metrics) {
  // Wine mesh.c D3DXCreateTextW's argument rules, in its order.
  if (!dev || !hdc || text.empty() || !(deviation >= 0.0f) ||
      !(extrusion >= 0.0f) || !mesh_out)
    return D3DERR_INVALIDCALL_;
  *mesh_out = nullptr;
  if (adjacency) *adjacency = nullptr;

  // Deviation is in EM units; 0 means "the default", which Wine sets to
  // 1/EMSquare. One source pixel is 1/16 EM, so the grid is chosen to be
  // at least as fine as the deviation asks, capped where the source runs
  // out of detail.
  int scale = 2;
  if (deviation > 0.0f) {
    if (deviation >= 1.0f / 16.0f) scale = 1;
    else if (deviation >= 1.0f / 32.0f) scale = 2;
    else scale = 4;
  }
  mesh_builder mb;
  int filled = 0;
  for (;;) {
    mb = mesh_builder();
    filled = build_text_mesh(text, extrusion, scale, &mb);
    // The mesh contract's indices are 16-bit. A long string at a fine grid
    // is rebuilt coarser rather than truncated.
    if (!mb.overflow || scale == 1) break;
    scale /= 2;
  }
  if (!filled) return D3DERR_INVALIDCALL_;  // Wine: e.g. text == " "
  if (mb.overflow) return D3DXERR_INVALIDDATA_;

  if (glyph_metrics) {
    // GLYPHMETRICSFLOAT: black box, glyph origin, cell increment, EM units.
    float* gm = (float*)glyph_metrics;
    for (size_t i = 0; i < text.size(); ++i) {
      const int cell = glyph_cell(text[i]);
      int x0 = 8, x1 = 0, y0 = 16, y1 = 0;
      for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 8; ++x)
          if (coverage_at(cell, x, y) >= 128.0f) {
            if (x < x0) x0 = x;
            if (x + 1 > x1) x1 = x + 1;
            if (y < y0) y0 = y;
            if (y + 1 > y1) y1 = y + 1;
          }
      float* m = gm + i * 6;
      if (x1 <= x0) {
        m[0] = m[1] = m[2] = m[3] = 0.0f;
      } else {
        m[0] = (float)(x1 - x0) / 16.0f;
        m[1] = (float)(y1 - y0) / 16.0f;
        m[2] = (float)x0 / 16.0f;
        m[3] = (float)(trt_font8x16::kGlyphAscent - y0) / 16.0f;
      }
      m[4] = 0.5f;
      m[5] = 0.0f;
    }
  }

  int hr = trt_d3dx9_mesh_from_data(
      dev, mb.verts.data(), (unsigned)mb.verts.size(), FVF_MESH,
      mb.indices.data(), (unsigned)(mb.indices.size() / 3), mesh_out);
  if (hr < 0) return hr;
  if (adjacency) {
    hr = mesh_adjacency(mb, adjacency);
    if (hr < 0) {
      com_release(*mesh_out);
      *mesh_out = nullptr;
      return hr;
    }
  }
  return S_OK_;
}

}  // namespace

extern "C" {

// ---- D3DXCreateFontIndirectA/W (Wine font.c) ------------------------------

int TRT_GUEST_ABI dx_CreateFontIndirectW(void* dev, const void* desc,
                                         void** out_font) {
  if (!dev || !desc || !out_font) return D3DERR_INVALIDCALL_;
  *out_font = nullptr;
  font_desc d = desc_read_common((const u8*)desc);
  memcpy(d.face, (const u8*)desc + 24, 64);
  d.face[31] = 0;
  return font_create(dev, d, out_font);
}

int TRT_GUEST_ABI dx_CreateFontIndirectA(void* dev, const void* desc,
                                         void** out_font) {
  if (!dev || !desc || !out_font) return D3DERR_INVALIDCALL_;
  *out_font = nullptr;
  font_desc d = desc_read_common((const u8*)desc);
  const u8* face = (const u8*)desc + 24;
  for (int i = 0; i < 31 && face[i]; ++i) d.face[i] = face[i];
  return font_create(dev, d, out_font);
}

// Not part of this batch's seven (D3DXCreateFontA/W are pre-existing
// E_NOTIMPL registrations), but they are one descriptor away from the
// indirect forms, exactly as in Wine. The coordinator can point the
// registry at these; the names keep them from colliding with anything.
int TRT_GUEST_ABI dx_CreateFontW_real(void* dev, int height, u32 width,
                                      u32 weight, u32 mip_levels, int italic,
                                      u32 charset, u32 precision, u32 quality,
                                      u32 pitch_and_family, const u16* face,
                                      void** out_font) {
  if (!dev || !out_font) return D3DERR_INVALIDCALL_;
  *out_font = nullptr;
  font_desc d;
  d.height = height;
  d.width = width;
  d.weight = weight;
  d.mip_levels = mip_levels;
  d.italic = italic;
  d.charset = (u8)charset;
  d.output_precision = (u8)precision;
  d.quality = (u8)quality;
  d.pitch_and_family = (u8)pitch_and_family;
  if (face) for (int i = 0; i < 31 && face[i]; ++i) d.face[i] = face[i];
  return font_create(dev, d, out_font);
}

int TRT_GUEST_ABI dx_CreateFontA_real(void* dev, int height, u32 width,
                                      u32 weight, u32 mip_levels, int italic,
                                      u32 charset, u32 precision, u32 quality,
                                      u32 pitch_and_family, const char* face,
                                      void** out_font) {
  u16 wide[32] = {};
  if (face) for (int i = 0; i < 31 && face[i]; ++i) wide[i] = (u8)face[i];
  return dx_CreateFontW_real(dev, height, width, weight, mip_levels, italic,
                             charset, precision, quality, pitch_and_family,
                             face ? wide : nullptr, out_font);
}

// ---- D3DXCreateLine (Wine line.c) ------------------------------------------

int TRT_GUEST_ABI dx_CreateLine(void* dev, void** out_line) {
  if (!dev || !out_line) return D3DERR_INVALIDCALL_;
  line_obj* l = new line_obj();
  l->vtbl = k_line_vtbl;
  l->ref = 1;
  l->dev = dev;
  l->width = 1.0f;
  l->pattern = 0xFFFFFFFFu;
  l->pattern_scale = 1.0f;
  com_addref(dev);
  *out_line = l;
  return S_OK_;
}

// ---- D3DXCreateRenderToSurface / RenderToEnvMap (Wine render.c) -----------

int TRT_GUEST_ABI dx_CreateRenderToSurface(void* dev, u32 width, u32 height,
                                           u32 format, int depth_stencil,
                                           u32 depth_stencil_format,
                                           void** out) {
  if (!dev || !out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  rts_obj* r = new rts_obj();
  r->vtbl = k_rts_vtbl;
  r->ref = 1;
  r->dev = dev;
  r->width = width;
  r->height = height;
  r->format = format;
  r->depth_stencil_wanted = depth_stencil ? 1 : 0;
  r->depth_stencil_format = depth_stencil_format;
  com_addref(dev);
  *out = r;
  return S_OK_;
}

int TRT_GUEST_ABI dx_CreateRenderToEnvMap(void* dev, u32 size, u32 mip_levels,
                                          u32 format, int depth_stencil,
                                          u32 depth_stencil_format,
                                          void** out) {
  if (!dev || !out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  // Wine runs the size, mip levels and format past
  // D3DXCheckTextureRequirements and stores what comes back.
  u32 h = size;
  const int hr = dx_CheckTextureRequirements(dev, &size, &h, &mip_levels,
                                             D3DUSAGE_RENDERTARGET_, &format,
                                             D3DPOOL_DEFAULT_);
  if (hr < 0) return hr;
  rte_obj* r = new rte_obj();
  r->vtbl = k_rte_vtbl;
  r->ref = 1;
  r->dev = dev;
  r->size = size;
  r->mip_levels = mip_levels;
  r->format = format;
  r->depth_stencil_wanted = depth_stencil ? 1 : 0;
  r->depth_stencil_format = depth_stencil_format;
  com_addref(dev);
  *out = r;
  return S_OK_;
}

// ---- D3DXCreateTextA/W (Wine mesh.c) ---------------------------------------

int TRT_GUEST_ABI dx_CreateTextW(void* dev, void* hdc, const u16* text,
                                 float deviation, float extrusion,
                                 void** mesh_out, void** adjacency,
                                 void* glyph_metrics) {
  if (!text) return D3DERR_INVALIDCALL_;
  std::vector<u16> t;
  for (int i = 0; text[i]; ++i) t.push_back(text[i]);
  return create_text(dev, hdc, t, deviation, extrusion, mesh_out, adjacency,
                     glyph_metrics);
}

int TRT_GUEST_ABI dx_CreateTextA(void* dev, void* hdc, const char* text,
                                 float deviation, float extrusion,
                                 void** mesh_out, void** adjacency,
                                 void* glyph_metrics) {
  if (!text) return D3DERR_INVALIDCALL_;  // Wine mesh.c
  std::vector<u16> t;
  for (int i = 0; text[i]; ++i) t.push_back((u8)text[i]);
  return create_text(dev, hdc, t, deviation, extrusion, mesh_out, adjacency,
                     glyph_metrics);
}

}  // extern "C"
