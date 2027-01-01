// tiramisu/src/trt/bridge_d3d8.cpp
// The D3D8 bridge (M7). See bridge_d3d8.h.
//
// Vtable sizes (Wine's d3d8.h, declaration order = vtable order):
//   IDirect3D8        = 16  (IUnknown 3 + 13)
//   IDirect3DDevice8  = 97  (IUnknown 3 + 94)
//   IDirect3DTexture8 = 19  (resource 11 + SetLOD GetLOD GetLevelCount
//                            GetLevelDesc GetSurfaceLevel LockRect
//                            UnlockRect AddDirtyRect)
//   IDirect3DVertexBuffer8 = 14 (resource 11 + Lock Unlock GetDesc)
//   IDirect3DIndexBuffer8  = 14 (same shape)
//   IDirect3DSurface8  = 11  (resource only)
//
// Device slot map (D3D8, after IUnknown):
//   3 TestCooperativeLevel   4 GetAvailableTextureMem
//   5 ResourceManagerDiscardBytes  6 GetDirect3D  7 GetDeviceCaps
//   8 GetDisplayMode         9 GetCreationParameters
//  10 SetCursorProperties   11 SetCursorPosition  12 ShowCursor
//  13 CreateAdditionalSwapChain 14 Reset 15 Present 16 GetBackBuffer
//  17 GetRasterStatus       18 SetGammaRamp 19 GetGammaRamp
//  20 CreateTexture 21 CreateVolumeTexture 22 CreateCubeTexture
//  23 CreateVertexBuffer 24 CreateIndexBuffer 25 CreateRenderTarget
//  26 CreateDepthStencilSurface 27 CreateImageSurface 28 CopyRects
//  29 UpdateTexture 30 GetFrontBuffer 31 SetRenderTarget
//  32 GetRenderTarget 33 GetDepthStencilSurface 34 BeginScene
//  35 EndScene 36 Clear 37 SetTransform 38 GetTransform
//  39 MultiplyTransform 40 SetViewport 41 GetViewport 42 SetMaterial
//  43 GetMaterial 44 SetLight 45 GetLight 46 LightEnable
//  47 GetLightEnable 48 SetClipPlane 49 GetClipPlane 50 SetRenderState
//  51 GetRenderState 52 BeginStateBlock 53 EndStateBlock
//  54 ApplyStateBlock 55 CaptureStateBlock 56 DeleteStateBlock
//  57 CreateStateBlock 58 SetClipStatus 59 GetClipStatus
//  60 GetTexture 61 SetTexture 62 GetTextureStageState
//  63 SetTextureStageState 64 ValidateDevice 65 GetInfo
//  66 SetPaletteEntries 67 GetPaletteEntries 68 SetCurrentTexturePalette
//  69 GetCurrentTexturePalette 70 DrawPrimitive 71 DrawIndexedPrimitive
//  72 DrawPrimitiveUP 73 DrawIndexedPrimitiveUP 74 ProcessVertices
//  75 CreateVertexShader 76 SetVertexShader 77 GetVertexShader
//  78 DeleteVertexShader 79 SetVertexShaderConstant
//  80 GetVertexShaderConstant 81 GetVertexShaderDeclaration
//  82 GetVertexShaderFunction 83 SetStreamSource 84 GetStreamSource
//  85 SetIndices 86 GetIndices 87 CreatePixelShader 88 SetPixelShader
//  89 GetPixelShader 90 DeletePixelShader 91 SetPixelShaderConstant
//  92 GetPixelShaderConstant 93 GetPixelShaderFunction
//  94 DrawRectPatch 95 DrawTriPatch 96 DeletePatch
//
// The backend is the same d3d9_hooks the D3D9 bridge uses — the host
// binds one set of GPU hooks and both generations of games drive them.
#include "bridge_d3d8.h"
#include "bridge_d3d9.h"
#include "telemetry_present.h"
#include "thunk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr int D3D_OK_ = 0;
constexpr int D3DERR_INVALIDCALL_ = (int)0x8876086C;
constexpr int D3DERR_NOTIMPL_ = (int)0x8876086A;
constexpr int D3DERR_OUTOFVIDEOMEMORY_ = (int)0x8876017C;

void log_line(const char* s) { trt_core_log(s); }

// Named failure helpers (fail-visible contract): unsupported / unimplemented
// paths leave a named line in the log before returning their error.
int refuse_notimpl(const char* what) {
  char line[192];
  snprintf(line, sizeof(line), "d3d8: %s -> D3DERR_NOTIMPL", what);
  log_line(line);
  return (int)0x8876086A;
}
int refuse_invalidcall(const char* what) {
  char line[192];
  snprintf(line, sizeof(line), "d3d8: %s -> D3DERR_INVALIDCALL", what);
  log_line(line);
  return (int)0x8876086C;
}

// ---- object + GPU pools: same shape as bridge_d3d9 (the pools there are
// file-local; D3D8 keeps its own so the two bridges never alias) ----
constexpr u32 k_max_objs = 512;
// kinds: 1 tex, 2 vb, 3 ib, 4 surface, 5 cube tex, 6 volume tex, 7 volume,
//        8 swap chain
struct d8_priv;  // private-data list node (below)
struct d8_obj {
  const void** vtbl;
  u32 refcount;
  u32 handle;  // GPU object this wraps (0 = pure interface)
  u32 kind;
  u32 w, h, fmt;
  u32 depth;     // volume depth (1 otherwise)
  u32 levels;    // mip levels
  u32 usage;
  u32 pool;
  u32 bytes;     // buffer size / total CPU bytes
  u32 fvf;       // vertex buffers
  u32 priority;
  u32 lod;
  u32 level;     // mip level for a surface/volume view
  u32 face;      // cube face for a surface view
  u32 implicit;  // 1 = implicit back buffer / depth stencil (never freed)
  u32 owns_cpu;  // cpu storage belongs to this object
  u32 slot_used; // pool slot occupied
  d8_obj* parent;   // container (texture / cube / volume texture)
  u8* cpu;          // CPU backing store base for this object
  u32 cpu_bytes;
  u64 charged;      // governor GPU charge held by the CPU store
  u32 charged_class;
  d8_priv* priv;
};
d8_obj g_pool[k_max_objs];
u32 g_pool_count = 0;

u32 mip_dim(u32 d, u32 level) {
  const u32 v = d >> (level < 32 ? level : 31);
  return v ? v : 1u;
}
bool fmt_is_dxt(u32 fmt) {  // any block-compressed fourcc (DXT/ATI)
  return trt_texfmt_d3d9_block_bytes(fmt) != 0u;
}
u32 fmt_bpp(u32 fmt) {
  switch (fmt) {
    case 28: case 50: case 41: return 1;              // A8, L8, P8 (palette index)
    case 23: case 24: case 25: case 26: case 40: case 51: return 2;
    case 20: return 3;                                // R8G8B8
    default: return 4;
  }
}
// Row pitch for a d3d8 format. D3DFMT_A8P8 (40) and D3DFMT_P8 (41) are
// palettized 8-bit formats (2 / 1 bytes per texel); the shared pitch table
// has no entries for them and falls through to 4 bpp, which would read and
// write four times the row width and turn palette indices into colours
// (#14 inverted-colours class).
u32 fmt_pitch(u32 w, u32 fmt) {
  if (fmt == 40u) return w * 2u;  // A8P8: palette index (low byte) + alpha
  if (fmt == 41u) return w;       // P8: one palette index byte
  return (u32)trt_d3d9_row_pitch(w, fmt);
}
// D3DCOLOR (0xAARRGGBB) <-> surface byte layout for the format-aware CPU
// fills/copies. 32-bit formats are BGRA in memory and take D3DCOLOR verbatim;
// R8G8B8 is B,G,R; 16-bit formats are packed words; palettized texels are raw
// indices (written as their low byte, never a 32-bit colour).
u32 pack_px(u32 fmt, u32 color) {
  const u32 a = (color >> 24) & 0xFFu, r = (color >> 16) & 0xFFu,
            g = (color >> 8) & 0xFFu, b = color & 0xFFu;
  const u32 l8 = (r * 77u + g * 150u + b * 29u) >> 8;
  switch (fmt) {
    case 23:  // R5G6B5
      return ((r * 31u + 127u) / 255u) << 11 |
             ((g * 63u + 127u) / 255u) << 5 | ((b * 31u + 127u) / 255u);
    case 24: case 25:  // X1R5G5B5 / A1R5G5B5
      return ((a ? 1u : 0u) << 15) | ((r * 31u + 127u) / 255u) << 10 |
             ((g * 31u + 127u) / 255u) << 5 | ((b * 31u + 127u) / 255u);
    case 26:  // A4R4G4B4
      return ((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
    case 28: return a;   // A8
    case 50: return l8;  // L8
    case 51: return (a << 8) | l8;  // A8L8: luminance low byte, alpha high
    case 40: return ((a & 0xFFu) << 8) | (b & 0xFFu);  // A8P8 (index in b)
    case 41: return b & 0xFFu;                          // P8 index
    case 20:  // R8G8B8 memory order B,G,R
      return (b & 0xFFu) | ((g & 0xFFu) << 8) | ((r & 0xFFu) << 16);
    default:
      return color;
  }
}
u32 unpack_px(u32 fmt, u32 px) {
  switch (fmt) {
    case 23: {
      const u32 r5 = (px >> 11) & 31u, g6 = (px >> 5) & 63u, b5 = px & 31u;
      return 0xFF000000u | ((r5 * 255u / 31u) << 16) |
             ((g6 * 255u / 63u) << 8) | (b5 * 255u / 31u);
    }
    case 24: case 25: {
      const u32 r5 = (px >> 10) & 31u, g5 = (px >> 5) & 31u, b5 = px & 31u;
      const u32 a = (fmt == 25u) ? ((px >> 15) ? 0xFFu : 0u) : 0xFFu;
      return (a << 24) | ((r5 * 255u / 31u) << 16) |
             ((g5 * 255u / 31u) << 8) | (b5 * 255u / 31u);
    }
    case 26: {
      const u32 a4 = (px >> 12) & 15u, r4 = (px >> 8) & 15u,
                g4 = (px >> 4) & 15u, b4 = px & 15u;
      return ((a4 * 17u) << 24) | ((r4 * 17u) << 16) | ((g4 * 17u) << 8) |
             (b4 * 17u);
    }
    case 28: return (px & 0xFFu) << 24;
    case 50:
      return 0xFF000000u | ((px & 0xFFu) << 16) | ((px & 0xFFu) << 8) |
             (px & 0xFFu);
    case 51:
      return (((px >> 8) & 0xFFu) << 24) | ((px & 0xFFu) << 16) |
             ((px & 0xFFu) << 8) | (px & 0xFFu);
    case 40:  // A8P8: alpha high byte, index low byte
      return ((px & 0xFF00u) << 16) | ((px & 0xFFu) << 16) |
             ((px & 0xFFu) << 8) | (px & 0xFFu);
    case 41: {  // P8: raw index expanded gray for CPU fills
      return 0xFF000000u | ((px & 0xFFu) << 16) | ((px & 0xFFu) << 8) |
             (px & 0xFFu);
    }
    case 20:
      return 0xFF000000u | ((px & 0xFFu) << 16) | (((px >> 8) & 0xFFu) << 8) |
             ((px >> 16) & 0xFFu);
    case 22:  // X8R8G8B8 has no alpha channel: converting to A8 is opaque
      return px | 0xFF000000u;
    default:
      return px;
  }
}
void store_px(u8* row, int x, u32 fmt, u32 color) {
  const u32 bpp = fmt_bpp(fmt);
  const u32 v = pack_px(fmt, color);
  if (bpp == 1) {
    row[x] = (u8)v;
  } else if (bpp == 2) {
    const u16 p16 = (u16)v;
    memcpy(row + (size_t)x * 2u, &p16, 2u);
  } else if (bpp == 3) {
    row[(size_t)x * 3u] = (u8)v;
    row[(size_t)x * 3u + 1u] = (u8)(v >> 8);
    row[(size_t)x * 3u + 2u] = (u8)(v >> 16);
  } else {
    memcpy(row + (size_t)x * 4u, &v, 4u);
  }
}
u32 load_px(const u8* row, int x, u32 fmt) {
  const u32 bpp = fmt_bpp(fmt);
  u32 raw = 0;
  if (bpp == 1) {
    raw = row[x];
  } else if (bpp == 2) {
    u16 p16 = 0;
    memcpy(&p16, row + (size_t)x * 2u, 2u);
    raw = p16;
  } else if (bpp == 3) {
    raw = (u32)row[(size_t)x * 3u] | ((u32)row[(size_t)x * 3u + 1u] << 8) |
          ((u32)row[(size_t)x * 3u + 2u] << 16);
  } else {
    memcpy(&raw, row + (size_t)x * 4u, 4u);
  }
  return unpack_px(fmt, raw);
}
// Fill a standalone surface's CPU store (Clear target mirror) in the
// surface's own encoding. Only level 0 of a plain surface is addressed; the
// bounds check keeps a bad pitch/format from overrunning the store.
void fill_surface_cpu(d8_obj* o, u32 color) {
  if (!o || o->kind != 4 || !o->cpu || !o->cpu_bytes) return;
  if (fmt_is_dxt(o->fmt)) return;
  const u32 pitch = fmt_pitch(o->w, o->fmt);
  const u32 bpp = fmt_bpp(o->fmt);
  if (!pitch || !bpp || !o->w || !o->h) return;
  if ((size_t)pitch * (size_t)o->h > o->cpu_bytes) return;
  for (u32 y = 0; y < o->h; ++y) {
    u8* row = o->cpu + (size_t)y * pitch;
    for (u32 x = 0; x < o->w; ++x) store_px(row, (int)x, o->fmt, color);
  }
}
// bytes in one mip level (one face / whole volume)
u32 level_bytes(u32 w, u32 h, u32 depth, u32 fmt, u32 level) {
  const u32 mw = mip_dim(w, level), mh = mip_dim(h, level);
  const u32 md = depth > 1 ? mip_dim(depth, level) : 1u;
  const u32 pitch = fmt_pitch(mw, fmt);
  const u32 rows = fmt_is_dxt(fmt) ? (mh + 3u) / 4u : mh;
  return pitch * rows * md;
}
u32 full_levels(u32 w, u32 h, u32 depth) {
  u32 m = w > h ? w : h;
  if (depth > m) m = depth;
  u32 n = 1;
  while (m > 1) { m >>= 1; ++n; }
  return n;
}
// byte offset of (face, level) inside a texture's CPU store
u32 sub_offset(const d8_obj* base, u32 face, u32 level) {
  const u32 faces = base->kind == 5 ? 6u : 1u;
  u32 off = 0;
  for (u32 f = 0; f < faces; ++f)
    for (u32 l = 0; l < base->levels; ++l) {
      if (f == face && l == level) return off;
      off += level_bytes(base->w, base->h, base->depth, base->fmt, l);
    }
  return off;
}
u32 store_bytes(u32 kind, u32 w, u32 h, u32 depth, u32 fmt, u32 levels) {
  u32 total = 0;
  const u32 faces = kind == 5 ? 6u : 1u;
  for (u32 f = 0; f < faces; ++f)
    for (u32 l = 0; l < levels; ++l)
      total += level_bytes(w, h, depth, fmt, l);
  return total;
}

void obj_release_storage(d8_obj* o);

d8_obj* obj_alloc(const void** vtbl, u32 handle, u32 kind,
                  u32 w = 0, u32 h = 0, u32 fmt = 0) {
  d8_obj* o = nullptr;
  for (u32 i = 0; i < g_pool_count && !o; ++i)
    if (!g_pool[i].slot_used) o = &g_pool[i];
  if (!o) {
    if (g_pool_count >= k_max_objs) return nullptr;
    o = &g_pool[g_pool_count++];
  }
  memset(o, 0, sizeof(*o));
  o->slot_used = 1;
  o->vtbl = vtbl;
  o->refcount = 1;
  o->handle = handle;
  o->kind = kind;
  o->w = w;
  o->h = h;
  o->fmt = fmt;
  o->depth = 1;
  o->levels = 1;
  return o;
}
void obj_free(d8_obj* o) {
  // pool slots are recycled (slot_used = 0); live objects never move
  obj_release_storage(o);
  o->vtbl = nullptr;
  o->slot_used = 0;
}

struct gpu_obj {
  u32 alive, kind, w, h, levels, bytes, usage, fmt;
};
constexpr u32 k_max_gpu = 512;
gpu_obj g_gpu[k_max_gpu];
u32 g_gpu_count = 0;

u32 gpu_alloc(u32 kind, u32 w, u32 h, u32 levels, u32 bytes, u32 usage, u32 fmt) {
  if (g_gpu_count >= k_max_gpu) return 0;
  gpu_obj& g = g_gpu[g_gpu_count];
  g.alive = 1;
  g.kind = kind;
  g.w = w;
  g.h = h;
  g.levels = levels ? levels : 1;
  g.bytes = bytes;
  g.usage = usage;
  g.fmt = fmt;
  return ++g_gpu_count;  // handles are 1-based (0 = null)
}
gpu_obj* gpu_at(u32 h) {
  if (!h || h > g_gpu_count) return nullptr;
  return g_gpu[h - 1].alive ? &g_gpu[h - 1] : nullptr;
}

// active draw state
u32 g_stream_vb = 0;
u32 g_index_ib = 0;
u32 g_cur_fvf = 0;
u32 g_vs_handle = 0;
u32 g_ps_handle = 0;
u32 g_last_draw = 0;
u32 g_ib_base_vertex = 0;  // D3D8's SetIndices carries BaseVertexIndex

// scratch backing for locks when no host backend is bound (offline tests)
u8 g_scratch[1 << 20];


d8_obj* g_d3d8_root = nullptr;   // IDirect3D8
d8_obj* g_dev = nullptr;         // IDirect3DDevice8
d8_obj* g_backbuffer = nullptr;  // IDirect3DSurface8
d8_obj* g_depthstencil = nullptr;// implicit depth-stencil surface

// ---- device creation / presentation state ----
u32 g_dev_adapter = 0;
u32 g_dev_type = 1;
void* g_dev_hwnd = nullptr;
u32 g_dev_behavior = 0;
u8 g_pp[56] = {};          // D3DPRESENT_PARAMETERS (x64 layout, HWND at +24)
bool g_pp_set = false;
u32 g_bb_w = 0, g_bb_h = 0, g_bb_fmt = 21;
u32 g_ds_fmt = 0;
bool g_auto_ds = false;

// D3DPRESENT_PARAMETERS on x64:
//  +0 W +4 H +8 Format +12 Count +16 MultiSample +20 SwapEffect +24 HWND(8)
//  +32 Windowed +36 EnableAutoDepthStencil +40 AutoDepthStencilFormat
//  +44 Flags +48 RefreshRate +52 PresentationInterval
u32 pp_u32(u32 off) { u32 v; memcpy(&v, g_pp + off, 4); return v; }

// ---- private data (SetPrivateData / GetPrivateData / FreePrivateData) ----
struct d8_priv {
  u8 guid[16];
  u8* data;
  u32 size;
  u32 flags;
  d8_priv* next;
};
void priv_free_all(d8_obj* o) {
  d8_priv* p = o->priv;
  while (p) {
    d8_priv* n = p->next;
    if ((p->flags & 1u /*D3DSPD_IUNKNOWN*/) && p->data) {
      void* unk = nullptr;
      memcpy(&unk, p->data, sizeof(void*));
      if (unk) {
        typedef u32(TRT_GUEST_ABI * rel_fn)(void*);
        ((rel_fn)(*(void***)unk)[2])(unk);
      }
    }
    free(p->data);
    free(p);
    p = n;
  }
  o->priv = nullptr;
}
void obj_release_storage(d8_obj* o) {
  if (o->owns_cpu && o->cpu) free(o->cpu);
  o->cpu = nullptr;
  o->cpu_bytes = 0;
  if (o->charged) {
    trt_mem_budget_discharge_gpu(o->charged_class, o->charged);
    o->charged = 0;
  }
  priv_free_all(o);
}
u32 d8_gpu_class_for_kind(u32 kind) {
  switch (kind) {
    case 2: case 3: return TRT_GPU_CLASS_BUFFER;   // vb / ib
    case 4: return TRT_GPU_CLASS_SURFACE;          // surface / RT / DS
    default: return TRT_GPU_CLASS_TEXTURE;         // tex / cube / volume
  }
}
// Allocate CPU backing for a resource (zero-filled, like a fresh D3D
// surface), charged to the memory governor first: the store is real
// RAM on the unified console pool. Returns false on governor refusal
// (named D3DERR_OUTOFVIDEOMEMORY at the create site) or calloc failure
// — the old shape silently handed back a null store with S_OK.
// Re-attach (Reset resizing implicit surfaces) discharges the old
// charge before making the new one.
bool obj_attach_cpu(d8_obj* o, u32 bytes) {
  if (!bytes) bytes = 4;
  if (o->charged) {
    trt_mem_budget_discharge_gpu(o->charged_class, o->charged);
    o->charged = 0;
  }
  const u32 cls = d8_gpu_class_for_kind(o->kind);
  if (trt_mem_budget_charge_gpu(cls, bytes) != 0) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d8: CPU backing store of %u bytes refused by the memory "
             "governor -> D3DERR_OUTOFVIDEOMEMORY",
             bytes);
    trt_core_log(line);
    o->cpu = nullptr;
    o->cpu_bytes = 0;
    o->owns_cpu = 0;
    o->bytes = bytes;
    return false;
  }
  o->cpu = (u8*)calloc(1, bytes);
  o->cpu_bytes = o->cpu ? bytes : 0;
  o->owns_cpu = o->cpu ? 1u : 0u;
  o->bytes = bytes;
  if (!o->cpu) {
    trt_mem_budget_discharge_gpu(cls, bytes);
    return false;
  }
  o->charged = bytes;
  o->charged_class = cls;
  return true;
}


}  // namespace

// forward declarations: vtables at the bottom (SDK order)
extern "C" {
extern const void* g_d3d8_vtbl[16];
extern const void* g_dev8_vtbl[97];
extern const void* g_tex8_vtbl[19];
extern const void* g_vb8_vtbl[14];
extern const void* g_ib8_vtbl[14];
extern const void* g_surf8_vtbl[15];
extern const void* g_cube8_vtbl[19];
extern const void* g_voltex8_vtbl[19];
extern const void* g_vol8_vtbl[11];
extern const void* g_swap8_vtbl[5];
}

extern "C" {

// the D3D8 bridge owns no hooks: it drives the ONE backend bind the host
// made through trt_d3d9_set_hooks (same struct, same GPU objects)
static inline const d3d9_hooks& hooks() {
  static const d3d9_hooks k_none{};
  const d3d9_hooks* h = trt_d3d9_hooks_get();
  return h ? *h : k_none;
}

void d8_rollback_create(d8_obj* o, u32 hnd) {
  if (hnd) {
    if (hooks().release) hooks().release(hnd, hooks().user);
    if (gpu_at(hnd)) g_gpu[hnd - 1].alive = 0;
  }
  if (o) obj_free(o);
}

// ---- IUnknown ----
int TRT_GUEST_ABI d8_QI(void* self, const void*, void** ppv) {
  if (!ppv) return D3DERR_INVALIDCALL_;
  d8_obj* o = (d8_obj*)self;
  *ppv = self;
  ++o->refcount;
  return D3D_OK_;
}
u32 TRT_GUEST_ABI d8_AR(void* self) { return ++((d8_obj*)self)->refcount; }
u32 TRT_GUEST_ABI d8_Rel(void* self) {
  d8_obj* o = (d8_obj*)self;
  if (o->refcount) --o->refcount;
  if (o->refcount == 0 && o != (d8_obj*)g_d3d8_root &&
      o != (d8_obj*)g_dev && !o->implicit) {
    d8_obj* parent = o->parent;
    if (!parent) {
      if (hooks().release && o->handle) hooks().release(o->handle, hooks().user);
      if (gpu_at(o->handle)) g_gpu[o->handle - 1].alive = 0;
    }
    obj_free(o);
    if (parent) d8_Rel(parent);  // views hold a reference on their container
  }
  return o->refcount;
}

// ---- IDirect3D8 (16 slots) ----
int TRT_GUEST_ABI d8_RegisterSoftwareDevice(void*, void* init) {
  char line[160];
  snprintf(line, sizeof(line),
           "d3d8: RegisterSoftwareDevice(%p) -> D3DERR_INVALIDCALL "
           "(no software rasterizer)",
           init);
  log_line(line);
  return D3DERR_INVALIDCALL_;
}
u32 TRT_GUEST_ABI d8_GetAdapterCount(void*) { return 1; }
int TRT_GUEST_ABI d8_GetAdapterIdentifier(void*, u32, u32, void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  // D3DADAPTER_IDENTIFIER8: Driver[512] at 0, Description[512] at 0x200
  memset(out, 0, 0x2A0);
  memcpy((char*)out, "Tiramisu8On11", 14);
  memcpy((char*)out + 0x200, "Tiramisu D3D8 -> D3D11 bridge", 30);
  return D3D_OK_;
}
// Adapter modes: the desktop mode first, then the classic DX8 fullscreen
// sizes, each in X8R8G8B8, R5G6B5 and A8R8G8B8 (D3D8 enumerates per format).
struct d8_mode { u32 w, h, fmt; };
u32 d8_build_modes(d8_mode* out, u32 cap) {
  static const u32 k_sizes[][2] = {{640, 480},  {800, 600},   {1024, 768},
                                   {1152, 864}, {1280, 720},  {1280, 960},
                                   {1280, 1024}, {1600, 1200}};
  static const u32 k_fmts[] = {21u, 23u, 22u};  // X8R8G8B8, R5G6B5, A8R8G8B8
  u32 n = 0;
  const u32 dw = hooks().width ? hooks().width : 1280u;
  const u32 dh = hooks().height ? hooks().height : 720u;
  if (n < cap) out[n++] = d8_mode{dw, dh, 21u};
  for (const auto& sz : k_sizes) {
    for (u32 f : k_fmts) {
      if (sz[0] == dw && sz[1] == dh && f == 21u) continue;
      if (n < cap) out[n++] = d8_mode{sz[0], sz[1], f};
    }
  }
  return n;
}
u32 TRT_GUEST_ABI d8_GetAdapterModeCount(void*, u32 adapter) {
  if (adapter != 0) return 0;
  d8_mode modes[64];
  return d8_build_modes(modes, 64);
}
int TRT_GUEST_ABI d8_EnumAdapterModes(void*, u32 adapter, u32 mode, void* out) {
  if (!out || adapter != 0) return D3DERR_INVALIDCALL_;
  d8_mode modes[64];
  const u32 n = d8_build_modes(modes, 64);
  if (mode >= n) return D3DERR_INVALIDCALL_;
  // D3DDISPLAYMODE { UINT Width, Height, RefreshRate; FORMAT Format; }
  u32* p = (u32*)out;
  p[0] = modes[mode].w;
  p[1] = modes[mode].h;
  p[2] = 60;
  p[3] = modes[mode].fmt;
  return D3D_OK_;
}
int TRT_GUEST_ABI d8_GetAdapterDisplayMode(void*, u32 adapter, void* out) {
  if (!out || adapter != 0) return D3DERR_INVALIDCALL_;
  u32* p = (u32*)out;
  p[0] = hooks().width ? hooks().width : 1280u;
  p[1] = hooks().height ? hooks().height : 720u;
  p[2] = 60;
  p[3] = 21;  // D3DFMT_X8R8G8B8
  return D3D_OK_;
}
bool d8_known_format(u32 fmt) {
  switch (fmt) {
    case 20: case 21: case 22: case 23: case 24: case 25: case 26: case 27:
    case 28: case 29: case 30: case 31: case 32: case 35: case 36:
    case 40: case 41: case 50: case 51: case 52: case 60:
    case 70: case 71: case 73: case 75: case 77: case 79: case 80:
    case 100: case 101: case 102:
    case TRT_FOURCC_DXT1: case TRT_FOURCC_DXT2: case TRT_FOURCC_DXT3:
    case TRT_FOURCC_DXT4: case TRT_FOURCC_DXT5:
    case TRT_FOURCC_ATI1: case TRT_FOURCC_ATI2:
      return true;
    default:
      return false;
  }
}
int TRT_GUEST_ABI d8_CheckDeviceType(void*, u32 adapter, u32 type, u32 adapter_fmt,
                                     u32 bb_fmt, int windowed) {
  (void)windowed;
  if (adapter != 0) return D3DERR_INVALIDCALL_;
  if (type != 1u && type != 2u) return D3DERR_INVALIDCALL_;
  if (!d8_known_format(adapter_fmt) || !d8_known_format(bb_fmt)) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d8: CheckDeviceType(adapter_fmt=%u bb_fmt=%u) -> "
             "D3DERR_NOTAVAILABLE (unknown format)",
             adapter_fmt, bb_fmt);
    log_line(line);
    return D3DERR_NOTIMPL_;  // D3DERR_NOTAVAILABLE
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI d8_CheckDeviceFormat(void*, u32 adapter, u32 type,
                                       u32 adapter_fmt, u32 usage, u32 rtype,
                                       u32 fmt) {
  (void)usage; (void)rtype;
  if (adapter != 0 || (type != 1u && type != 2u)) return D3DERR_INVALIDCALL_;
  if (!d8_known_format(adapter_fmt) || !d8_known_format(fmt)) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d8: CheckDeviceFormat(adapter_fmt=%u fmt=%u) -> "
             "D3DERR_NOTAVAILABLE (unknown format)",
             adapter_fmt, fmt);
    log_line(line);
    return D3DERR_NOTIMPL_;  // D3DERR_NOTAVAILABLE
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI d8_CheckDeviceMultiSampleType(void*, u32 adapter, u32 type,
                                                u32 fmt, int windowed,
                                                u32 ms) {
  (void)fmt; (void)windowed;
  if (adapter != 0 || (type != 1u && type != 2u)) return D3DERR_INVALIDCALL_;
  if (ms == 0u) return D3D_OK_;  // D3DMULTISAMPLE_NONE
  // the bridge does not implement multisampling: report it unavailable
  char line[160];
  snprintf(line, sizeof(line),
           "d3d8: CheckDeviceMultiSampleType(fmt=%u ms=%u) -> "
           "D3DERR_NOTAVAILABLE (no MSAA)",
           fmt, ms);
  log_line(line);
  return D3DERR_NOTIMPL_;
}
int TRT_GUEST_ABI d8_CheckDepthStencilMatch(void*, u32, u32, u32, u32, u32) {
  return D3D_OK_;
}
int TRT_GUEST_ABI d8_GetDeviceCaps(void*, u32 adapter, u32 devtype,
                                   void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  // D3DCAPS8 (d3d8caps.h, 212 bytes; same head layout as D3DCAPS9 through
  // MaxPixelShaderValue) filled to backend truth. The old version wrote
  // ~12 fields at shifted offsets (DevCaps landed in PrimitiveMiscCaps,
  // MaxTextureWidth in LineCaps, shader versions past the end of the
  // struct, versions encoded 0x00010000/0x00010400 instead of
  // D3DVS_VERSION(1,1)=0xFFFE0101 / D3DPS_VERSION(1,4)=0xFFFF0104) and
  // memset 0x100 bytes over a 0xD4 struct. Same backend as D3D9
  // (src/host/d3d9_backend.hpp), so the shared fields match bridge_d3d9;
  // differences are D3D8-era: VS1.1/PS1.4, no MRT/scissor caps, and
  // MaxStreams=1 because only stream 0's buffer reaches the backend draw
  // (streams 1..15 are stored in g_d8_streams but never bound).
  memset(out, 0, 0xD4);  // sizeof(D3DCAPS8); never write past the struct
  u32* p = (u32*)out;
  float* f = (float*)out;
  p[0x00 / 4] = devtype ? devtype : 1u;  // DeviceType (HAL)
  p[0x04 / 4] = adapter;                 // AdapterOrdinal
  p[0x08 / 4] = 0x00020000;  // Caps: READ_SCANLINE
  p[0x0C / 4] = 0x30080000;  // Caps2: CANRENDERWINDOWED|MANAGERESOURCE|
                             //        DYNAMICTEXTURES
  p[0x10 / 4] = 0x00000020;  // Caps3: ALPHA_FULLSCREEN_FLIP_OR_DISCARD
  p[0x14 / 4] = 0x80000001;  // PresentationIntervals: IMMEDIATE|ONE
  p[0x18 / 4] = 0;           // CursorCaps: no hardware cursor
  p[0x1C / 4] = 0x0009AE90;  // DevCaps: as D3D9 (HW transform+shaders;
                             //   FFP lighting not computed, see below)
  p[0x20 / 4] = 0x00005872;  // PrimitiveMiscCaps: MASKZ|CULLNONE|CULLCW|
                             //   CULLCCW|COLORWRITEENABLE|CLIPTLVERTS|BLENDOP
  p[0x24 / 4] = 0x00400110;  // RasterCaps: ZTEST|ANISOTROPY|
                             //   COLORPERSPECTIVE (no fog/W-buffer/scissor)
  p[0x28 / 4] = 0xFF;        // ZCmpCaps: all 8 compares (w2b_cmp)
  p[0x2C / 4] = 0x7FF;       // SrcBlendCaps: ZERO..SRCALPHASAT (map_blend)
  p[0x30 / 4] = 0x3FF;       // DestBlendCaps: ZERO..INVDESTCOLOR
  p[0x34 / 4] = 0;           // AlphaCmpCaps: no alpha test in backend
  p[0x38 / 4] = 0x8;         // ShadeCaps: COLORGOURAUDRGB
  p[0x3C / 4] = 0x1E95;      // TextureCaps: PERSPECTIVE|ALPHA|
                             //   TEXREPEATNOTSCALEDBYSIZE|PROJECTED|CUBEMAP|
                             //   VOLUMEMAP|MIPMAP|MIPCUBEMAP|MIPVOLUMEMAP
  p[0x40 / 4] = 0x03070700;  // TextureFilterCaps: MINF/MAGF point+linear+
  p[0x44 / 4] = 0x03070700;  // CubeTextureFilterCaps   aniso, MIPF point+
  p[0x48 / 4] = 0x03070700;  // VolumeTextureFilterCaps linear (one sampler)
  p[0x4C / 4] = 0x3F;        // TextureAddressCaps: WRAP|MIRROR|CLAMP|
                             //   BORDER|INDEPENDENTUV|MIRRORONCE
  p[0x50 / 4] = 0x3F;        // VolumeTextureAddressCaps
  p[0x54 / 4] = 0x7;         // LineCaps: TEXTURE|ZTEST|BLEND
  p[0x58 / 4] = 8192;        // MaxTextureWidth
  p[0x5C / 4] = 8192;        // MaxTextureHeight
  p[0x60 / 4] = 2048;        // MaxVolumeExtent
  p[0x64 / 4] = 8192;        // MaxTextureRepeat
  p[0x68 / 4] = 8192;        // MaxTextureAspectRatio
  p[0x6C / 4] = 16;          // MaxAnisotropy
  f[0x70 / 4] = 1.0e10f;     // MaxVertexW
  f[0x74 / 4] = -32768.0f;   // GuardBandLeft
  f[0x78 / 4] = -32768.0f;   // GuardBandTop
  f[0x7C / 4] = 32768.0f;    // GuardBandRight
  f[0x80 / 4] = 32768.0f;    // GuardBandBottom
  f[0x84 / 4] = 0.0f;        // ExtentsAdjust
  p[0x88 / 4] = 0x1;         // StencilCaps: KEEP only (ops dropped)
  p[0x8C / 4] = 8;           // FVFCaps: 8 texcoord sets
  p[0x90 / 4] = 0xF;         // TextureOpCaps: DISABLE|SELECTARG1|SELECTARG2|
                             //   MODULATE (FFP is diffuse*tex0 only)
  // Retained at 8 like D3D9: TSS state stored for 8 stages but FFP stage
  // compositing beyond stage 0 is not done; 1 makes era titles refuse to
  // start. Known retained overclaim, flagged in the finish-everything log.
  p[0x94 / 4] = 8;           // MaxTextureBlendStages
  p[0x98 / 4] = 8;           // MaxSimultaneousTextures
  p[0x9C / 4] = 0;           // VertexProcessingCaps: no FFP texgen/fog/lights
  p[0xA0 / 4] = 0;           // MaxActiveLights: FFP lighting not computed
  p[0xA4 / 4] = 0;           // MaxUserClipPlanes: stored, never consumed
  p[0xA8 / 4] = 0;           // MaxVertexBlendMatrices: no FFP skinning
  p[0xAC / 4] = 0;           // MaxVertexBlendMatrixIndex
  f[0xB0 / 4] = 1.0f;        // MaxPointSize: point size not honoured
  p[0xB4 / 4] = 0x00FFFFFF;  // MaxPrimitiveCount
  p[0xB8 / 4] = 0x00FFFFFF;  // MaxVertexIndex (32-bit indices supported)
  p[0xBC / 4] = 1;           // MaxStreams: only stream 0 reaches the draw
  p[0xC0 / 4] = 2048;        // MaxStreamStride
  p[0xC4 / 4] = 0xFFFE0101;  // VertexShaderVersion: D3DVS_VERSION(1,1)
  p[0xC8 / 4] = 96;          // MaxVertexShaderConst (VS1.1 spec)
  p[0xCC / 4] = 0xFFFF0104;  // PixelShaderVersion: D3DPS_VERSION(1,4)
  f[0xD0 / 4] = 1.0f;        // MaxPixelShaderValue (PS1.x range)
  return D3D_OK_;
}
void* TRT_GUEST_ABI d8_GetAdapterMonitor(void*, u32) { return (void*)0x11; }

// Direct3DCreate8(SDKVersion) -> IDirect3D8*  (module entry point)
void* TRT_GUEST_ABI trt_Direct3DCreate8(u32 sdk_version) {
  char line[128];
  snprintf(line, sizeof(line), "d3d8: Direct3DCreate8(sdk=%u) -> bridge",
           sdk_version);
  trt_core_log(line);
  if (!g_d3d8_root) {
    g_d3d8_root = obj_alloc(g_d3d8_vtbl, 0, 0);
    if (!g_d3d8_root) return nullptr;
  }
  ++g_d3d8_root->refcount;
  return g_d3d8_root;
}

// CreateDevice(adapter, type, hFocusWindow, BehaviorFlags,
//              D3DPRESENT_PARAMETERS*, out IDirect3DDevice8*)
void d8_apply_defaults();
extern u32 g_d8_vp[6];
int TRT_GUEST_ABI d8_CreateDevice(void*, u32 adapter, u32 dev_type, void* hwnd,
                                  u32 flags, void* pp, void** out_dev) {
  (void)adapter; (void)hwnd;
  char line[192];
  snprintf(line, sizeof(line),
           "d3d8: CreateDevice(type=%u flags=0x%x) -> bridge device",
           dev_type, flags);
  trt_core_log(line);
  if (!out_dev || !pp) return D3DERR_INVALIDCALL_;
  if (!hooks().present) {
    log_line("d3d8: CreateDevice -> D3DERR_NOTIMPL (no host D3D11 backend bound)");
    return D3DERR_NOTIMPL_;  // no host backend bound
  }
  // D3DPRESENT_PARAMETERS8: +0 BackBufferWidth, +4 Height (same head)
  u32* p = (u32*)pp;
  g_dev_adapter = adapter;
  g_dev_type = dev_type;
  g_dev_hwnd = hwnd;
  g_dev_behavior = flags;
  memcpy(g_pp, pp, sizeof(g_pp));
  g_pp_set = true;
  g_bb_w = p[0] ? p[0] : hooks().width;
  g_bb_h = p[1] ? p[1] : hooks().height;
  g_bb_fmt = p[2] ? p[2] : 21u;
  g_auto_ds = pp_u32(36) != 0;
  g_ds_fmt = pp_u32(40);
  if (hooks().set_viewport) {
    d3d9_viewport vp{0, 0, p[0], p[1], 0.f, 1.f};
    if (!vp.w || !vp.h) { vp.w = hooks().width; vp.h = hooks().height; }
    hooks().set_viewport(&vp, hooks().user);
  }
  if (!g_dev) {
    g_dev = obj_alloc(g_dev8_vtbl, 0, 0);
    if (!g_dev) return refuse_notimpl("CreateDevice: device alloc failed");
    d8_apply_defaults();
    u32 vp[6] = {0, 0, g_bb_w, g_bb_h, 0, 0x3F800000u};
    memcpy(g_d8_vp, vp, sizeof(vp));
  }
  ++g_dev->refcount;
  *out_dev = g_dev;
  return D3D_OK_;
}

// ---- resource creation (device slots 20-27) ----
u32 norm_levels(u32 levels, u32 w, u32 h, u32 d) {
  const u32 full = full_levels(w, h, d);
  if (!levels) return full;
  return levels > full ? full : levels;
}

int TRT_GUEST_ABI dev8_CreateTexture(void*, u32 w, u32 h, u32 levels, u32 usage,
                                     u32 fmt, u32 pool, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!w || !h) return D3DERR_INVALIDCALL_;
  const u32 lv = norm_levels(levels, w, h, 1);
  const u32 hnd = hooks().create_tex
                      ? hooks().create_tex(w, h, lv, usage, fmt, hooks().user)
                      : gpu_alloc(1, w, h, lv, 0, usage, fmt);
  d8_obj* o = obj_alloc(g_tex8_vtbl, hnd, 1, w, h, fmt);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  o->levels = lv;
  o->usage = usage;
  o->pool = pool;
  if (!obj_attach_cpu(o, store_bytes(1, w, h, 1, fmt, lv))) {
    d8_rollback_create(o, hnd);
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  *out = o;
  char line[160];
  snprintf(line, sizeof(line), "d3d8: CreateTexture(%ux%u fmt=%u) -> h%u", w,
           h, fmt, hnd);
  trt_core_log(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CreateCubeTexture(void*, u32 edge, u32 levels, u32 usage,
                                         u32 fmt, u32 pool, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!edge) return D3DERR_INVALIDCALL_;
  const u32 lv = norm_levels(levels, edge, edge, 1);
  const u32 hnd = hooks().create_tex_ex
                      ? hooks().create_tex_ex(8, edge, edge, 6, lv, usage, fmt,
                                              hooks().user)
                      : gpu_alloc(5, edge, edge, lv, 0, usage, fmt);
  d8_obj* o = obj_alloc(g_cube8_vtbl, hnd, 5, edge, edge, fmt);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  o->levels = lv;
  o->usage = usage;
  o->pool = pool;
  if (!obj_attach_cpu(o, store_bytes(5, edge, edge, 1, fmt, lv))) {
    d8_rollback_create(o, hnd);
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CreateVolumeTexture(void*, u32 w, u32 h, u32 depth,
                                           u32 levels, u32 usage, u32 fmt,
                                           u32 pool, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!w || !h || !depth) return D3DERR_INVALIDCALL_;
  const u32 lv = norm_levels(levels, w, h, depth);
  const u32 hnd = hooks().create_tex_ex
                      ? hooks().create_tex_ex(6, w, h, depth, lv, usage, fmt,
                                              hooks().user)
                      : gpu_alloc(6, w, h, lv, 0, usage, fmt);
  d8_obj* o = obj_alloc(g_voltex8_vtbl, hnd, 6, w, h, fmt);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  o->depth = depth;
  o->levels = lv;
  o->usage = usage;
  o->pool = pool;
  if (!obj_attach_cpu(o, store_bytes(6, w, h, depth, fmt, lv))) {
    d8_rollback_create(o, hnd);
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CreateVertexBuffer(void*, u32 bytes, u32 usage, u32 fvf,
                                          u32 pool, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!bytes) return D3DERR_INVALIDCALL_;
  const u32 hnd = hooks().create_buf
                      ? hooks().create_buf(bytes, 0, hooks().user)
                      : gpu_alloc(2, 0, 0, 1, bytes, usage, fvf);
  d8_obj* o = obj_alloc(g_vb8_vtbl, hnd, 2);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  o->usage = usage;
  o->pool = pool;
  o->fvf = fvf;
  o->fmt = 100;  // D3DFMT_VERTEXDATA
  if (!obj_attach_cpu(o, bytes)) {  // d8 vb/ib governor refusal
    d8_rollback_create(o, hnd);
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CreateIndexBuffer(void*, u32 bytes, u32 usage, u32 fmt,
                                         u32 pool, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!bytes) return D3DERR_INVALIDCALL_;
  const u32 hnd = hooks().create_buf
                      ? hooks().create_buf(bytes, 1, hooks().user)
                      : gpu_alloc(3, 0, 0, 1, bytes, usage, fmt);
  d8_obj* o = obj_alloc(g_ib8_vtbl, hnd, 3);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  o->usage = usage;
  o->pool = pool;
  o->fmt = fmt ? fmt : 101u;  // D3DFMT_INDEX16
  if (!obj_attach_cpu(o, bytes)) {  // d8 vb/ib governor refusal
    d8_rollback_create(o, hnd);
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  *out = o;
  return D3D_OK_;
}
d8_obj* make_surface(u32 hnd, u32 w, u32 h, u32 fmt, u32 usage, u32 pool) {
  d8_obj* o = obj_alloc(g_surf8_vtbl, hnd, 4, w, h, fmt);
  if (!o) return nullptr;
  o->usage = usage;
  o->pool = pool;
  if (!obj_attach_cpu(o, level_bytes(w, h, 1, fmt, 0))) {
    obj_free(o);
    return nullptr;  // governor refusal already logged, named
  }
  return o;
}
int TRT_GUEST_ABI dev8_CreateRenderTarget(void*, u32 w, u32 h, u32 fmt,
                                          u32 multi, int lockable, void** out) {
  (void)multi;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!w || !h) return D3DERR_INVALIDCALL_;
  const u32 hnd = hooks().create_tex
                      ? hooks().create_tex(w, h, 1, 1 /*RENDERTARGET*/, fmt,
                                           hooks().user)
                      : gpu_alloc(4, w, h, 1, 0, 1, fmt);
  d8_obj* o = make_surface(hnd, w, h, fmt, 1u /*RENDERTARGET*/, 0u /*DEFAULT*/);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  if (lockable) o->usage |= 0;  // lockable RTs lock the same CPU store
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CreateDepthStencilSurface(void*, u32 w, u32 h, u32 fmt,
                                                 u32 multi, void** out) {
  (void)multi;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!w || !h) return D3DERR_INVALIDCALL_;
  const u32 hnd = hooks().create_tex
                      ? hooks().create_tex(w, h, 1, 2 /*DEPTHSTENCIL*/, fmt,
                                           hooks().user)
                      : gpu_alloc(4, w, h, 1, 0, 2, fmt);
  d8_obj* o = make_surface(hnd, w, h, fmt, 2u /*DEPTHSTENCIL*/, 0u);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CreateImageSurface(void*, u32 w, u32 h, u32 fmt,
                                          void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!w || !h) return D3DERR_INVALIDCALL_;
  const u32 hnd = hooks().create_tex
                      ? hooks().create_tex(w, h, 1, 0, fmt, hooks().user)
                      : gpu_alloc(1, w, h, 1, 0, 0, fmt);
  d8_obj* o = make_surface(hnd, w, h, fmt, 0u, 2u /*SYSTEMMEM scratch*/);
  if (!o) return refuse_notimpl("create: object/surface alloc failed");
  o->pool = 3;  // D3DPOOL_SCRATCH
  *out = o;
  char line[96];
  snprintf(line, sizeof(line), "d3d8: CreateImageSurface(%ux%u)", w, h);
  trt_core_log(line);
  return D3D_OK_;
}

// ---- shaders are DWORD handles in D3D8 ----
// D3D8 vertex-shader handles always have bit 0 set; an even "handle" passed
// to SetVertexShader is an FVF code. Pixel-shader handles are separate.
constexpr u32 k_max_shaders = 256;
struct d8_shader {
  u32 alive;
  u32 refs;
  u32 is_ps;
  u32* decl;
  u32 decl_dwords;
  u32* code;
  u32 code_dwords;
  u64 charged;  // governor GPU shader charge (decl + code copies)
};
d8_shader g_shaders[k_max_shaders];
float g_vs_const[256][4] = {};
float g_ps_const[32][4] = {};

// state-block recording hooks (defined with the state-block code below)
bool sb_recording();
void sb_note_vs(u32 handle);
void sb_note_ps(u32 handle);

u32 shader_copy_until(const u32* src, u32 end_token, u32 cap, u32** out) {
  *out = nullptr;
  if (!src) return 0;
  u32 n = 0;
  while (n < cap && src[n] != end_token) ++n;
  if (n < cap) ++n;  // include the terminator
  u32* buf = (u32*)malloc(sizeof(u32) * n);
  if (!buf) return 0;
  memcpy(buf, src, sizeof(u32) * n);
  *out = buf;
  return n;
}
d8_shader* shader_lookup(u32 handle, u32 is_ps) {
  u32 idx;
  if (is_ps) {
    if (!handle || (handle & 1u)) return nullptr;
    idx = handle >> 1;
  } else {
    if (!(handle & 1u)) return nullptr;
    idx = handle >> 1;
  }
  if (!idx || idx > k_max_shaders) return nullptr;
  d8_shader* sh = &g_shaders[idx - 1];
  return (sh->alive && sh->is_ps == is_ps) ? sh : nullptr;
}
u32 shader_alloc(u32 is_ps) {
  for (u32 i = 0; i < k_max_shaders; ++i) {
    if (!g_shaders[i].alive) {
      memset(&g_shaders[i], 0, sizeof(d8_shader));
      g_shaders[i].alive = 1;
      g_shaders[i].refs = 1;
      g_shaders[i].is_ps = is_ps;
      const u32 idx = i + 1;
      return is_ps ? (idx << 1) : ((idx << 1) | 1u);
    }
  }
  return 0;
}

int TRT_GUEST_ABI dev8_CreateVertexShader(void*, const u32* declaration,
                                          const u32* code, u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  const u32 h = shader_alloc(0);
  if (!h) return refuse_notimpl("CreateVertexShader: shader slot alloc failed");
  d8_shader* sh = shader_lookup(h, 0);
  sh->decl_dwords = shader_copy_until(declaration, 0xFFFFFFFFu, 256, &sh->decl);
  sh->code_dwords = shader_copy_until(code, 0x0000FFFFu, 4096, &sh->code);
  sh->charged = (u64)(sh->decl_dwords + sh->code_dwords) * 4u;
  if (trt_mem_budget_charge_gpu(TRT_GPU_CLASS_SHADER, sh->charged) != 0) {
    free(sh->decl);
    free(sh->code);
    sh->decl = nullptr;
    sh->code = nullptr;
    sh->charged = 0;
    sh->alive = 0;
    *out = 0;
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  *out = h;
  char line[96];
  snprintf(line, sizeof(line), "d3d8: CreateVertexShader -> h%u", h);
  trt_core_log(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CreatePixelShader(void*, const u32* code, u32* out) {
  if (!out || !code) return D3DERR_INVALIDCALL_;
  const u32 h = shader_alloc(1);
  if (!h) return refuse_notimpl("CreatePixelShader: shader slot alloc failed");
  d8_shader* sh = shader_lookup(h, 1);
  sh->code_dwords = shader_copy_until(code, 0x0000FFFFu, 4096, &sh->code);
  sh->charged = (u64)sh->code_dwords * 4u;
  if (trt_mem_budget_charge_gpu(TRT_GPU_CLASS_SHADER, sh->charged) != 0) {
    free(sh->code);
    sh->code = nullptr;
    sh->charged = 0;
    sh->alive = 0;
    *out = 0;
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  *out = h;
  char line[96];
  snprintf(line, sizeof(line), "d3d8: CreatePixelShader -> h%u", h);
  trt_core_log(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetVertexShader(void*, u32 handle) {
  if ((handle & 1u) && !shader_lookup(handle, 0)) return D3DERR_INVALIDCALL_;
  if (sb_recording()) {
    sb_note_vs(handle);
    return D3D_OK_;
  }
  g_vs_handle = handle;
  // D3D8's FVF path: bit 0 clear => the handle is a plain FVF
  if (handle && !(handle & 1u)) {
    g_cur_fvf = handle;
    if (hooks().set_fvf) hooks().set_fvf(handle, hooks().user);
  } else if (hooks().set_shader) {
    hooks().set_shader(0, handle, hooks().user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetVertexShader(void*, u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = g_vs_handle;
  return D3D_OK_;
}
int shader_delete(u32 handle, u32 is_ps) {
  d8_shader* sh = shader_lookup(handle, is_ps);
  if (!sh) return D3DERR_INVALIDCALL_;
  if (sh->refs) --sh->refs;
  if (!sh->refs) {
    if (sh->charged) {
      trt_mem_budget_discharge_gpu(TRT_GPU_CLASS_SHADER, sh->charged);
      sh->charged = 0;
    }
    free(sh->decl);
    free(sh->code);
    sh->decl = nullptr;
    sh->code = nullptr;
    sh->alive = 0;
    if (!is_ps && g_vs_handle == handle) g_vs_handle = 0;
    if (is_ps && g_ps_handle == handle) g_ps_handle = 0;
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_DeleteVertexShader(void*, u32 handle) {
  return shader_delete(handle, 0);
}
int TRT_GUEST_ABI dev8_SetPixelShader(void*, u32 handle) {
  if (handle && !shader_lookup(handle, 1)) return D3DERR_INVALIDCALL_;
  if (sb_recording()) {
    sb_note_ps(handle);
    return D3D_OK_;
  }
  g_ps_handle = handle;
  if (hooks().set_shader) hooks().set_shader(1, handle, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetPixelShader(void*, u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = g_ps_handle;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_DeletePixelShader(void*, u32 handle) {
  return shader_delete(handle, 1);
}
int set_shader_const(u32 is_ps, u32 reg, const void* data, u32 count) {
  if (!count) return D3D_OK_;
  if (!data) return D3DERR_INVALIDCALL_;
  const u32 limit = is_ps ? 32u : 256u;
  if (reg >= limit || count > limit - reg) return D3DERR_INVALIDCALL_;
  float (*dst)[4] = is_ps ? g_ps_const : g_vs_const;
  memcpy(dst + reg, data, sizeof(float) * 4 * count);
  if (hooks().set_shader_const_f)
    hooks().set_shader_const_f(is_ps, reg, (const float*)data, count,
                               hooks().user);
  return D3D_OK_;
}
int get_shader_const(u32 is_ps, u32 reg, void* data, u32 count) {
  if (!count) return D3D_OK_;
  if (!data) return D3DERR_INVALIDCALL_;
  const u32 limit = is_ps ? 32u : 256u;
  if (reg >= limit || count > limit - reg) return D3DERR_INVALIDCALL_;
  const float (*src)[4] = is_ps ? g_ps_const : g_vs_const;
  memcpy(data, src + reg, sizeof(float) * 4 * count);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetVertexShaderConstant(void*, u32 reg, const void* data,
                                               u32 count) {
  return set_shader_const(0, reg, data, count);
}
int TRT_GUEST_ABI dev8_GetVertexShaderConstant(void*, u32 reg, void* data,
                                               u32 count) {
  return get_shader_const(0, reg, data, count);
}
int TRT_GUEST_ABI dev8_SetPixelShaderConstant(void*, u32 reg, const void* data,
                                              u32 count) {
  return set_shader_const(1, reg, data, count);
}
int TRT_GUEST_ABI dev8_GetPixelShaderConstant(void*, u32 reg, void* data,
                                              u32 count) {
  return get_shader_const(1, reg, data, count);
}
int shader_get_blob(u32 handle, u32 is_ps, u32 which, void* data, u32* size) {
  d8_shader* sh = shader_lookup(handle, is_ps);
  if (!sh) return D3DERR_INVALIDCALL_;
  const u32* src = which ? sh->code : sh->decl;
  const u32 bytes = (which ? sh->code_dwords : sh->decl_dwords) * 4u;
  if (!data) {
    if (!size) return D3DERR_INVALIDCALL_;
    *size = bytes;
    return D3D_OK_;
  }
  if (size && *size < bytes) {
    *size = bytes;
    return D3DERR_INVALIDCALL_;
  }
  if (bytes) memcpy(data, src, bytes);
  if (size) *size = bytes;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetVertexShaderDeclaration(void*, u32 handle, void* data,
                                                  u32* size) {
  return shader_get_blob(handle, 0, 0, data, size);
}
int TRT_GUEST_ABI dev8_GetVertexShaderFunction(void*, u32 handle, void* data,
                                               u32* size) {
  return shader_get_blob(handle, 0, 1, data, size);
}
int TRT_GUEST_ABI dev8_GetPixelShaderFunction(void*, u32 handle, void* data,
                                              u32* size) {
  return shader_get_blob(handle, 1, 1, data, size);
}

// ---- state marshalling ----
struct d8_xf_slot {
  u32 kind;
  float m[16];
  bool used;
};
d8_xf_slot g_d8_xfs[32] = {};
u32 g_d8_vp[6] = {0, 0, 1280, 720, 0, 0x3F800000u};
u32 g_d8_rs[256] = {};
u32 g_d8_tss[8][33] = {};
float g_d8_material[17] = {};
constexpr u32 k_d8_max_lights = 16;
u32 g_d8_lights[k_d8_max_lights][26] = {};
int g_d8_light_enabled[k_d8_max_lights] = {};
float g_d8_clip_planes[6][4] = {};
u32 g_d8_clip_status[2] = {};
u32 g_d8_cur_palette = 0;
d8_obj* g_d8_tex[8] = {};          // bound textures per stage
d8_obj* g_d8_streams[16] = {};     // bound vertex streams
u32 g_d8_stream_stride[16] = {};
d8_obj* g_d8_ib = nullptr;         // bound index buffer
d8_obj* g_d8_rt = nullptr;         // current render target (null = back buffer)
d8_obj* g_d8_ds = nullptr;         // current depth stencil (null = implicit)
bool g_d8_ds_none = false;         // SetRenderTarget(rt, NULL) unbound the DS
bool g_in_scene = false;
u8 g_palettes[256][256 * 4] = {};
u16 g_d8_gamma_ramp[3 * 256] = {};
bool g_d8_gamma_set = false;

// ---- state blocks (DWORD tokens in D3D8) ----
// While recording, state setters are captured into the block and NOT applied
// to the device (D3D8 semantics). ApplyStateBlock replays them.
enum : u8 {
  SB_RS = 1, SB_TSS, SB_TEX, SB_XF, SB_VP, SB_VS, SB_PS, SB_STREAM, SB_INDICES,
  SB_MAT, SB_LIGHT, SB_LIGHTEN, SB_CLIP, SB_VSC, SB_PSC
};
struct sb_entry {
  u8 op;
  u32 a, b, c;
  float f[17];
  void* obj;
};
constexpr u32 k_sb_cap = 1024;
struct d8_sb {
  u32 alive;
  u32 n;
  sb_entry* e;
};
constexpr u32 k_max_sb = 128;
d8_sb g_sbs[k_max_sb];
bool g_sb_rec = false;
sb_entry* g_sb_build = nullptr;
u32 g_sb_build_n = 0;

bool sb_recording() { return g_sb_rec; }

void sb_push(const sb_entry& in) {
  if (!g_sb_build) return;
  // replace an earlier capture of the same state
  for (u32 i = 0; i < g_sb_build_n; ++i) {
    sb_entry& e = g_sb_build[i];
    if (e.op == in.op && e.a == in.a && e.b == in.b &&
        (in.op != SB_VSC && in.op != SB_PSC)) {
      e = in;
      return;
    }
  }
  if (g_sb_build_n < k_sb_cap) g_sb_build[g_sb_build_n++] = in;
}
sb_entry sb_make(u8 op, u32 a, u32 b, u32 c) {
  sb_entry e;
  memset(&e, 0, sizeof(e));
  e.op = op; e.a = a; e.b = b; e.c = c;
  return e;
}
void sb_note_vs(u32 handle) { sb_push(sb_make(SB_VS, handle, 0, 0)); }
void sb_note_ps(u32 handle) { sb_push(sb_make(SB_PS, handle, 0, 0)); }

bool xf_lookup(u32 kind, float* out) {
  for (const auto& slot : g_d8_xfs) {
    if (slot.used && slot.kind == kind) {
      memcpy(out, slot.m, sizeof(slot.m));
      return true;
    }
  }
  return false;
}

int TRT_GUEST_ABI dev8_SetTransform(void*, u32 kind, const void* m) {
  if (!m) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_entry e = sb_make(SB_XF, kind, 0, 0);
    memcpy(e.f, m, 64);
    sb_push(e);
    return D3D_OK_;
  }
  for (auto& slot : g_d8_xfs) {
    if (slot.used && slot.kind == kind) {
      memcpy(slot.m, m, sizeof(slot.m));
      break;
    }
    if (!slot.used) {
      slot.used = true;
      slot.kind = kind;
      memcpy(slot.m, m, sizeof(slot.m));
      break;
    }
  }
  if (hooks().set_transform)
    hooks().set_transform(kind, (const float*)m, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetTransform(void*, u32 kind, void* m_out) {
  if (!m_out) return D3DERR_INVALIDCALL_;
  for (const auto& slot : g_d8_xfs) {
    if (slot.used && slot.kind == kind) {
      memcpy(m_out, slot.m, sizeof(slot.m));
      return D3D_OK_;
    }
  }
  static constexpr float k_ident[16] = {1, 0, 0, 0, 0, 1, 0, 0,
                                        0, 0, 1, 0, 0, 0, 0, 1};
  memcpy(m_out, k_ident, sizeof(k_ident));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetViewport(void*, const void* vp) {
  if (!vp) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_entry e = sb_make(SB_VP, 0, 0, 0);
    memcpy(e.f, vp, 24);
    sb_push(e);
    return D3D_OK_;
  }
  memcpy(g_d8_vp, vp, sizeof(g_d8_vp));
  if (hooks().set_viewport)
    hooks().set_viewport((const d3d9_viewport*)vp, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetViewport(void*, void* vp_out) {
  if (!vp_out) return D3DERR_INVALIDCALL_;
  memcpy(vp_out, g_d8_vp, sizeof(g_d8_vp));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetRenderState(void*, u32 state, u32 value) {
  if (state >= 256u) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_push(sb_make(SB_RS, state, value, 0));
    return D3D_OK_;
  }
  g_d8_rs[state] = value;
  if (hooks().set_rs) hooks().set_rs(state, value, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetRenderState(void*, u32 state, u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = (state < 256u) ? g_d8_rs[state] : 0u;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetTexture(void*, u32 stage, void* tex) {
  if (stage >= 8u) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_entry e = sb_make(SB_TEX, stage, 0, 0);
    e.obj = tex;
    sb_push(e);
    return D3D_OK_;
  }
  g_d8_tex[stage] = (d8_obj*)tex;
  const u32 hnd = tex ? ((d8_obj*)tex)->handle : 0;
  if (hooks().set_texture) hooks().set_texture(stage, hnd, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetTextureStageState(void*, u32 stage, u32 state,
                                            u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = (stage < 8u && state < 33u) ? g_d8_tss[stage][state] : 0u;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetTextureStageState(void*, u32 stage, u32 state,
                                            u32 value) {
  if (stage >= 8u || state >= 33u) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_push(sb_make(SB_TSS, stage, state, value));
    return D3D_OK_;
  }
  g_d8_tss[stage][state] = value;
  if (hooks().set_sampler) hooks().set_sampler(stage, state, value, hooks().user);
  return D3D_OK_;
}

// ---- frame lifecycle ----
d8_obj* implicit_backbuffer();
d8_obj* implicit_depthstencil();
int TRT_GUEST_ABI dev8_BeginScene(void*) {
  if (g_in_scene) return D3DERR_INVALIDCALL_;
  g_in_scene = true;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_EndScene(void*) {
  if (!g_in_scene) return D3DERR_INVALIDCALL_;
  g_in_scene = false;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_Clear(void*, u32 count, const void* rects, u32 flags,
                             u32 color, float z, u32 stencil) {
  // Mirror the target clear into the current target's CPU store (native
  // encoding, alpha included) so GetFrontBuffer/CopyRects read back what
  // Clear painted instead of stale zeroes. Rect clears stay backend-only.
  if ((flags & 1u /*D3DCLEAR_TARGET*/) && !count && !rects) {
    d8_obj* tgt = g_d8_rt ? g_d8_rt : implicit_backbuffer();
    if (tgt) fill_surface_cpu(tgt, color);
  }
  if (hooks().clear) hooks().clear(flags, color, z, stencil, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_Present(void*, const void*, const void*, const void*,
                               void*) {
  // Layers onto the shared d3d9 host present hook; tag the source so
  // telemetry counts it as D3D8, not D3D9 (telemetry_present.h). The
  // host backend reports the real Present result; no backend bound =
  // nothing on screen = not counted.
  if (hooks().present) {
    trt_telemetry_present_source(TRT_PRESENT_D3D8);
    hooks().present(hooks().user);
    trt_telemetry_present_source(-1);
  }
  return D3D_OK_;
}

int TRT_GUEST_ABI dev8_SetRenderTarget(void*, void* rt, void* zstencil) {
  // D3D8: a NULL render target keeps the current one; NULL depth stencil
  // disables depth testing.
  if (rt) {
    d8_obj* r = (d8_obj*)rt;
    if (r->kind != 4) return D3DERR_INVALIDCALL_;
    g_d8_rt = r->implicit && r == g_backbuffer ? nullptr : r;
    if (hooks().set_render_target)
      hooks().set_render_target(0, r->handle, hooks().user);
  }
  if (zstencil) {
    d8_obj* z = (d8_obj*)zstencil;
    g_d8_ds = (z->implicit && z == g_depthstencil) ? nullptr : z;
    g_d8_ds_none = false;
    if (hooks().set_depth_stencil)
      hooks().set_depth_stencil(z->handle, hooks().user);
  } else {
    g_d8_ds = nullptr;
    g_d8_ds_none = true;
    if (hooks().set_depth_stencil) hooks().set_depth_stencil(0, hooks().user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetRenderTarget(void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  d8_obj* r = g_d8_rt ? g_d8_rt : implicit_backbuffer();
  if (!r) return refuse_notimpl("GetRenderTarget: implicit backbuffer alloc failed");
  ++r->refcount;
  *out = r;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetDepthStencilSurface(void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (g_d8_ds) {
    ++g_d8_ds->refcount;
    *out = g_d8_ds;
    return D3D_OK_;
  }
  if (g_d8_ds_none || !g_auto_ds) return (int)0x88760866;  // D3DERR_NOTFOUND
  d8_obj* z = implicit_depthstencil();
  if (!z) return refuse_notimpl("GetDepthStencilSurface: implicit DS alloc failed");
  ++z->refcount;
  *out = z;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_Reset(void*, void* pp) {
  if (!pp) return D3DERR_INVALIDCALL_;
  memcpy(g_pp, pp, sizeof(g_pp));
  g_pp_set = true;
  u32* p = (u32*)pp;
  g_bb_w = p[0] ? p[0] : hooks().width;
  g_bb_h = p[1] ? p[1] : hooks().height;
  g_bb_fmt = p[2] ? p[2] : 21u;
  g_auto_ds = pp_u32(36) != 0;
  g_ds_fmt = pp_u32(40);
  // resize the implicit surfaces in place (their identity is stable)
  if (g_backbuffer) {
    d8_obj* b = g_backbuffer;
    if (b->owns_cpu && b->cpu) free(b->cpu);
    b->cpu = nullptr;
    b->w = g_bb_w; b->h = g_bb_h; b->fmt = g_bb_fmt;
    obj_attach_cpu(b, level_bytes(g_bb_w, g_bb_h, 1, g_bb_fmt, 0));
  }
  if (g_depthstencil) {
    d8_obj* z = g_depthstencil;
    if (z->owns_cpu && z->cpu) free(z->cpu);
    z->cpu = nullptr;
    z->w = g_bb_w; z->h = g_bb_h; z->fmt = g_ds_fmt ? g_ds_fmt : 75u;
    obj_attach_cpu(z, level_bytes(z->w, z->h, 1, z->fmt, 0));
  }
  // Reset restores the device to its default state
  g_d8_rt = nullptr;
  g_d8_ds = nullptr;
  g_d8_ds_none = false;
  g_in_scene = false;
  d8_apply_defaults();
  u32 vp[6] = {0, 0, g_bb_w, g_bb_h, 0, 0x3F800000u};
  memcpy(g_d8_vp, vp, sizeof(vp));
  if (hooks().set_viewport) {
    d3d9_viewport v{0, 0, g_bb_w, g_bb_h, 0.f, 1.f};
    hooks().set_viewport(&v, hooks().user);
  }
  log_line("d3d8: Reset -> D3D_OK (device-lost recovery)");
  return D3D_OK_;
}
d8_obj* implicit_backbuffer() {
  if (!g_backbuffer) {
    g_backbuffer = make_surface(0, g_bb_w ? g_bb_w : 1280u,
                                g_bb_h ? g_bb_h : 720u, g_bb_fmt, 1u, 0u);
    if (!g_backbuffer) return nullptr;
    g_backbuffer->implicit = 1;
  }
  return g_backbuffer;
}
d8_obj* implicit_depthstencil() {
  if (!g_depthstencil) {
    const u32 f = g_ds_fmt ? g_ds_fmt : 75u;  // D3DFMT_D24S8
    g_depthstencil = make_surface(0, g_bb_w ? g_bb_w : 1280u,
                                  g_bb_h ? g_bb_h : 720u, f, 2u, 0u);
    if (!g_depthstencil) return nullptr;
    g_depthstencil->implicit = 1;
  }
  return g_depthstencil;
}
int TRT_GUEST_ABI dev8_GetBackBuffer(void*, u32 index, u32, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (index != 0) return D3DERR_INVALIDCALL_;  // D3D8 has one back buffer
  d8_obj* b = implicit_backbuffer();
  if (!b) return refuse_notimpl("GetBackBuffer: implicit backbuffer alloc failed");
  ++b->refcount;
  *out = b;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetFrontBuffer(void*, void* dest) {
  if (!dest) return D3DERR_INVALIDCALL_;
  d8_obj* d = (d8_obj*)dest;
  if (d->kind != 4) return D3DERR_INVALIDCALL_;
  d8_obj* b = implicit_backbuffer();
  if (!b || !b->cpu || !d->cpu) {
    return refuse_invalidcall(
        "GetFrontBuffer: no CPU store on backbuffer or destination");
  }
  // Row-aware copy through D3DCOLOR: the destination may be smaller than the
  // backbuffer (D3D8 allows any-image-surface dest) and its format may differ
  // (X8R8G8B8 backbuffer -> A8R8G8B8 / R5G6B5 image surface), so a raw
  // whole-buffer memcpy would drop alpha and mis-order channels.
  const u32 spitch = fmt_pitch(b->w, b->fmt);
  const u32 dpitch = fmt_pitch(d->w, d->fmt);
  if (!spitch || !dpitch) return D3DERR_INVALIDCALL_;
  if (fmt_is_dxt(b->fmt) || fmt_is_dxt(d->fmt))
    return refuse_invalidcall("GetFrontBuffer: compressed surface unsupported");
  const u32 rows = b->h < d->h ? b->h : d->h;
  const u32 cols = b->w < d->w ? b->w : d->w;
  if ((size_t)spitch * b->h > b->cpu_bytes ||
      (size_t)dpitch * d->h > d->cpu_bytes)
    return refuse_invalidcall("GetFrontBuffer: CPU store smaller than surface");
  if (b->fmt == d->fmt) {
    for (u32 y = 0; y < rows; ++y)
      memcpy(d->cpu + (size_t)y * dpitch, b->cpu + (size_t)y * spitch,
             (size_t)cols * fmt_bpp(b->fmt));
  } else {
    for (u32 y = 0; y < rows; ++y) {
      const u8* srow = b->cpu + (size_t)y * spitch;
      u8* drow = d->cpu + (size_t)y * dpitch;
      for (u32 x = 0; x < cols; ++x)
        store_px(drow, (int)x, d->fmt, load_px(srow, (int)x, b->fmt));
    }
  }
  char line[128];
  snprintf(line, sizeof(line),
           "d3d8: GetFrontBuffer -> D3D_OK (%ux%u -> %ux%u)", b->w, b->h, d->w,
           d->h);
  log_line(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetCreationParameters(void*, void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  // D3DDEVICE_CREATION_PARAMETERS (x64): +0 AdapterOrdinal, +4 DeviceType,
  // +8 hFocusWindow (8 bytes), +16 BehaviorFlags
  memset(out, 0, 24);
  memcpy((u8*)out + 0, &g_dev_adapter, 4);
  memcpy((u8*)out + 4, &g_dev_type, 4);
  memcpy((u8*)out + 8, &g_dev_hwnd, sizeof(void*));
  memcpy((u8*)out + 16, &g_dev_behavior, 4);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetRasterStatus(void*, void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  u32* p = (u32*)out;  // D3DRASTER_STATUS { BOOL InVBlank; UINT ScanLine; }
  p[0] = 0;
  p[1] = 0;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_TestCooperativeLevel(void*) { return D3D_OK_; }
int TRT_GUEST_ABI dev8_GetDirect3D(void*, void** out) {
  if (!out || !g_d3d8_root) return D3DERR_INVALIDCALL_;
  ++g_d3d8_root->refcount;
  *out = g_d3d8_root;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetDeviceCaps(void* self, void* out) {
  (void)self;
  return d8_GetDeviceCaps(nullptr, 0, 0, out);
}
int TRT_GUEST_ABI dev8_GetDisplayMode(void*, void* out) {
  return d8_GetAdapterDisplayMode(nullptr, 0, out);
}
void TRT_GUEST_ABI dev8_SetCursorPosition(void*, u32, u32, u32) {}
int TRT_GUEST_ABI dev8_ShowCursor(void*, int b) { return b; }
int TRT_GUEST_ABI dev8_SetCursorProperties(void*, u32, u32, void*) {
  return D3D_OK_;
}
u32 TRT_GUEST_ABI dev8_GetAvailableTextureMem(void*) {
  // Governor-consistent like D3D9, capped at 512MiB: D3D8-era titles size
  // pools (and signed-int math) for 64-128MB cards.
  const u64 dedicated = trt_adapter_dedicated_bytes();
  const u64 committed = trt_mem_budget_committed();
  u64 avail = dedicated > committed ? dedicated - committed : 0;
  if (avail < (64ULL << 20)) avail = 64ULL << 20;
  if (avail > (512ULL << 20)) avail = 512ULL << 20;
  return (u32)avail;
}
int TRT_GUEST_ABI dev8_ResourceManagerDiscardBytes(void*, u32 bytes) {
  // No separate managed pool here (resources are guest-owned), so the
  // honest discard is the governor's cache evictors: real bytes freed
  // and logged, not a silent no-op success.
  const u64 reclaimed = trt_mem_budget_pressure_evict_now(90);
  char line[160];
  snprintf(line, sizeof(line),
           "d3d8: ResourceManagerDiscardBytes(%u) reclaimed %llu KB via "
           "governor cache evictors",
           bytes, (unsigned long long)(reclaimed / 1024ULL));
  trt_core_log(line);
  return D3D_OK_;
}

// ---- draws. D3D8's DrawIndexedPrimitive has NO base-vertex argument;
// it lives in SetIndices ----
int TRT_GUEST_ABI dev8_DrawPrimitive(void*, u32 prim, u32 start_v, u32 count) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  if (hooks().draw)
    hooks().draw(prim, g_stream_vb, 0, 0, start_v, count * 3 + 1, 0, count,
                 hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_DrawIndexedPrimitive(void*, u32 prim, u32 min_idx,
                                            u32 num_verts, u32 start_idx,
                                            u32 count) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  if (hooks().draw)
    hooks().draw(prim, g_stream_vb, g_index_ib, g_ib_base_vertex, min_idx,
                 num_verts, start_idx, count, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_DrawPrimitiveUP(void*, u32 prim, u32 count,
                                       const void* verts, u32 stride) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  if (hooks().draw_up && verts && stride) {
    hooks().draw_up(prim, verts, stride, trt_d3d9_prim_verts(prim, count),
                    nullptr, 0, 0, count, hooks().user);
  } else if (hooks().draw) {
    hooks().draw(prim, 0, 0, 0, 0, count * 3 + 1, 0, count, hooks().user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_DrawIndexedPrimitiveUP(void*, u32 prim, u32 min_idx,
                                              u32 num_verts, u32 count,
                                              const void* indices, u32 idx_fmt,
                                              const void* verts, u32 stride) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  if (hooks().draw_up && verts && stride) {
    const u32 icount = indices ? trt_d3d9_prim_verts(prim, count) : 0;
    hooks().draw_up(prim, verts, stride, min_idx + num_verts, indices,
                    idx_fmt == 102 ? 1u : 0u, icount, count, hooks().user);
  } else if (hooks().draw) {
    hooks().draw(prim, 0, 0, 0, min_idx, num_verts, 0, count, hooks().user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetStreamSource(void*, u32 stream, void* vb, u32 stride) {
  if (stream >= 16u) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_entry e = sb_make(SB_STREAM, stream, stride, 0);
    e.obj = vb;
    sb_push(e);
    return D3D_OK_;
  }
  g_d8_streams[stream] = (d8_obj*)vb;
  g_d8_stream_stride[stream] = stride;
  if (stream == 0) g_stream_vb = vb ? ((d8_obj*)vb)->handle : 0;
  if (hooks().set_stream_stride)
    hooks().set_stream_stride(stream, stride, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetIndices(void*, void* ib, u32 base_vertex) {
  if (g_sb_rec) {
    sb_entry e = sb_make(SB_INDICES, base_vertex, 0, 0);
    e.obj = ib;
    sb_push(e);
    return D3D_OK_;
  }
  g_d8_ib = (d8_obj*)ib;
  g_index_ib = ib ? ((d8_obj*)ib)->handle : 0;
  g_ib_base_vertex = base_vertex;
  return D3D_OK_;
}

// ---- surface CPU access helpers ----
struct d8_rect { i32 l, t, r, b; };

// the object whose CPU store holds this surface's pixels, and the offset
const d8_obj* surf_base(const d8_obj* o) { return o->parent ? o->parent : o; }
u8* surf_bits(d8_obj* o, u32* pitch, u32* rows) {
  const d8_obj* base = surf_base(o);
  u8* store = o->parent ? o->parent->cpu : o->cpu;
  if (!store) return nullptr;
  const u32 mw = mip_dim(base->w, o->level);
  const u32 mh = mip_dim(base->h, o->level);
  *pitch = fmt_pitch(mw, base->fmt);
  *rows = fmt_is_dxt(base->fmt) ? (mh + 3u) / 4u : mh;
  if (o->parent) {
    const u32 off = sub_offset(base, o->face, o->level);
    if (off >= base->cpu_bytes) return nullptr;
    return store + off;
  }
  return store;
}
u32 surf_fmt(const d8_obj* o) { return surf_base(o)->fmt; }

// host upload of a locked subresource (texture/cube/volume views and buffers)
void host_sync_after_unlock(d8_obj* o, u32 level) {
  if (!hooks().unlock) return;
  if (hooks().unlock_sub && o->cpu && (o->kind == 1 || o->parent)) {
    u32 pitch = 0, rows = 0;
    u8* bits = surf_bits(o->kind == 1 ? o : o, &pitch, &rows);
    if (o->kind == 1) {
      // plain texture: address the requested level
      const u32 off = sub_offset(o, 0, level);
      bits = (o->cpu && off < o->cpu_bytes) ? o->cpu + off : nullptr;
      pitch = (u32)fmt_pitch(mip_dim(o->w, level), o->fmt);
      const u32 mh = mip_dim(o->h, level);
      rows = fmt_is_dxt(o->fmt) ? (mh + 3u) / 4u : mh;
    }
    if (bits) {
      const u32 slice = pitch * rows;
      hooks().unlock_sub(o->handle, o->face, o->kind == 1 ? level : o->level,
                         pitch, slice, bits, o->kind == 6 || o->kind == 7
                                                ? o->cpu_bytes : slice,
                         hooks().user);
      return;
    }
  }
  hooks().unlock(o->handle, hooks().user);
}

// ---- D3D8-only surface copy ----
void copy_surface_rect(d8_obj* src, const d8_rect* sr, d8_obj* dst, i32 dx,
                       i32 dy) {
  u32 sp = 0, srows = 0, dp = 0, drows = 0;
  u8* sb = surf_bits(src, &sp, &srows);
  u8* db = surf_bits(dst, &dp, &drows);
  if (!sb || !db) return;
  const u32 fmt = surf_fmt(src);
  const d8_obj* sbase = surf_base(src);
  const d8_obj* dbase = surf_base(dst);
  i32 sw = (i32)mip_dim(sbase->w, src->level);
  i32 sh = (i32)mip_dim(sbase->h, src->level);
  const i32 dw = (i32)mip_dim(dbase->w, dst->level);
  const i32 dh = (i32)mip_dim(dbase->h, dst->level);
  i32 l = 0, t = 0, r = sw, b = sh;
  if (sr) { l = sr->l; t = sr->t; r = sr->r; b = sr->b; }
  if (l < 0) l = 0;
  if (t < 0) t = 0;
  if (r > sw) r = sw;
  if (b > sh) b = sh;
  if (r <= l || b <= t) return;
  i32 w = r - l, h = b - t;
  if (dx < 0) { l -= dx; w += dx; dx = 0; }
  if (dy < 0) { t -= dy; h += dy; dy = 0; }
  if (dx + w > dw) w = dw - dx;
  if (dy + h > dh) h = dh - dy;
  if (w <= 0 || h <= 0) return;
  if (fmt_is_dxt(fmt)) {
    // block copy at 4x4 granularity
    const u32 bb = trt_texfmt_d3d9_block_bytes(fmt);
    for (i32 y = 0; y < (h + 3) / 4; ++y) {
      u8* srow = sb + (size_t)(t / 4 + y) * sp + (size_t)(l / 4) * bb;
      u8* drow = db + (size_t)(dy / 4 + y) * dp + (size_t)(dx / 4) * bb;
      memmove(drow, srow, (size_t)((w + 3) / 4) * bb);
    }
    return;
  }
  const u32 bpp = fmt_bpp(fmt);
  for (i32 y = 0; y < h; ++y) {
    u8* srow = sb + (size_t)(t + y) * sp + (size_t)l * bpp;
    u8* drow = db + (size_t)(dy + y) * dp + (size_t)dx * bpp;
    memmove(drow, srow, (size_t)w * bpp);
  }
}

int TRT_GUEST_ABI dev8_CopyRects(void*, void* src, const void* src_rects,
                                 u32 count, void* dst, const void* dst_points) {
  char line[96];
  snprintf(line, sizeof(line), "d3d8: CopyRects (%u rects)", count);
  trt_core_log(line);
  // NULL surfaces: nothing to copy (legacy callers/tests rely on D3D_OK)
  if (!src || !dst) return (!src && !dst) ? D3D_OK_ : D3DERR_INVALIDCALL_;
  d8_obj* so = (d8_obj*)src;
  d8_obj* dO = (d8_obj*)dst;
  if (so->kind != 4 || dO->kind != 4)
    return refuse_invalidcall("CopyRects: argument is not a surface");
  if (surf_fmt(so) != surf_fmt(dO)) {
    char why[192];
    snprintf(why, sizeof(why),
             "CopyRects: format mismatch src=%u dst=%u (D3D8 requires matching "
             "formats)",
             surf_fmt(so), surf_fmt(dO));
    return refuse_invalidcall(why);
  }
  const d8_rect* rects = (const d8_rect*)src_rects;
  const i32* pts = (const i32*)dst_points;  // POINT { LONG x, y; }
  if (!rects || !count) {
    // zero rectangles = copy the whole source surface
    copy_surface_rect(so, nullptr, dO, 0, 0);
  } else {
    for (u32 i = 0; i < count; ++i) {
      const i32 dx = pts ? pts[i * 2] : 0;
      const i32 dy = pts ? pts[i * 2 + 1] : 0;
      copy_surface_rect(so, &rects[i], dO, dx, dy);
    }
  }
  if (hooks().copy_rect && dO->handle) {
    // The D3D11 backend copy needs the real extent: 0x0 was a silent
    // zero-size copy, so the palette/pattern never reached the host texture.
    const int sw = (int)mip_dim(so->w, so->level);
    const int sh = (int)mip_dim(so->h, so->level);
    hooks().copy_rect(dO->handle, dO->level, 0, 0, so->handle, so->level, 0, 0,
                      sw, sh, hooks().user);
  }
  host_sync_after_unlock(dO, dO->level);
  return D3D_OK_;
}

// UpdateTexture: copy matching levels from a source texture to a destination
int copy_texture_levels(d8_obj* src, d8_obj* dst) {
  if (!src->cpu || !dst->cpu) return D3DERR_INVALIDCALL_;
  if (src->fmt != dst->fmt) return D3DERR_INVALIDCALL_;
  // levels match from the smallest mip upward
  const u32 n = src->levels < dst->levels ? src->levels : dst->levels;
  const u32 faces = src->kind == 5 ? 6u : 1u;
  for (u32 f = 0; f < faces; ++f) {
    for (u32 i = 0; i < n; ++i) {
      const u32 sl = src->levels - n + i, dl = dst->levels - n + i;
      const u32 so = sub_offset(src, f, sl), dof = sub_offset(dst, f, dl);
      const u32 sb = level_bytes(src->w, src->h, src->depth, src->fmt, sl);
      const u32 db = level_bytes(dst->w, dst->h, dst->depth, dst->fmt, dl);
      const u32 cnt = sb < db ? sb : db;
      if (so + cnt > src->cpu_bytes || dof + cnt > dst->cpu_bytes) continue;
      memcpy(dst->cpu + dof, src->cpu + so, cnt);
      if (hooks().unlock_sub)
        hooks().unlock_sub(dst->handle, f, dl,
                           (u32)fmt_pitch(mip_dim(dst->w, dl), dst->fmt),
                           0, dst->cpu + dof, cnt, hooks().user);
    }
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_UpdateTexture(void*, void* src, void* dst) {
  // NULL surfaces: nothing to copy (legacy callers/tests rely on D3D_OK)
  if (!src || !dst) return (!src && !dst) ? D3D_OK_ : D3DERR_INVALIDCALL_;
  d8_obj* so = (d8_obj*)src;
  d8_obj* dO = (d8_obj*)dst;
  if (so->kind != dO->kind || (so->kind != 1 && so->kind != 5 && so->kind != 6))
    return D3DERR_INVALIDCALL_;
  return copy_texture_levels(so, dO);
}

// ---- locks (same shapes as d3d9's, through the same hooks) ----
int TRT_GUEST_ABI buf8_Lock(void* self, u32 offset, u32 bytes, void** data,
                            u32) {
  if (!data) return D3DERR_INVALIDCALL_;
  d8_obj* o = (d8_obj*)self;
  if (hooks().lock) {
    void* p = hooks().lock(o->handle, 0, offset, bytes, hooks().user);
    if (p) {
      *data = p;
      return D3D_OK_;
    }
  }
  if (!o->cpu) {
    if (offset >= sizeof(g_scratch)) return D3DERR_INVALIDCALL_;
    *data = g_scratch + offset;
    return D3D_OK_;
  }
  if (offset > o->cpu_bytes) return D3DERR_INVALIDCALL_;
  *data = o->cpu + offset;
  return D3D_OK_;
}
int TRT_GUEST_ABI buf8_Unlock(void* self) {
  d8_obj* o = (d8_obj*)self;
  if (hooks().unlock_sub && o->cpu)
    hooks().unlock_sub(o->handle, 0, 0, 0, 0, o->cpu, o->cpu_bytes,
                       hooks().user);
  else if (hooks().unlock)
    hooks().unlock(o->handle, hooks().user);
  return D3D_OK_;
}

// shared LockRect body for textures (level), surfaces, cube faces
int lock_rect_common(d8_obj* o, u32 face, u32 level, void* lr,
                     const void* rect) {
  if (!lr) return D3DERR_INVALIDCALL_;
  const d8_obj* base = o->parent ? o->parent : o;
  if (level >= base->levels) return D3DERR_INVALIDCALL_;
  if (face >= (base->kind == 5 ? 6u : 1u)) return D3DERR_INVALIDCALL_;
  // D3DLOCKED_RECT { INT Pitch; void* pBits; } — x64: pBits at +8
  u32 pitch = 0, rows = 0;
  u8* bits = nullptr;
  if (!o->parent && o->kind == 1 && hooks().lock && !o->cpu)
    bits = (u8*)hooks().lock(o->handle, level, 0, 0, hooks().user);
  if (!bits) {
    if (o->parent) {
      u32 p2 = 0;
      u8* b0 = surf_bits(o, &p2, &rows);
      // surf_bits uses the view's own level; recompute for explicit level
      bits = b0;
      pitch = p2;
      if (o->parent && (level != o->level || face != o->face)) {
        const u32 off = sub_offset(base, face, level);
        bits = (base->cpu && off < base->cpu_bytes) ? base->cpu + off : nullptr;
        pitch = (u32)fmt_pitch(mip_dim(base->w, level), base->fmt);
      }
    } else if (o->cpu) {
      const u32 off = (o->kind == 1 || o->kind == 5) ? sub_offset(o, face, level) : 0u;
      bits = off < o->cpu_bytes ? o->cpu + off : nullptr;
      pitch = (u32)fmt_pitch(mip_dim(o->w, level), o->fmt);
    }
  } else {
    pitch = (u32)fmt_pitch(mip_dim(o->w, level), o->fmt);
  }
  if (!bits) bits = g_scratch;
  if (!pitch) pitch = (u32)fmt_pitch(mip_dim(o->w, level), o->fmt);
  if (rect) {
    const d8_rect* rc = (const d8_rect*)rect;
    const u32 fmt = base->fmt;
    i32 x = rc->l < 0 ? 0 : rc->l, y = rc->t < 0 ? 0 : rc->t;
    if (fmt_is_dxt(fmt))
      bits += (size_t)(y / 4) * pitch +
              (size_t)(x / 4) * trt_texfmt_d3d9_block_bytes(fmt);
    else
      bits += (size_t)y * pitch + (size_t)x * fmt_bpp(fmt);
  }
  i32* p = (i32*)lr;
  p[0] = (i32)pitch;
  *(void**)(p + 2) = bits;
  return D3D_OK_;
}
int TRT_GUEST_ABI tex8_LockRect(void* self, u32 level, void* lr,
                                const void* rect, u32) {
  return lock_rect_common((d8_obj*)self, 0, level, lr, rect);
}
int TRT_GUEST_ABI tex8_UnlockRect(void* self, u32 level) {
  host_sync_after_unlock((d8_obj*)self, level);
  return D3D_OK_;
}
int TRT_GUEST_ABI surf8_LockRect(void* self, void* lr, const void* rect, u32) {
  d8_obj* o = (d8_obj*)self;
  return lock_rect_common(o, o->face, o->level, lr, rect);
}
int TRT_GUEST_ABI surf8_UnlockRect(void* self) {
  d8_obj* o = (d8_obj*)self;
  host_sync_after_unlock(o->parent ? o->parent : o, o->level);
  return D3D_OK_;
}
int TRT_GUEST_ABI cube8_LockRect(void* self, u32 face, u32 level, void* lr,
                                 const void* rect, u32) {
  return lock_rect_common((d8_obj*)self, face, level, lr, rect);
}
int TRT_GUEST_ABI cube8_UnlockRect(void* self, u32 face, u32 level) {
  d8_obj* o = (d8_obj*)self;
  if (hooks().unlock_sub && o->cpu) {
    const u32 off = sub_offset(o, face, level);
    const u32 pitch = (u32)fmt_pitch(mip_dim(o->w, level), o->fmt);
    if (off < o->cpu_bytes)
      hooks().unlock_sub(o->handle, face, level, pitch, 0, o->cpu + off,
                         level_bytes(o->w, o->h, 1, o->fmt, level),
                         hooks().user);
    return D3D_OK_;
  }
  if (hooks().unlock) hooks().unlock(o->handle, hooks().user);
  return D3D_OK_;
}

// volumes
int lock_box_common(d8_obj* o, u32 level, void* lb) {
  if (!lb) return D3DERR_INVALIDCALL_;
  const d8_obj* base = o->parent ? o->parent : o;
  if (level >= base->levels) return D3DERR_INVALIDCALL_;
  u8* store = o->parent ? o->parent->cpu : o->cpu;
  const u32 off = sub_offset(base, 0, level);
  u8* bits = (store && off < base->cpu_bytes) ? store + off : g_scratch;
  const u32 pitch = (u32)fmt_pitch(mip_dim(base->w, level), base->fmt);
  const u32 mh = mip_dim(base->h, level);
  const u32 rows = fmt_is_dxt(base->fmt) ? (mh + 3u) / 4u : mh;
  // D3DLOCKED_BOX { INT RowPitch; INT SlicePitch; void* pBits; }
  i32* p = (i32*)lb;
  p[0] = (i32)pitch;
  p[1] = (i32)(pitch * rows);
  *(void**)(p + 2) = bits;
  return D3D_OK_;
}
int TRT_GUEST_ABI voltex8_LockBox(void* self, u32 level, void* lb, const void*,
                                  u32) {
  return lock_box_common((d8_obj*)self, level, lb);
}
int TRT_GUEST_ABI voltex8_UnlockBox(void* self, u32 level) {
  d8_obj* o = (d8_obj*)self;
  if (hooks().unlock_sub && o->cpu) {
    const u32 off = sub_offset(o, 0, level);
    if (off < o->cpu_bytes)
      hooks().unlock_sub(o->handle, 0, level,
                         (u32)fmt_pitch(mip_dim(o->w, level), o->fmt),
                         0, o->cpu + off,
                         level_bytes(o->w, o->h, o->depth, o->fmt, level),
                         hooks().user);
    return D3D_OK_;
  }
  if (hooks().unlock) hooks().unlock(o->handle, hooks().user);
  return D3D_OK_;
}
int TRT_GUEST_ABI vol8_LockBox(void* self, void* lb, const void*, u32) {
  d8_obj* o = (d8_obj*)self;
  return lock_box_common(o, o->level, lb);
}
int TRT_GUEST_ABI vol8_UnlockBox(void* self) {
  d8_obj* o = (d8_obj*)self;
  return voltex8_UnlockBox(o->parent ? o->parent : o, o->level);
}

// ---- resource shared slots ----
int TRT_GUEST_ABI res8_GetDevice(void*, void** out) {
  if (!out || !g_dev) return D3DERR_INVALIDCALL_;
  ++g_dev->refcount;
  *out = g_dev;
  return D3D_OK_;
}
constexpr int D3DERR_NOTFOUND_ = (int)0x88760866;
constexpr int D3DERR_MOREDATA_ = (int)0x88760867;

d8_priv* priv_find(d8_obj* o, const void* guid) {
  for (d8_priv* p = o->priv; p; p = p->next)
    if (memcmp(p->guid, guid, 16) == 0) return p;
  return nullptr;
}
int TRT_GUEST_ABI res8_SetPrivateData(void* self, const void* guid,
                                      const void* data, u32 size, u32 flags) {
  if (!guid || (!data && size)) return D3DERR_INVALIDCALL_;
  // D3DSPD_IUNKNOWN with a null data pointer used to memcpy from null (crash).
  if ((flags & 1u) && !data)
    return refuse_invalidcall("SetPrivateData: D3DSPD_IUNKNOWN with null data");
  d8_obj* o = (d8_obj*)self;
  d8_priv* p = priv_find(o, guid);
  if (!p) {
    p = (d8_priv*)calloc(1, sizeof(d8_priv));
    if (!p) return refuse_notimpl("SetPrivateData: alloc failed");
    memcpy(p->guid, guid, 16);
    p->next = o->priv;
    o->priv = p;
  }
  free(p->data);
  p->data = nullptr;
  p->size = size;
  p->flags = flags;
  if (flags & 1u) {
    // D3DSPD_IUNKNOWN: the data is an IUnknown pointer; hold a reference
    void* unk = nullptr;
    memcpy(&unk, data, sizeof(void*));
    p->data = (u8*)malloc(sizeof(void*));
    if (p->data) memcpy(p->data, &unk, sizeof(void*));
    p->size = sizeof(void*);
    if (unk) {
      typedef u32(TRT_GUEST_ABI * ar_fn)(void*);
      ((ar_fn)(*(void***)unk)[1])(unk);
    }
  } else if (size) {
    p->data = (u8*)malloc(size);
    if (p->data) memcpy(p->data, data, size);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI res8_GetPrivateData(void* self, const void* guid, void* data,
                                      u32* size) {
  if (!guid || !size) return D3DERR_INVALIDCALL_;
  d8_priv* p = priv_find((d8_obj*)self, guid);
  if (!p) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d8: GetPrivateData -> D3DERR_NOTFOUND (no entry for guid)");
    log_line(line);
    return D3DERR_NOTFOUND_;
  }
  if (!data) {
    *size = p->size;
    return D3D_OK_;
  }
  if (*size < p->size) {
    *size = p->size;
    return D3DERR_MOREDATA_;
  }
  if (p->size && p->data) memcpy(data, p->data, p->size);
  *size = p->size;
  if ((p->flags & 1u) && p->data) {
    void* unk = nullptr;
    memcpy(&unk, p->data, sizeof(void*));
    if (unk) {
      typedef u32(TRT_GUEST_ABI * ar_fn)(void*);
      ((ar_fn)(*(void***)unk)[1])(unk);
    }
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI res8_FreePrivateData(void* self, const void* guid) {
  if (!guid) return D3DERR_INVALIDCALL_;
  d8_obj* o = (d8_obj*)self;
  d8_priv** link = &o->priv;
  while (*link) {
    d8_priv* p = *link;
    if (memcmp(p->guid, guid, 16) == 0) {
      *link = p->next;
      if ((p->flags & 1u) && p->data) {
        void* unk = nullptr;
        memcpy(&unk, p->data, sizeof(void*));
        if (unk) {
          typedef u32(TRT_GUEST_ABI * rel_fn)(void*);
          ((rel_fn)(*(void***)unk)[2])(unk);
        }
      }
      free(p->data);
      free(p);
      return D3D_OK_;
    }
    link = &p->next;
  }
  char line[160];
  snprintf(line, sizeof(line),
           "d3d8: FreePrivateData -> D3DERR_NOTFOUND (no entry for guid)");
  log_line(line);
  return D3DERR_NOTFOUND_;
}
u32 TRT_GUEST_ABI res8_SetPriority(void* self, u32 p) {
  d8_obj* o = (d8_obj*)self;
  const u32 prev = o->priority;
  // priorities only apply to MANAGED resources (D3DPOOL_MANAGED = 1)
  if (o->pool == 1u) o->priority = p;
  return prev;
}
u32 TRT_GUEST_ABI res8_GetPriority(void* self) {
  return ((d8_obj*)self)->priority;
}
void TRT_GUEST_ABI res8_PreLoad(void*) {}
u32 TRT_GUEST_ABI res8_GetType(void* self) {
  // D3DRESOURCETYPE (d3d8types.h): SURFACE=1, TEXTURE=3, VERTEXBUFFER=6,
  // INDEXBUFFER=7 — same numbering as D3D9
  const d8_obj* o = (d8_obj*)self;
  switch (o->kind) {
    case 1: return 3;  // D3DRTYPE_TEXTURE
    case 2: return 6;  // D3DRTYPE_VERTEXBUFFER
    case 3: return 7;  // D3DRTYPE_INDEXBUFFER
    case 4: return 1;  // D3DRTYPE_SURFACE
    case 5: return 5;  // D3DRTYPE_CUBETEXTURE
    case 6: return 4;  // D3DRTYPE_VOLUMETEXTURE
    case 7: return 2;  // D3DRTYPE_VOLUME
    default: return 3;
  }
}
u32 TRT_GUEST_ABI tex8_SetLOD(void* self, u32 lod) {
  d8_obj* o = (d8_obj*)self;
  const u32 prev = o->lod;
  if (o->pool == 1u) o->lod = lod < o->levels ? lod : o->levels - 1u;
  return prev;
}
u32 TRT_GUEST_ABI tex8_GetLOD(void* self) { return ((d8_obj*)self)->lod; }
u32 TRT_GUEST_ABI tex8_GetLevelCount(void* self) {
  const d8_obj* o = (d8_obj*)self;
  return o->levels ? o->levels : 1u;
}

// D3DSURFACE_DESC { Format, Type, Usage, Pool, Size, MultiSampleType,
//                   Width, Height } — 32 bytes
void fill_surface_desc(d8_obj* o, u32* p) {
  const d8_obj* base = o->parent ? o->parent : o;
  const u32 level = o->parent ? o->level : 0u;
  const u32 w = mip_dim(base->w, level), h = mip_dim(base->h, level);
  p[0] = base->fmt;
  p[1] = 1;  // D3DRTYPE_SURFACE
  p[2] = base->usage;
  p[3] = base->pool;
  p[4] = level_bytes(base->w, base->h, 1, base->fmt, level);
  p[5] = 0;  // D3DMULTISAMPLE_NONE
  p[6] = w;
  p[7] = h;
}
// D3DVOLUME_DESC { Format, Type, Usage, Pool, Size, Width, Height, Depth }
void fill_volume_desc(d8_obj* o, u32 level, u32* p) {
  const d8_obj* base = o->parent ? o->parent : o;
  p[0] = base->fmt;
  p[1] = 2;  // D3DRTYPE_VOLUME
  p[2] = base->usage;
  p[3] = base->pool;
  p[4] = level_bytes(base->w, base->h, base->depth, base->fmt, level);
  p[5] = mip_dim(base->w, level);
  p[6] = mip_dim(base->h, level);
  p[7] = mip_dim(base->depth, level);
}
int TRT_GUEST_ABI tex8_GetLevelDesc(void* self, u32 level, void* out) {
  d8_obj* o = (d8_obj*)self;
  if (!out) return D3DERR_INVALIDCALL_;
  if (level >= o->levels) return D3DERR_INVALIDCALL_;
  d8_obj tmp;
  memset(&tmp, 0, sizeof(tmp));
  tmp.parent = o;
  tmp.level = level;
  if (o->kind == 6) fill_volume_desc(&tmp, level, (u32*)out);
  else fill_surface_desc(&tmp, (u32*)out);
  return D3D_OK_;
}
d8_obj* make_view(const void** vtbl, d8_obj* parent, u32 kind, u32 face,
                  u32 level) {
  d8_obj* v = obj_alloc(vtbl, parent->handle, kind, parent->w, parent->h,
                        parent->fmt);
  if (!v) return nullptr;
  v->parent = parent;
  v->face = face;
  v->level = level;
  v->depth = parent->depth;
  v->levels = parent->levels;
  v->usage = parent->usage;
  v->pool = parent->pool;
  ++parent->refcount;  // released when the view dies
  return v;
}
int TRT_GUEST_ABI tex8_GetSurfaceLevel(void* self, u32 level, void** out) {
  d8_obj* o = (d8_obj*)self;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (level >= o->levels) return D3DERR_INVALIDCALL_;
  d8_obj* v = make_view(g_surf8_vtbl, o, 4, 0, level);
  if (!v) return refuse_notimpl("GetSurfaceLevel: sub-surface alloc failed");
  *out = v;
  return D3D_OK_;
}
int TRT_GUEST_ABI cube8_GetCubeMapSurface(void* self, u32 face, u32 level,
                                          void** out) {
  d8_obj* o = (d8_obj*)self;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (level >= o->levels || face >= 6u) return D3DERR_INVALIDCALL_;
  d8_obj* v = make_view(g_surf8_vtbl, o, 4, face, level);
  if (!v) return refuse_notimpl("GetCubeMapSurface: sub-surface alloc failed");
  *out = v;
  return D3D_OK_;
}
int TRT_GUEST_ABI voltex8_GetVolumeLevel(void* self, u32 level, void** out) {
  d8_obj* o = (d8_obj*)self;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (level >= o->levels) return D3DERR_INVALIDCALL_;
  d8_obj* v = make_view(g_vol8_vtbl, o, 7, 0, level);
  if (!v) return refuse_notimpl("GetVolumeLevel: volume alloc failed");
  *out = v;
  return D3D_OK_;
}
int TRT_GUEST_ABI vol8_GetDesc(void* self, void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  d8_obj* o = (d8_obj*)self;
  fill_volume_desc(o, o->level, (u32*)out);
  return D3D_OK_;
}
int TRT_GUEST_ABI surf8_GetDesc(void* self, void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  fill_surface_desc((d8_obj*)self, (u32*)out);
  return D3D_OK_;
}
// GetContainer(riid, ppContainer): the containing texture, or the device for
// standalone surfaces.
int TRT_GUEST_ABI surf8_GetContainer(void* self, const void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  d8_obj* o = (d8_obj*)self;
  if (o->parent) {
    ++o->parent->refcount;
    *out = o->parent;
    return D3D_OK_;
  }
  if (!g_dev) return D3DERR_INVALIDCALL_;
  ++g_dev->refcount;
  *out = g_dev;
  return D3D_OK_;
}
int TRT_GUEST_ABI tex8_AddDirtyRect(void*, const void*) { return D3D_OK_; }

// ---- the remaining device slots: fail VISIBLY with the slot number ----
#define DEV8_STUB_FN(n, name)                                             \
  int TRT_GUEST_ABI dev8_stub_##n(void* self) {                           \
    (void)self;                                                           \
    char line[96];                                                        \
    snprintf(line, sizeof(line), "d3d8: device slot %u (%s) called "      \
                                 "(unimplemented)", n, name);             \
    trt_core_log(line);                                                   \
    return D3DERR_NOTIMPL_;                                               \
  }

// Slots now implemented below or earlier in this file. Only the rarely used
// high-order patch entry points and GetInfo stay visible stubs.
DEV8_STUB_FN(65, "GetInfo")
DEV8_STUB_FN(94, "DrawRectPatch")
DEV8_STUB_FN(95, "DrawTriPatch")
DEV8_STUB_FN(96, "DeletePatch")

// ---- state-block operations ----
u32 sb_new_token() {
  for (u32 i = 0; i < k_max_sb; ++i) {
    if (!g_sbs[i].alive) {
      g_sbs[i].e = (sb_entry*)calloc(k_sb_cap, sizeof(sb_entry));
      if (!g_sbs[i].e) return 0;
      g_sbs[i].alive = 1;
      g_sbs[i].n = 0;
      return i + 1u;
    }
  }
  return 0;
}
d8_sb* sb_get(u32 token) {
  if (!token || token > k_max_sb) return nullptr;
  return g_sbs[token - 1].alive ? &g_sbs[token - 1] : nullptr;
}
int TRT_GUEST_ABI dev8_BeginStateBlock(void*) {
  if (g_sb_rec) return D3DERR_INVALIDCALL_;
  if (!g_sb_build) {
    g_sb_build = (sb_entry*)calloc(k_sb_cap, sizeof(sb_entry));
    if (!g_sb_build) return refuse_notimpl("BeginStateBlock: recording alloc failed");
  }
  g_sb_build_n = 0;
  g_sb_rec = true;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_EndStateBlock(void*, u32* token) {
  if (!g_sb_rec || !token) return D3DERR_INVALIDCALL_;
  g_sb_rec = false;
  const u32 t = sb_new_token();
  if (!t) return refuse_notimpl("EndStateBlock: state-block slot alloc failed");
  d8_sb* sb = sb_get(t);
  memcpy(sb->e, g_sb_build, sizeof(sb_entry) * g_sb_build_n);
  sb->n = g_sb_build_n;
  *token = t;
  return D3D_OK_;
}

// current value of a state captured by an entry (for CreateStateBlock)
void sb_snapshot_entry(sb_entry& e) {
  switch (e.op) {
    case SB_RS: e.b = e.a < 256u ? g_d8_rs[e.a] : 0u; break;
    case SB_TSS:
      e.c = (e.a < 8u && e.b < 33u) ? g_d8_tss[e.a][e.b] : 0u;
      break;
    case SB_TEX: e.obj = e.a < 8u ? g_d8_tex[e.a] : nullptr; break;
    case SB_XF: {
      float m[16];
      if (!xf_lookup(e.a, m)) {
        memset(m, 0, sizeof(m));
        m[0] = m[5] = m[10] = m[15] = 1.f;
      }
      memcpy(e.f, m, 64);
      break;
    }
    case SB_VP: memcpy(e.f, g_d8_vp, 24); break;
    case SB_VS: e.a = g_vs_handle; break;
    case SB_PS: e.a = g_ps_handle; break;
    case SB_STREAM:
      e.obj = e.a < 16u ? g_d8_streams[e.a] : nullptr;
      e.b = e.a < 16u ? g_d8_stream_stride[e.a] : 0u;
      break;
    case SB_INDICES: e.obj = g_d8_ib; e.a = g_ib_base_vertex; break;
    case SB_MAT: memcpy(e.f, g_d8_material, sizeof(g_d8_material)); break;
    case SB_LIGHT:
      if (e.a < k_d8_max_lights) memcpy(e.f, g_d8_lights[e.a], sizeof(e.f));
      break;
    case SB_LIGHTEN:
      e.b = e.a < k_d8_max_lights ? (u32)g_d8_light_enabled[e.a] : 0u;
      break;
    case SB_CLIP:
      if (e.a < 6u) memcpy(e.f, g_d8_clip_planes[e.a], 16);
      break;
    default: break;
  }
}

int TRT_GUEST_ABI dev8_SetMaterial(void*, const void*);
int TRT_GUEST_ABI dev8_SetLight(void*, u32, const void*);
int TRT_GUEST_ABI dev8_LightEnable(void*, u32, int);
int TRT_GUEST_ABI dev8_SetClipPlane(void*, u32, const float*);
int sb_apply_entry(sb_entry& e) {
  switch (e.op) {
    case SB_RS: return dev8_SetRenderState(nullptr, e.a, e.b);
    case SB_TSS: return dev8_SetTextureStageState(nullptr, e.a, e.b, e.c);
    case SB_TEX: return dev8_SetTexture(nullptr, e.a, e.obj);
    case SB_XF: return dev8_SetTransform(nullptr, e.a, e.f);
    case SB_VP: return dev8_SetViewport(nullptr, e.f);
    case SB_VS: return dev8_SetVertexShader(nullptr, e.a);
    case SB_PS:
      g_ps_handle = e.a;
      if (hooks().set_shader) hooks().set_shader(1, e.a, hooks().user);
      return D3D_OK_;
    case SB_STREAM: return dev8_SetStreamSource(nullptr, e.a, e.obj, e.b);
    case SB_INDICES: return dev8_SetIndices(nullptr, e.obj, e.a);
    case SB_MAT: return dev8_SetMaterial(nullptr, e.f);
    case SB_LIGHT: return dev8_SetLight(nullptr, e.a, e.f);
    case SB_LIGHTEN: return dev8_LightEnable(nullptr, e.a, (int)e.b);
    case SB_CLIP: return dev8_SetClipPlane(nullptr, e.a, e.f);
    default: return D3D_OK_;
  }
}

// D3D8 default device state (subset that games read back before setting)
void d8_apply_defaults() {
  memset(g_d8_rs, 0, sizeof(g_d8_rs));
  g_d8_rs[7] = g_auto_ds ? 1u : 0u;  // ZENABLE: D3DZB_TRUE when auto DS
  g_d8_rs[8] = 3;    // FILLMODE_SOLID
  g_d8_rs[9] = 2;    // SHADE_GOURAUD
  g_d8_rs[14] = 1;   // ZWRITEENABLE
  g_d8_rs[19] = 2;   // SRCBLEND_ONE
  g_d8_rs[20] = 1;   // DESTBLEND_ZERO
  g_d8_rs[22] = 3;   // CULL_CCW
  g_d8_rs[23] = 4;   // ZFUNC_LESSEQUAL
  g_d8_rs[25] = 8;   // ALPHAFUNC_ALWAYS
  g_d8_rs[29] = 1;   // SPECULARENABLE? (kept off below)
  g_d8_rs[29] = 0;
  g_d8_rs[34] = 0;   // FOGCOLOR
  g_d8_rs[137] = 1;  // LIGHTING
  g_d8_rs[139] = 1;  // COLORVERTEX
  memset(g_d8_tss, 0, sizeof(g_d8_tss));
  for (u32 st = 0; st < 8u; ++st) {
    g_d8_tss[st][1] = st == 0 ? 4u : 1u;  // COLOROP: MODULATE / DISABLE
    g_d8_tss[st][2] = 2;                  // COLORARG1: TEXTURE
    g_d8_tss[st][3] = 1;                  // COLORARG2: CURRENT
    g_d8_tss[st][4] = st == 0 ? 2u : 1u;  // ALPHAOP: SELECTARG1 / DISABLE
    g_d8_tss[st][5] = 2;                  // ALPHAARG1: TEXTURE
    g_d8_tss[st][6] = 1;                  // ALPHAARG2: CURRENT
    g_d8_tss[st][13] = 1;                 // ADDRESSU: WRAP
    g_d8_tss[st][14] = 1;                 // ADDRESSV: WRAP
    g_d8_tss[st][16] = 1;                 // MAGFILTER: POINT
    g_d8_tss[st][17] = 1;                 // MINFILTER: POINT
    g_d8_tss[st][18] = 0;                 // MIPFILTER: NONE
    g_d8_tss[st][11] = st;                // TEXCOORDINDEX
    g_d8_tex[st] = nullptr;
  }
  memset(g_d8_xfs, 0, sizeof(g_d8_xfs));
  memset(g_d8_material, 0, sizeof(g_d8_material));
  g_d8_material[0] = g_d8_material[1] = g_d8_material[2] = g_d8_material[3] = 1.f;
  g_d8_material[4] = g_d8_material[5] = g_d8_material[6] = g_d8_material[7] = 1.f;
  memset(g_d8_lights, 0, sizeof(g_d8_lights));
  memset(g_d8_light_enabled, 0, sizeof(g_d8_light_enabled));
  for (u32 i = 0; i < 16u; ++i) {
    g_d8_streams[i] = nullptr;
    g_d8_stream_stride[i] = 0;
  }
  g_stream_vb = 0;
  g_d8_ib = nullptr;
  g_index_ib = 0;
  g_ib_base_vertex = 0;
  g_vs_handle = 0;
  g_ps_handle = 0;
  g_cur_fvf = 0;
}

int TRT_GUEST_ABI dev8_ApplyStateBlock(void*, u32 token) {
  d8_sb* sb = sb_get(token);
  if (!sb || g_sb_rec) return D3DERR_INVALIDCALL_;
  for (u32 i = 0; i < sb->n; ++i) sb_apply_entry(sb->e[i]);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_CaptureStateBlock(void*, u32 token) {
  d8_sb* sb = sb_get(token);
  if (!sb || g_sb_rec) return D3DERR_INVALIDCALL_;
  for (u32 i = 0; i < sb->n; ++i) sb_snapshot_entry(sb->e[i]);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_DeleteStateBlock(void*, u32 token) {
  d8_sb* sb = sb_get(token);
  if (!sb) return D3DERR_INVALIDCALL_;
  free(sb->e);
  sb->e = nullptr;
  sb->alive = 0;
  sb->n = 0;
  return D3D_OK_;
}

void sb_add_pixel_states(sb_entry* out, u32* n) {
  // pixel-pipeline render states commonly used by D3D8 titles
  static const u32 k_pixel_rs[] = {
      7,  8,  9,  14, 15, 19, 20, 22, 23, 24, 25, 26, 27, 28, 29, 34,
      35, 36, 37, 38, 52, 53, 54, 55, 56, 57, 58, 59, 60, 137, 140, 141,
      145, 147, 148, 151, 152, 153, 154, 155, 156, 157, 158, 159, 168,
      171, 174, 178, 185, 189, 190, 193, 194, 195};
  for (u32 rs : k_pixel_rs) out[(*n)++] = sb_make(SB_RS, rs, 0, 0);
  for (u32 st = 0; st < 8u; ++st) {
    out[(*n)++] = sb_make(SB_TEX, st, 0, 0);
    for (u32 t = 1; t < 33u; ++t) out[(*n)++] = sb_make(SB_TSS, st, t, 0);
  }
  out[(*n)++] = sb_make(SB_PS, 0, 0, 0);
}
void sb_add_vertex_states(sb_entry* out, u32* n) {
  static const u32 k_vertex_rs[] = {7,  22, 35, 36, 137, 139, 142, 143,
                                    144, 145, 146, 152, 160, 161, 162,
                                    165, 166, 170, 172, 173};
  for (u32 rs : k_vertex_rs) out[(*n)++] = sb_make(SB_RS, rs, 0, 0);
  // transforms: WORLD (256), VIEW (2), PROJECTION (3), TEXTUREn (16+n)
  out[(*n)++] = sb_make(SB_XF, 256, 0, 0);
  out[(*n)++] = sb_make(SB_XF, 2, 0, 0);
  out[(*n)++] = sb_make(SB_XF, 3, 0, 0);
  for (u32 t = 0; t < 8u; ++t) out[(*n)++] = sb_make(SB_XF, 16u + t, 0, 0);
  out[(*n)++] = sb_make(SB_VP, 0, 0, 0);
  out[(*n)++] = sb_make(SB_VS, 0, 0, 0);
  out[(*n)++] = sb_make(SB_MAT, 0, 0, 0);
  for (u32 l = 0; l < 8u; ++l) {
    out[(*n)++] = sb_make(SB_LIGHT, l, 0, 0);
    out[(*n)++] = sb_make(SB_LIGHTEN, l, 0, 0);
  }
  for (u32 c = 0; c < 6u; ++c) out[(*n)++] = sb_make(SB_CLIP, c, 0, 0);
  for (u32 st = 0; st < 16u; ++st) out[(*n)++] = sb_make(SB_STREAM, st, 0, 0);
  out[(*n)++] = sb_make(SB_INDICES, 0, 0, 0);
}
int TRT_GUEST_ABI dev8_CreateStateBlock(void*, u32 type, u32* token) {
  if (!token || g_sb_rec) return D3DERR_INVALIDCALL_;
  if (type < 1u || type > 3u) return D3DERR_INVALIDCALL_;
  const u32 t = sb_new_token();
  if (!t) return refuse_notimpl("CreateStateBlock: state-block slot alloc failed");
  d8_sb* sb = sb_get(t);
  u32 n = 0;
  if (type == 1u || type == 3u) sb_add_vertex_states(sb->e, &n);
  if (type == 1u || type == 2u) sb_add_pixel_states(sb->e, &n);
  sb->n = n;
  for (u32 i = 0; i < n; ++i) sb_snapshot_entry(sb->e[i]);
  *token = t;
  return D3D_OK_;
}

// ---- MultiplyTransform: state = state * m (row-vector convention) ----
int TRT_GUEST_ABI dev8_MultiplyTransform(void*, u32 kind, const void* m) {
  if (!m) return D3DERR_INVALIDCALL_;
  float cur[16];
  if (!xf_lookup(kind, cur)) {
    memset(cur, 0, sizeof(cur));
    cur[0] = cur[5] = cur[10] = cur[15] = 1.f;
  }
  const float* b = (const float*)m;
  float out[16];
  for (u32 r = 0; r < 4u; ++r)
    for (u32 c = 0; c < 4u; ++c) {
      float sum = 0.f;
      for (u32 k = 0; k < 4u; ++k) sum += cur[r * 4u + k] * b[k * 4u + c];
      out[r * 4u + c] = sum;
    }
  return dev8_SetTransform(nullptr, kind, out);
}

// ---- bound-resource getters ----
int TRT_GUEST_ABI dev8_GetTexture(void*, u32 stage, void** out) {
  if (!out || stage >= 8u) return D3DERR_INVALIDCALL_;
  d8_obj* t = g_d8_tex[stage];
  if (t) ++t->refcount;
  *out = t;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetStreamSource(void*, u32 stream, void** vb,
                                       u32* stride) {
  if (!vb || stream >= 16u) return D3DERR_INVALIDCALL_;
  d8_obj* v = g_d8_streams[stream];
  if (v) ++v->refcount;
  *vb = v;
  if (stride) *stride = g_d8_stream_stride[stream];
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetIndices(void*, void** ib, u32* base_vertex) {
  if (!ib) return D3DERR_INVALIDCALL_;
  if (g_d8_ib) ++g_d8_ib->refcount;
  *ib = g_d8_ib;
  if (base_vertex) *base_vertex = g_ib_base_vertex;
  return D3D_OK_;
}

// ---- palettes ----
int TRT_GUEST_ABI dev8_GetPaletteEntries(void*, u32 pal, void* out) {
  if (!out || pal >= 256u) return D3DERR_INVALIDCALL_;
  memcpy(out, g_palettes[pal], 256 * 4);
  return D3D_OK_;
}

// ---- additional swap chains ----
int TRT_GUEST_ABI swap8_Present(void*, const void*, const void*, void*,
                                const void*) {
  if (hooks().present) {
    trt_telemetry_present_source(TRT_PRESENT_D3D8);
    hooks().present(hooks().user);
    trt_telemetry_present_source(-1);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI swap8_GetBackBuffer(void*, u32 index, u32, void** out) {
  return dev8_GetBackBuffer(nullptr, index, 0, out);
}
int TRT_GUEST_ABI dev8_CreateAdditionalSwapChain(void*, void* pp, void** out) {
  if (!pp || !out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  d8_obj* sc = obj_alloc(g_swap8_vtbl, 0, 8);
  if (!sc) return refuse_notimpl("CreateAdditionalSwapChain: object alloc failed");
  *out = sc;
  char line[128];
  const u32* p = (const u32*)pp;
  snprintf(line, sizeof(line),
           "d3d8: CreateAdditionalSwapChain(%ux%u) -> OK", p[0], p[1]);
  log_line(line);
  return D3D_OK_;
}

// ---- ProcessVertices: copy (and optionally transform) stream 0 into dst ----
u32 fvf_stride(u32 fvf) {
  u32 size = 0;
  switch (fvf & 0x00Eu) {
    case 0x002u: size += 12; break;          // XYZ
    case 0x004u: size += 16; break;          // XYZRHW
    case 0x006u: size += 16; break;          // XYZB1
    case 0x008u: size += 20; break;
    case 0x00Au: size += 24; break;
    case 0x00Cu: size += 28; break;
    case 0x00Eu: size += 32; break;
    default: break;
  }
  if (fvf & 0x010u) size += 12;              // NORMAL
  if (fvf & 0x020u) size += 4;               // PSIZE
  if (fvf & 0x040u) size += 4;               // DIFFUSE
  if (fvf & 0x080u) size += 4;               // SPECULAR
  size += ((fvf >> 8) & 0xFu) * 8u;          // assume 2-float texcoords
  return size;
}
void mat_mul(const float* a, const float* b, float* out) {
  for (u32 r = 0; r < 4u; ++r)
    for (u32 c = 0; c < 4u; ++c) {
      float sum = 0.f;
      for (u32 k = 0; k < 4u; ++k) sum += a[r * 4u + k] * b[k * 4u + c];
      out[r * 4u + c] = sum;
    }
}
int TRT_GUEST_ABI dev8_ProcessVertices(void*, u32 src_start, u32 dst_index,
                                       u32 count, void* dst, u32 flags) {
  (void)flags;
  if (!dst) return D3DERR_INVALIDCALL_;
  d8_obj* d = (d8_obj*)dst;
  d8_obj* src = g_d8_streams[0];
  if (d->kind != 2 || !d->cpu || !src || !src->cpu)
    return refuse_invalidcall(
        "ProcessVertices: no VB destination or stream-0 source store");
  u32 stride = g_d8_stream_stride[0];
  const u32 fvf = (g_vs_handle && !(g_vs_handle & 1u)) ? g_vs_handle : src->fvf;
  if (!stride) stride = fvf_stride(fvf);
  if (!stride)
    return refuse_invalidcall("ProcessVertices: zero vertex stride");
  const u64 src_off = (u64)src_start * stride;
  const u64 dst_off = (u64)dst_index * stride;
  u64 bytes = (u64)count * stride;
  if (src_off >= src->cpu_bytes || dst_off >= d->cpu_bytes)
    return count ? refuse_invalidcall("ProcessVertices: range past buffer end")
                 : D3D_OK_;
  if (src_off + bytes > src->cpu_bytes) bytes = src->cpu_bytes - src_off;
  if (dst_off + bytes > d->cpu_bytes) bytes = d->cpu_bytes - dst_off;
  memmove(d->cpu + dst_off, src->cpu + src_off, (size_t)bytes);
  // untransformed XYZ positions go through world*view*proj and the viewport
  if ((fvf & 0x00Eu) == 0x002u && stride >= 12u) {
    float w[16], v[16], p[16], wv[16], wvp[16];
    const bool hw = xf_lookup(256, w), hv = xf_lookup(2, v), hp = xf_lookup(3, p);
    auto ident = [](float* m) {
      memset(m, 0, 64);
      m[0] = m[5] = m[10] = m[15] = 1.f;
    };
    if (!hw) ident(w);
    if (!hv) ident(v);
    if (!hp) ident(p);
    mat_mul(w, v, wv);
    mat_mul(wv, p, wvp);
    const float vpx = (float)g_d8_vp[0], vpy = (float)g_d8_vp[1];
    const float vpw = (float)g_d8_vp[2], vph = (float)g_d8_vp[3];
    float vpminz, vpmaxz;
    memcpy(&vpminz, &g_d8_vp[4], 4);
    memcpy(&vpmaxz, &g_d8_vp[5], 4);
    const u32 n = (u32)(bytes / stride);
    for (u32 i = 0; i < n; ++i) {
      float in[3];
      memcpy(in, src->cpu + src_off + (u64)i * stride, 12);
      float o[4];
      for (u32 c = 0; c < 4u; ++c)
        o[c] = in[0] * wvp[c] + in[1] * wvp[4 + c] + in[2] * wvp[8 + c] +
               wvp[12 + c];
      const float rw = o[3] != 0.f ? 1.f / o[3] : 1.f;
      float outv[4];
      outv[0] = vpx + (1.f + o[0] * rw) * vpw * 0.5f;
      outv[1] = vpy + (1.f - o[1] * rw) * vph * 0.5f;
      outv[2] = vpminz + o[2] * rw * (vpmaxz - vpminz);
      outv[3] = rw;
      if (stride >= 16u || d->fvf == 0 || (d->fvf & 0x00Eu) == 0x004u) {
        if ((u64)i * stride + 16u <= d->cpu_bytes - dst_off)
          memcpy(d->cpu + dst_off + (u64)i * stride, outv, 16);
      } else {
        memcpy(d->cpu + dst_off + (u64)i * stride, outv, 12);
      }
    }
  }
  return D3D_OK_;
}

void TRT_GUEST_ABI dev8_SetGammaRamp(void*, u32, const void* ramp) {
  if (!ramp) return;
  memcpy(g_d8_gamma_ramp, ramp, sizeof(g_d8_gamma_ramp));
  g_d8_gamma_set = true;
}
int TRT_GUEST_ABI dev8_SetMaterial(void*, const void* mat) {
  if (!mat) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_entry e = sb_make(SB_MAT, 0, 0, 0);
    memcpy(e.f, mat, sizeof(g_d8_material));
    sb_push(e);
    return D3D_OK_;
  }
  memcpy(g_d8_material, mat, sizeof(g_d8_material));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetMaterial(void*, void* mat) {
  if (!mat) return D3DERR_INVALIDCALL_;
  memcpy(mat, g_d8_material, sizeof(g_d8_material));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetLight(void*, u32 idx, const void* light) {
  if (!light) return D3DERR_INVALIDCALL_;
  if (g_sb_rec && idx < k_d8_max_lights) {
    sb_entry e = sb_make(SB_LIGHT, idx, 0, 0);
    memcpy(e.f, light, sizeof(e.f));
    sb_push(e);
    return D3D_OK_;
  }
  if (idx < k_d8_max_lights) memcpy(g_d8_lights[idx], light, sizeof(g_d8_lights[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetLight(void*, u32 idx, void* light) {
  if (!light || idx >= k_d8_max_lights) return D3DERR_INVALIDCALL_;
  memcpy(light, g_d8_lights[idx], sizeof(g_d8_lights[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_LightEnable(void*, u32 idx, int enable) {
  if (g_sb_rec && idx < k_d8_max_lights) {
    sb_push(sb_make(SB_LIGHTEN, idx, enable ? 1u : 0u, 0));
    return D3D_OK_;
  }
  if (idx < k_d8_max_lights) g_d8_light_enabled[idx] = enable ? 1 : 0;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetLightEnable(void*, u32 idx, int* enable_out) {
  if (!enable_out || idx >= k_d8_max_lights) return D3DERR_INVALIDCALL_;
  *enable_out = g_d8_light_enabled[idx];
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetClipPlane(void*, u32 idx, const float* plane) {
  if (!plane || idx >= 6u) return D3DERR_INVALIDCALL_;
  if (g_sb_rec) {
    sb_entry e = sb_make(SB_CLIP, idx, 0, 0);
    memcpy(e.f, plane, 16);
    sb_push(e);
    return D3D_OK_;
  }
  memcpy(g_d8_clip_planes[idx], plane, sizeof(g_d8_clip_planes[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetClipPlane(void*, u32 idx, float* plane) {
  if (!plane || idx >= 6u) return D3DERR_INVALIDCALL_;
  memcpy(plane, g_d8_clip_planes[idx], sizeof(g_d8_clip_planes[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetClipStatus(void*, const void* st) {
  if (!st) return D3DERR_INVALIDCALL_;
  memcpy(g_d8_clip_status, st, sizeof(g_d8_clip_status));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetClipStatus(void*, void* st) {
  if (!st) return D3DERR_INVALIDCALL_;
  memcpy(st, g_d8_clip_status, sizeof(g_d8_clip_status));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_ValidateDevice(void*, u32* num_passes) {
  if (num_passes) *num_passes = 1u;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetPaletteEntries(void*, u32 pal, const void* entries) {
  if (!entries || pal >= 256u) return D3DERR_INVALIDCALL_;
  memcpy(g_palettes[pal], entries, 256 * 4);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_SetCurrentTexturePalette(void*, u32 pal) {
  g_d8_cur_palette = pal;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev8_GetCurrentTexturePalette(void*, u32* pal_out) {
  if (!pal_out) return D3DERR_INVALIDCALL_;
  *pal_out = g_d8_cur_palette;
  return D3D_OK_;
}
void TRT_GUEST_ABI dev8_GetGammaRamp(void*, void* ramp) {
  if (!ramp) return;
  if (!g_d8_gamma_set) {
    u16* dst = (u16*)ramp;
    for (u32 c = 0; c < 3u; ++c) {
      for (u32 i = 0; i < 256u; ++i) dst[c * 256u + i] = (u16)(i * 257u);
    }
    return;
  }
  memcpy(ramp, g_d8_gamma_ramp, sizeof(g_d8_gamma_ramp));
}
int TRT_GUEST_ABI res8_GetDesc(void* self, void* out) {
  // D3DVERTEXBUFFER_DESC: { FORMAT fmt; RTYPE type; DWORD usage; POOL pool;
  //   UINT size; DWORD fvf } (24 bytes)
  // D3DINDEXBUFFER_DESC: same head without FVF (20 bytes)
  // D3DFMT_VERTEXDATA = 100, D3DFMT_INDEX16 = 101.
  if (!out) return D3DERR_INVALIDCALL_;
  u32* p = (u32*)out;
  const d8_obj* o = (d8_obj*)self;
  const bool ib = o->kind == 3;
  p[0] = o->fmt ? o->fmt : (ib ? 101u : 100u);         // Format
  p[1] = ib ? 7u : 6u;                                 // Resource type
  p[2] = o->usage;                                     // Usage
  p[3] = o->pool;                                      // Pool
  p[4] = o->bytes;                                     // Size
  if (!ib) p[5] = o->fvf;                              // FVF
  return D3D_OK_;
}

// ---- vtables (SDK order, Wine d3d8.h) ----
const void* g_d3d8_vtbl[16] = {
    (const void*)&d8_QI,                              // 0
    (const void*)&d8_AR,                              // 1
    (const void*)&d8_Rel,                             // 2
    (const void*)&d8_RegisterSoftwareDevice,          // 3
    (const void*)&d8_GetAdapterCount,                 // 4
    (const void*)&d8_GetAdapterIdentifier,            // 5
    (const void*)&d8_GetAdapterModeCount,             // 6
    (const void*)&d8_EnumAdapterModes,                // 7
    (const void*)&d8_GetAdapterDisplayMode,           // 8
    (const void*)&d8_CheckDeviceType,                 // 9
    (const void*)&d8_CheckDeviceFormat,               // 10
    (const void*)&d8_CheckDeviceMultiSampleType,      // 11
    (const void*)&d8_CheckDepthStencilMatch,          // 12
    (const void*)&d8_GetDeviceCaps,                   // 13
    (const void*)&d8_GetAdapterMonitor,               // 14
    (const void*)&d8_CreateDevice,                    // 15
};

const void* g_dev8_vtbl[97] = {
    (const void*)&d8_QI,                              // 0
    (const void*)&d8_AR,                              // 1
    (const void*)&d8_Rel,                             // 2
    (const void*)&dev8_TestCooperativeLevel,          // 3
    (const void*)&dev8_GetAvailableTextureMem,        // 4
    (const void*)&dev8_ResourceManagerDiscardBytes,   // 5
    (const void*)&dev8_GetDirect3D,                   // 6
    (const void*)&dev8_GetDeviceCaps,                 // 7
    (const void*)&dev8_GetDisplayMode,                // 8
    (const void*)&dev8_GetCreationParameters,                        // 9
    (const void*)&dev8_SetCursorProperties,           // 10
    (const void*)&dev8_SetCursorPosition,             // 11
    (const void*)&dev8_ShowCursor,                    // 12
    (const void*)&dev8_CreateAdditionalSwapChain,                       // 13
    (const void*)&dev8_Reset,                         // 14
    (const void*)&dev8_Present,                       // 15
    (const void*)&dev8_GetBackBuffer,                 // 16
    (const void*)&dev8_GetRasterStatus,                       // 17
    (const void*)&dev8_SetGammaRamp,                  // 18
    (const void*)&dev8_GetGammaRamp,                  // 19
    (const void*)&dev8_CreateTexture,                 // 20
    (const void*)&dev8_CreateVolumeTexture,                       // 21
    (const void*)&dev8_CreateCubeTexture,                       // 22
    (const void*)&dev8_CreateVertexBuffer,            // 23
    (const void*)&dev8_CreateIndexBuffer,             // 24
    (const void*)&dev8_CreateRenderTarget,            // 25
    (const void*)&dev8_CreateDepthStencilSurface,     // 26
    (const void*)&dev8_CreateImageSurface,            // 27
    (const void*)&dev8_CopyRects,                     // 28
    (const void*)&dev8_UpdateTexture,                       // 29
    (const void*)&dev8_GetFrontBuffer,                       // 30
    (const void*)&dev8_SetRenderTarget,               // 31
    (const void*)&dev8_GetRenderTarget,                       // 32
    (const void*)&dev8_GetDepthStencilSurface,                       // 33
    (const void*)&dev8_BeginScene,                    // 34
    (const void*)&dev8_EndScene,                      // 35
    (const void*)&dev8_Clear,                         // 36
    (const void*)&dev8_SetTransform,                  // 37
    (const void*)&dev8_GetTransform,                  // 38
    (const void*)&dev8_MultiplyTransform,                       // 39
    (const void*)&dev8_SetViewport,                   // 40
    (const void*)&dev8_GetViewport,                   // 41
    (const void*)&dev8_SetMaterial,                   // 42
    (const void*)&dev8_GetMaterial,                   // 43
    (const void*)&dev8_SetLight,                      // 44
    (const void*)&dev8_GetLight,                      // 45
    (const void*)&dev8_LightEnable,                   // 46
    (const void*)&dev8_GetLightEnable,                // 47
    (const void*)&dev8_SetClipPlane,                  // 48
    (const void*)&dev8_GetClipPlane,                  // 49
    (const void*)&dev8_SetRenderState,                // 50
    (const void*)&dev8_GetRenderState,                // 51
    (const void*)&dev8_BeginStateBlock,                       // 52
    (const void*)&dev8_EndStateBlock,                       // 53
    (const void*)&dev8_ApplyStateBlock,                       // 54
    (const void*)&dev8_CaptureStateBlock,                       // 55
    (const void*)&dev8_DeleteStateBlock,                       // 56
    (const void*)&dev8_CreateStateBlock,                       // 57
    (const void*)&dev8_SetClipStatus,                 // 58
    (const void*)&dev8_GetClipStatus,                 // 59
    (const void*)&dev8_GetTexture,                       // 60
    (const void*)&dev8_SetTexture,                    // 61
    (const void*)&dev8_GetTextureStageState,          // 62
    (const void*)&dev8_SetTextureStageState,          // 63
    (const void*)&dev8_ValidateDevice,                // 64
    (const void*)&dev8_stub_65,                       // 65
    (const void*)&dev8_SetPaletteEntries,             // 66
    (const void*)&dev8_GetPaletteEntries,                       // 67
    (const void*)&dev8_SetCurrentTexturePalette,      // 68
    (const void*)&dev8_GetCurrentTexturePalette,      // 69
    (const void*)&dev8_DrawPrimitive,                 // 70
    (const void*)&dev8_DrawIndexedPrimitive,          // 71
    (const void*)&dev8_DrawPrimitiveUP,               // 72
    (const void*)&dev8_DrawIndexedPrimitiveUP,        // 73
    (const void*)&dev8_ProcessVertices,                       // 74
    (const void*)&dev8_CreateVertexShader,            // 75
    (const void*)&dev8_SetVertexShader,               // 76
    (const void*)&dev8_GetVertexShader,                       // 77
    (const void*)&dev8_DeleteVertexShader,                       // 78
    (const void*)&dev8_SetVertexShaderConstant,       // 79
    (const void*)&dev8_GetVertexShaderConstant,                       // 80
    (const void*)&dev8_GetVertexShaderDeclaration,                       // 81
    (const void*)&dev8_GetVertexShaderFunction,                       // 82
    (const void*)&dev8_SetStreamSource,               // 83
    (const void*)&dev8_GetStreamSource,                       // 84
    (const void*)&dev8_SetIndices,                    // 85
    (const void*)&dev8_GetIndices,                       // 86
    (const void*)&dev8_CreatePixelShader,             // 87
    (const void*)&dev8_SetPixelShader,                // 88
    (const void*)&dev8_GetPixelShader,                       // 89
    (const void*)&dev8_DeletePixelShader,                       // 90
    (const void*)&dev8_SetPixelShaderConstant,        // 91
    (const void*)&dev8_GetPixelShaderConstant,                       // 92
    (const void*)&dev8_GetPixelShaderFunction,                       // 93
    (const void*)&dev8_stub_94,                       // 94
    (const void*)&dev8_stub_95,                       // 95
    (const void*)&dev8_stub_96,                       // 96
};

const void* g_tex8_vtbl[19] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&res8_GetDevice,          // 3
    (const void*)&res8_SetPrivateData,     // 4
    (const void*)&res8_GetPrivateData,     // 5
    (const void*)&res8_FreePrivateData,    // 6
    (const void*)&res8_SetPriority,        // 7
    (const void*)&res8_GetPriority,        // 8
    (const void*)&res8_PreLoad,            // 9
    (const void*)&res8_GetType,            // 10
    (const void*)&tex8_SetLOD,             // 11
    (const void*)&tex8_GetLOD,             // 12
    (const void*)&tex8_GetLevelCount,      // 13
    (const void*)&tex8_GetLevelDesc,       // 14
    (const void*)&tex8_GetSurfaceLevel,    // 15
    (const void*)&tex8_LockRect,           // 16
    (const void*)&tex8_UnlockRect,         // 17
    (const void*)&tex8_AddDirtyRect,       // 18
};

const void* g_vb8_vtbl[14] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&res8_GetDevice, (const void*)&res8_SetPrivateData,
    (const void*)&res8_GetPrivateData, (const void*)&res8_FreePrivateData,
    (const void*)&res8_SetPriority, (const void*)&res8_GetPriority,
    (const void*)&res8_PreLoad,          // 9
    (const void*)&res8_GetType,          // 10
    (const void*)&buf8_Lock,             // 11
    (const void*)&buf8_Unlock,           // 12
    (const void*)&res8_GetDesc,          // 13
};

const void* g_ib8_vtbl[14] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&res8_GetDevice, (const void*)&res8_SetPrivateData,
    (const void*)&res8_GetPrivateData, (const void*)&res8_FreePrivateData,
    (const void*)&res8_SetPriority, (const void*)&res8_GetPriority,
    (const void*)&res8_PreLoad,          // 9
    (const void*)&res8_GetType,          // 10
    (const void*)&buf8_Lock,             // 11
    (const void*)&buf8_Unlock,           // 12
    (const void*)&res8_GetDesc,          // 13
};

const void* g_surf8_vtbl[15] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&res8_GetDevice, (const void*)&res8_SetPrivateData,
    (const void*)&res8_GetPrivateData, (const void*)&res8_FreePrivateData,
    (const void*)&res8_SetPriority, (const void*)&res8_GetPriority,
    (const void*)&res8_PreLoad, (const void*)&res8_GetType,
    (const void*)&surf8_GetContainer,      // 11
    (const void*)&surf8_GetDesc,           // 12
    (const void*)&surf8_LockRect,          // 13
    (const void*)&surf8_UnlockRect,        // 14
};

const void* g_cube8_vtbl[19] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&res8_GetDevice, (const void*)&res8_SetPrivateData,
    (const void*)&res8_GetPrivateData, (const void*)&res8_FreePrivateData,
    (const void*)&res8_SetPriority, (const void*)&res8_GetPriority,
    (const void*)&res8_PreLoad, (const void*)&res8_GetType,
    (const void*)&tex8_SetLOD,             // 11
    (const void*)&tex8_GetLOD,             // 12
    (const void*)&tex8_GetLevelCount,      // 13
    (const void*)&tex8_GetLevelDesc,       // 14
    (const void*)&cube8_GetCubeMapSurface, // 15
    (const void*)&cube8_LockRect,          // 16
    (const void*)&cube8_UnlockRect,        // 17
    (const void*)&tex8_AddDirtyRect,       // 18
};

const void* g_voltex8_vtbl[19] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&res8_GetDevice, (const void*)&res8_SetPrivateData,
    (const void*)&res8_GetPrivateData, (const void*)&res8_FreePrivateData,
    (const void*)&res8_SetPriority, (const void*)&res8_GetPriority,
    (const void*)&res8_PreLoad, (const void*)&res8_GetType,
    (const void*)&tex8_SetLOD,             // 11
    (const void*)&tex8_GetLOD,             // 12
    (const void*)&tex8_GetLevelCount,      // 13
    (const void*)&tex8_GetLevelDesc,       // 14
    (const void*)&voltex8_GetVolumeLevel,  // 15
    (const void*)&voltex8_LockBox,         // 16
    (const void*)&voltex8_UnlockBox,       // 17
    (const void*)&tex8_AddDirtyRect,       // 18 (AddDirtyBox)
};

const void* g_vol8_vtbl[11] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&res8_GetDevice,          // 3
    (const void*)&res8_SetPrivateData,     // 4
    (const void*)&res8_GetPrivateData,     // 5
    (const void*)&res8_FreePrivateData,    // 6
    (const void*)&surf8_GetContainer,      // 7
    (const void*)&vol8_GetDesc,            // 8
    (const void*)&vol8_LockBox,            // 9
    (const void*)&vol8_UnlockBox,          // 10
};

const void* g_swap8_vtbl[5] = {
    (const void*)&d8_QI, (const void*)&d8_AR, (const void*)&d8_Rel,
    (const void*)&swap8_Present,           // 3
    (const void*)&swap8_GetBackBuffer,     // 4
};

int trt_bridge_register_d3d8(void) {
  static const trt_named_fn k_fns[] = {
      {"Direct3DCreate8", (void*)&trt_Direct3DCreate8},
  };
  trt_module_register("d3d8.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
