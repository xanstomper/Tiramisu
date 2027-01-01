// tiramisu/src/trt/bridge_d3d9.cpp
// The D3D9 bridge (M5). See bridge_d3d9.h for the design: SDK-exact COM
// vtables, plain-C host hooks, fail-visible stubs.
//
// Vtable slot orders verified against the Windows SDK's d3d9.h:
//   IDirect3D9            = 17 slots (CreateDevice = 16)
//   IDirect3DDevice9      = 119 slots (Present = 17, CreateTexture = 23,
//                             SetRenderState = 57, DrawIndexedPrimitive = 82,
//                             DrawPrimitiveUP = 83, SetStreamSource = 100)
//   IDirect3D9Ex          = 22 slots (base 17 + GetAdapterModeCountEx = 17,
//                             EnumAdapterModesEx = 18, GetAdapterDisplayModeEx
//                             = 19, CreateDeviceEx = 20, GetAdapterLUID = 21)
//   IDirect3DDevice9Ex    = 133 slots (base 119 + SetConvolutionMonoKernel =
//                             119, ComposeRects = 120, PresentEx = 121,
//                             Get/SetGPUThreadPriority = 122/123, WaitForVBlank
//                             = 124, CheckResourceResidency = 125,
//                             SetMaximumFrameLatency = 126, CheckDeviceState =
//                             127, CreateRenderTargetEx = 128,
//                             CreateOffscreenPlainSurfaceEx = 129,
//                             CreateDepthStencilSurfaceEx = 130, ResetEx = 131,
//                             GetDisplayModeEx = 132)
// XNA 4.0 (Celeste) uses the Ex interfaces on Vista+ — without them it calls
// CreateDeviceEx at slot 20 of a 17-slot vtable and reads past the end.
//   IDirect3DTexture9     = 22 slots (LockRect = 19, UnlockRect = 20)
//   IDirect3DVertexBuffer9 / IndexBuffer9 = 13 (Lock = 11, Unlock = 12)
//   IDirect3DSurface9 (Resource9) = 11
//   Vertex/PixelShader9, VertexDeclaration9 = 5
//
// Semantics follow Microsoft's D3D9On12 (MIT): D3DRS_* render-state values
// pass through verbatim; the host backend maps them to D3D11, just as
// 9on12 maps them to D3D12.
#include "bridge_d3d9.h"
#include "bridge_d3d9_meta.h"
#include "trt.h"
#include "thunk.h"
#include "../../third_party/mojoshader/mojoshader.h"

#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <cstdint>
#include <string.h>
#include <vector>

extern "C" void trt_telemetry_gfx_shader_fail(void) __attribute__((weak));
extern "C" void trt_telemetry_progress(const char* name) __attribute__((weak));

namespace {

constexpr int D3D_OK_ = 0;
constexpr int D3DERR_NOTFOUND_ = (int)0x88760866;
constexpr int D3DERR_MOREDATA_ = (int)0x88760867;
constexpr int D3DERR_NOTIMPL_ = (int)0x8876086A;
constexpr int D3DERR_INVALIDCALL_ = (int)0x8876086C;
// D3DTEXTUREFILTERTYPE (d3d9types.h): NONE=0, POINT=1, LINEAR=2, ANISOTROPIC=3,
// FLATCUBIC=4, GAUSSIANCUBIC=5, PYRAMIDALQUAD=6, GAUSSIANQUAD=7,
// CONVOLUTIONMONO=8. Spec default for the auto-gen mip filter is LINEAR.
constexpr u32 D3DTEXF_LINEAR_ = 2;

// ---- hooks ----
d3d9_hooks g_hooks;

// self-test observation: (prim_type<<16)|prim_count of the last draw
u32 g_last_draw = 0;

struct d9_priv;  // private-data list node (defined with the surface helpers)

// ---- shared COM header: every object starts with this ----
struct d9_obj {
  const void** vtbl;
  u32 refcount;
  u32 handle;     // GPU object this wraps (0 = pure interface / sub-view)
  u32 kind;       // 1 tex, 2 vb, 3 ib, 4 surf/rt/ds, 5 vs, 6 ps, 7 decl, 8 cube, 9 voltex, 10 vol, 11 sb
  u32 w, h, fmt;
  u32 sub_face;
  u32 sub_level;
  u32 lod;        // IDirect3DBaseTexture9 SetLOD/GetLOD store (calloc-zeroed)
  u32 pool;       // D3DPOOL from creation (SetLOD applies to MANAGED only)
  void* parent_tex;
  void* extra;
  u32 priority;        // IDirect3DResource9 Set/GetPriority store (default 0)
  u32 autogen_filter;  // IDirect3DBaseTexture9 auto-gen mip filter (default LINEAR)
  d9_priv* priv;       // IDirect3DResource9 private-data list (Get/SetPrivateData)
  void* mirror;        // d9_surf_cpu* CPU mirror for handle-less surfaces (backbuffer)
};

// Free-list object pool (never invalidates live pointers returned to guests)
std::vector<d9_obj*> g_obj_free;
u32 g_live_objs = 0;

d9_obj* obj_alloc(const void** vtbl, u32 handle, u32 kind,
                  u32 w = 0, u32 h = 0, u32 fmt = 0) {
  d9_obj* o = nullptr;
  if (!g_obj_free.empty()) {
    o = g_obj_free.back();
    g_obj_free.pop_back();
  } else {
    o = (d9_obj*)calloc(1, sizeof(d9_obj));
    if (!o) return nullptr;
  }
  o->vtbl = vtbl;
  o->refcount = 1;
  o->handle = handle;
  o->kind = kind;
  o->w = w;
  o->h = h;
  o->fmt = fmt;
  o->sub_face = 0;
  o->sub_level = 0;
  o->parent_tex = nullptr;
  o->extra = nullptr;
  o->priority = 0;
  // Spec default for GetAutoGenFilterType is D3DTEXF_LINEAR; d9_obj is
  // calloc-zeroed (and pool-reused objects are memset in obj_free), so the
  // default must be stored explicitly. Only base-texture vtbls (tex/cube/
  // voltex) expose slots 14/15, so it is meaningful for kinds 1/8/9.
  o->autogen_filter = D3DTEXF_LINEAR_;
  ++g_live_objs;
  return o;
}

void obj_free(d9_obj* o) {
  if (!o) return;
  memset(o, 0, sizeof(*o));
  if (g_live_objs) --g_live_objs;
  g_obj_free.push_back(o);
}

// GPU-object metadata (always tracked whether handle comes from backend or offline pool)
struct gpu_obj {
  u32 alive = 0;
  u32 kind = 0;
  u32 w = 0, h = 0, depth = 1, levels = 1, bytes = 0, usage = 0, fmt = 0;
  u64 charged = 0;       // governor GPU charge held by this object
  u32 charged_class = 0; // TRT_GPU_CLASS_* the charge was made under
  u32 offline = 0;
  u32 lock_face = 0, lock_level = 0, is_index32 = 0;
  std::vector<u32> bytecode;
  const MOJOSHADER_parseData* parsed = nullptr;
  std::vector<d3d9_vert_elem> decl_elems;
  std::vector<u8> cpu_copy;
};

std::vector<gpu_obj> g_gpu(1);  // index 0 reserved
std::vector<u32> g_gpu_free;

gpu_obj* gpu_bind(u32 h, u32 kind, u32 w, u32 hh, u32 depth, u32 levels,
                  u32 bytes, u32 usage, u32 fmt, u32 is_offline) {
  if (!h) return nullptr;
  if (h >= g_gpu.size()) g_gpu.resize((size_t)h + 1);
  gpu_obj& g = g_gpu[h];
  if (g.alive && g.charged) {
    trt_mem_budget_discharge_gpu(g.charged_class, g.charged);
    g.charged = 0;
  }
  if (g.parsed) {
    MOJOSHADER_freeParseData(g.parsed);
    g.parsed = nullptr;
  }
  g.alive = 1;
  g.kind = kind;
  g.w = w;
  g.h = hh;
  g.depth = depth ? depth : 1;
  g.levels = levels ? levels : 1;
  g.bytes = bytes;
  g.usage = usage;
  g.fmt = fmt;
  g.offline = is_offline;
  g.lock_face = 0;
  g.lock_level = 0;
  g.is_index32 = (kind == 3 && fmt == 102) ? 1u : 0u;
  g.bytecode.clear();
  g.decl_elems.clear();
  g.cpu_copy.clear();
  g.charged = 0;
  g.charged_class = 0;
  return &g;
}

u32 gpu_alloc(u32 kind, u32 w, u32 hh, u32 levels, u32 bytes, u32 usage, u32 fmt,
              u32 depth = 1) {
  u32 h = 0;
  if (!g_gpu_free.empty()) {
    h = g_gpu_free.back();
    g_gpu_free.pop_back();
  } else {
    h = (u32)g_gpu.size();
    g_gpu.emplace_back();
  }
  gpu_bind(h, kind, w, hh, depth, levels, bytes, usage, fmt, 1);
  return h;
}

gpu_obj* gpu_at(u32 h) {
  return (h && h < g_gpu.size() && g_gpu[h].alive) ? &g_gpu[h] : nullptr;
}

void gpu_free_meta(u32 h) {
  if (!h || h >= g_gpu.size() || !g_gpu[h].alive) return;
  gpu_obj& g = g_gpu[h];
  if (g.charged) {
    trt_mem_budget_discharge_gpu(g.charged_class, g.charged);
    g.charged = 0;
  }
  if (g.parsed) {
    MOJOSHADER_freeParseData(g.parsed);
    g.parsed = nullptr;
  }
  g.bytecode.clear();
  g.decl_elems.clear();
  g.cpu_copy.clear();
  g.alive = 0;
  if (g.offline) g_gpu_free.push_back(h);
}

// ---- governor GPU charging (bridge_membudget.cpp) ----
// Every resource this bridge creates stands for real bytes on the
// unified console pool (backend D3D11 allocation, or the offline
// metadata + cpu_copy mirror), so creation charges the footprint to
// the governor BEFORE the backend allocates and refusal is the named
// D3DERR_OUTOFVIDEOMEMORY a title's low-memory path already handles —
// never a platform kill at 5 GB. The charge is stored on the gpu_obj
// and discharged exactly once by gpu_free_meta on Release. Guest-owned
// resources are NOT pressure-evictable (the guest holds the pointer;
// evicting would be a use-after-free), so this bridge registers no
// evictor — EvictManagedResources runs the cache evictors instead.
// Footprint = what this bridge allocates: levels normalised first (levels=0 expands to the full mip
// chain, matching the D3D8 bridge; an over-long count clamps to it), MSAA
// at 1x (multi-sample count is not materialised either, parked), the
// lazy cpu_copy lock mirror not charged twice (bounded by level 0).
constexpr int D3DERR_OUTOFVIDEOMEMORY_ = (int)0x8876017C;

// Mip-chain normalisation (mirrors the D3D8 bridge's norm_levels): a
// level count of 0 means "full mip chain" in D3D9, and a count longer
// than the chain the dimensions support clamps to that chain - so the
// stored level count agrees with GetLevelCount, the footprint charge,
// and the SetLOD clamp.
u32 d9_full_levels(u32 w, u32 h, u32 depth) {
  u32 m = w > h ? w : h;
  if (depth > m) m = depth;
  u32 n = 1;
  while (m > 1) {
    m >>= 1;
    ++n;
  }
  return n;
}
u32 d9_norm_levels(u32 levels, u32 w, u32 h, u32 depth) {
  const u32 full = d9_full_levels(w, h, depth);
  if (!levels) return full;
  return levels > full ? full : levels;
}

u64 d9_tex_footprint(u32 w, u32 h, u32 depth, u32 faces, u32 levels,
                     u32 fmt) {
  if (!w || !h) return 4;
  if (w > 65536u || h > 65536u) return ~0ULL / 4;  // refuses by budget
  const bool bc = trt_texfmt_d3d9_block_bytes(fmt) != 0u;
  u64 total = 0;
  for (u32 f = 0; f < faces; ++f) {
    for (u32 l = 0; l < levels; ++l) {
      const u32 mw = (w >> l) ? (w >> l) : 1u;
      const u32 mh = (h >> l) ? (h >> l) : 1u;
      const u32 md = depth > 1 ? ((depth >> l) ? (depth >> l) : 1u) : 1u;
      const u64 pitch = (u64)(u32)trt_d3d9_row_pitch(mw, fmt);
      const u64 rows = bc ? (u64)((mh + 3u) / 4u) : (u64)mh;
      total += pitch * rows * (u64)md;
    }
  }
  return total ? total : 4;
}

bool d9_charge_or_refuse(u32 cls, u64 bytes, const char* what) {
  if (trt_mem_budget_charge_gpu(cls, bytes) == 0) return true;
  char line[192];
  snprintf(line, sizeof(line),
           "d3d9: %s of %llu bytes refused by the memory governor -> "
           "D3DERR_OUTOFVIDEOMEMORY",
           what, (unsigned long long)bytes);
  trt_core_log(line);
  return false;
}

// Store a successful charge on the object's metadata; if there is no
// metadata slot to discharge from later (backend failure handle 0, or
// a handle past the tracked range), discharge now rather than leak.
void d9_attach_charge(u32 hnd, u32 cls, u64 bytes) {
  gpu_obj* g = (hnd && hnd < 65536u) ? gpu_at(hnd) : nullptr;
  if (!g) {
    trt_mem_budget_discharge_gpu(cls, bytes);
    return;
  }
  if (g->charged) trt_mem_budget_discharge_gpu(g->charged_class, g->charged);
  g->charged = bytes;
  g->charged_class = cls;
  g->bytes = bytes > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)bytes;
}

// Creation failed after the backend allocated: release the backend
// object and free metadata (which discharges the stored charge).
void d9_rollback_create(u32 hnd) {
  if (!hnd) return;
  if (g_hooks.release) g_hooks.release(hnd, g_hooks.user);
  gpu_free_meta(hnd);
}

// singleton interfaces the guest holds for the process lifetime
d9_obj* g_d3d9_root = nullptr;   // IDirect3D9
d9_obj* g_dev = nullptr;         // IDirect3DDevice9
d9_obj* g_d3d9ex_root = nullptr;  // IDirect3D9Ex (22-slot vtable)
d9_obj* g_devex = nullptr;        // IDirect3DDevice9Ex (133-slot vtable)
d9_obj* g_backbuffer = nullptr;  // IDirect3DSurface9
d9_obj* g_default_ds = nullptr;  // IDirect3DSurface9

// SetMaximumFrameLatency value (accepted; the console backend presents
// synchronously through the swapchain, so there is no queue to bound)
u32 g_frame_latency = 3;  // D3D9Ex default maximum frame latency
i32 g_gpu_thread_priority = 0;
// D3DDEVICE_CREATION_PARAMETERS of the last CreateDevice/CreateDeviceEx
struct d9_creation_params {
  u32 adapter;
  u32 devtype;
  u32 hwnd;
  u32 flags;
} g_creation = {0, 1, 0, 0};

// active draw state marshalled to the host at draw time
u32 g_stream_vb[8] = {};
d9_obj* g_stream_vb_obj[8] = {};
u32 g_stream_stride[8] = {};
u32 g_stream_offset[8] = {};
u32 g_stream_freq[8] = {};
u32 g_index_ib = 0;
d9_obj* g_index_ib_obj = nullptr;
u32 g_cur_fvf = 0;
d9_obj* g_cur_decl = nullptr;
d9_obj* g_cur_vs = nullptr;
d9_obj* g_cur_ps = nullptr;
d9_obj* g_cur_rt[4] = {};
d9_obj* g_cur_ds = nullptr;
d9_obj* g_cur_tex[16] = {};
u32 g_rs[256] = {};
i32 g_scissor[4] = {0, 0, 1280, 720};
d3d9_viewport g_vp = {0, 0, 1280, 720, 0.0f, 1.0f};
float g_transforms[260][16] = {};
float g_vs_const_f[512 * 4] = {};
i32 g_vs_const_i[32 * 4] = {};
i32 g_vs_const_b[32] = {};
float g_ps_const_f[512 * 4] = {};
i32 g_ps_const_i[32 * 4] = {};
i32 g_ps_const_b[32] = {};
bool g_state_inited = false;

void init_default_state() {
  if (g_state_inited) return;
  g_state_inited = true;
  for (u32 i = 0; i < 8; ++i) g_stream_freq[i] = 1;
  for (u32 i = 0; i < 260; ++i) {
    g_transforms[i][0] = g_transforms[i][5] = g_transforms[i][10] =
        g_transforms[i][15] = 1.0f;
  }
  g_rs[7] = 1;   // ZENABLE
  g_rs[14] = 1;  // ZWRITEENABLE
  g_rs[22] = 2;  // CULLMODE = D3DCULL_CCW
  g_rs[23] = 4;  // ZFUNC = D3DCMP_LESSEQUAL
  g_rs[137] = 1; // LIGHTING
}

// StateBlock capture storage
struct d9_state_block {
  u32 type = 1;  // D3DSBT_ALL=1, PIXEL=2, VERTEX=3
  bool has_fvf = false;
  u32 fvf = 0;
  d9_obj* decl = nullptr;
  d9_obj* vs = nullptr;
  d9_obj* ps = nullptr;
  bool has_vs = false, has_ps = false, has_decl = false;
  u8 rs_mask[256] = {};
  u32 rs[256] = {};
  u8 tex_mask[16] = {};
  d9_obj* tex[16] = {};
  bool has_vs_cf = false;
  float vs_cf[256 * 4] = {};
  bool has_ps_cf = false;
  float ps_cf[224 * 4] = {};
  // Extended capture (Wave 2 lane B): samplers, texture stages, transforms,
  // viewport, clip planes, streams/indices, integer/bool shader constants.
  u8 samp_mask[16][14] = {};
  u32 samp[16][14] = {};
  u8 tss_mask[8][33] = {};
  u32 tss[8][33] = {};
  u8 xf_mask[260] = {};
  float xf[260][16] = {};
  bool has_vp = false;
  d3d9_viewport vp = {};
  u8 clip_mask[6] = {};
  float clip[6][4] = {};
  u8 stream_mask[8] = {};
  d9_obj* stream_obj[8] = {};
  u32 stream_off[8] = {};
  u32 stream_stride[8] = {};
  u8 freq_mask[8] = {};
  u32 freq[8] = {};
  bool has_ib = false;
  d9_obj* ib = nullptr;
  u8 vs_ci_mask[16] = {};
  u8 vs_cb_mask[16] = {};
  u8 ps_ci_mask[16] = {};
  u8 ps_cb_mask[16] = {};
  i32 vs_ci[16 * 4] = {};
  i32 vs_cb[16] = {};
  i32 ps_ci[16 * 4] = {};
  i32 ps_cb[16] = {};
};
d9_state_block* g_recording_sb = nullptr;
// defined here (before state-block capture) so capture/apply can read them
u32 g_d9_tss[8][33] = {};
u32 g_d9_samp[16][14] = {};
float g_d9_clip_planes[6][4] = {};

bool sb_is_pixel_rs(u32 st) {
  switch (st) {
    case 7: case 14: case 15: case 19: case 20: case 22: case 23: case 24:
    case 25: case 26: case 27: case 28: case 29: case 34: case 35: case 36:
    case 37: case 38: case 52: case 53: case 54: case 55: case 56: case 57:
    case 58: case 59: case 60: case 154: case 155: case 156: case 157:
    case 158: case 159: case 160: case 161: case 162: case 163: case 164:
    case 165: case 166: case 167: case 168: case 171: case 174: case 178:
    case 181: case 186: case 189: case 190: case 193: case 194: case 195:
    case 206: case 208:
      return true;
    default:
      return false;
  }
}
bool sb_is_vertex_rs(u32 st) {
  switch (st) {
    case 7: case 14: case 15: case 19: case 20: case 22: case 23: case 24:
    case 25: case 26: case 27: case 28: case 29: case 34: case 35: case 36:
    case 37: case 38: case 136: case 137: case 139: case 140: case 141:
    case 142: case 143: case 145: case 147: case 148: case 151: case 152:
    case 153: case 154: case 155: case 156: case 157: case 158: case 159:
    case 160: case 161: case 162: case 163: case 164: case 165: case 166:
    case 167: case 168: case 170: case 171: case 172: case 173: case 178:
    case 182: case 185: case 186: case 189: case 190: case 193: case 194:
    case 195: case 198: case 199: case 200: case 201: case 202: case 203:
    case 204: case 205: case 207: case 209:
      return true;
    default:
      return false;
  }
}
// D3DSBT_ALL=1, PIXELSTATE=2, VERTEXSTATE=3
bool sb_type_has_rs(u32 type, u32 st) {
  if (type == 2u) return sb_is_pixel_rs(st);
  if (type == 3u) return sb_is_vertex_rs(st);
  return true;
}
bool sb_type_pixel(u32 type) { return type == 1u || type == 2u; }
bool sb_type_vertex(u32 type) { return type == 1u || type == 3u; }

// IDirect3DQuery9 backing (defined with the query methods below)
struct d9_query {
  u32 type = 0;
  bool issued = false;     // an END (or data-producing) issue happened
  bool active = false;     // OCCLUSION BEGIN seen, END pending
  u64 occlusion = 0;       // samples accumulated between BEGIN and END
  u64 ts = 0;              // timestamp captured at END
};
// Clears references to a dying object out of device state and state blocks.
void d9_forget_object(d9_obj* o) {
  if (!o) return;
  for (u32 i = 0; i < 8u; ++i)
    if (g_stream_vb_obj[i] == o) { g_stream_vb_obj[i] = nullptr; g_stream_vb[i] = 0; }
  if (g_index_ib_obj == o) { g_index_ib_obj = nullptr; g_index_ib = 0; }
  if (g_cur_decl == o) g_cur_decl = nullptr;
  if (g_cur_vs == o) g_cur_vs = nullptr;
  if (g_cur_ps == o) g_cur_ps = nullptr;
  for (u32 i = 0; i < 4u; ++i) if (g_cur_rt[i] == o) g_cur_rt[i] = nullptr;
  if (g_cur_ds == o) g_cur_ds = nullptr;
  for (u32 i = 0; i < 16u; ++i) if (g_cur_tex[i] == o) g_cur_tex[i] = nullptr;
}

u64 d9_now_ns() {
#ifdef _WIN32
  return (u64)GetTickCount64() * 1000000ull;
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (u64)ts.tv_sec * 1000000000ull + (u64)ts.tv_nsec;
#endif
}

u64 g_samples_passed = 0;  // running count of rasterized samples (estimate)

// scratch backing for locks when no host backend is bound (offline tests)
u8 g_scratch[1 << 20];

// DX9 SM1..SM3 bytecode byte-length scanner (stops safely at 0x0000FFFF)
u32 scan_dx9_shader_bytes(const u32* code) {
  if (!code) return 0;
  const u32 ver = code[0];
  const u16 prefix = (u16)(ver >> 16);
  if (prefix != 0xFFFEu && prefix != 0xFFFFu) return 0;
  const u32 maj = (ver >> 8) & 0xFFu;
  constexpr u32 k_max_dwords = 65536u;
  u32 i = 1;
  while (i < k_max_dwords) {
    const u32 tok = code[i++];
    if (tok == 0x0000FFFFu) return i * 4u;
    const u16 op = (u16)(tok & 0xFFFFu);
    if (op == 0xFFFEu) {  // D3DSIO_COMMENT
      const u32 len = (tok >> 16) & 0x7FFFu;
      if (i + len >= k_max_dwords) return 0;
      i += len;
      continue;
    }
    if (op == 0xFFFDu) continue;  // phase
    if (maj >= 2u) {
      const u32 len = (tok >> 24) & 0x0Fu;
      if (i + len >= k_max_dwords) return 0;
      i += len;
    } else {
      if (op == 0x0051u || op == 0x0052u) {  // DEF / DEFI
        if (i + 5u >= k_max_dwords) return 0;
        i += 5u;
      } else if (op == 0x0053u || op == 0x001Fu) {  // DEFB / DCL
        if (i + 2u >= k_max_dwords) return 0;
        i += 2u;
      } else {
        while (i < k_max_dwords && (code[i] & 0x80000000u) != 0u) ++i;
      }
    }
  }
  return 0;
}

struct d9_shader_blob {
  std::vector<u32> bytecode;
  const MOJOSHADER_parseData* parsed = nullptr;
  u64 charged = 0;  // governor GPU shader charge (bytecode + HLSL)
};

struct d9_decl_blob {
  std::vector<d3d9_vert_elem> elems;
};

struct d9_surf_cpu {
  u32 w = 0, h = 0, depth = 1, pitch = 0, fmt = 0;
  std::vector<u8> pixels;
  u64 charged = 0;  // governor charge when this store is the resource
};

// IDirect3DResource9 private data (Set/Get/FreePrivateData). Same shape as
// the D3D8 bridge's store: GUID-keyed blobs, D3DSPD_IUNKNOWN refcounting.
struct d9_priv {
  u8 guid[16];
  u8* data;
  u32 size;
  u32 flags;
  d9_priv* next;
};

}  // namespace

extern "C" const void* trt_d3d9_mojo_parse(const u32* bytecode, u32 byte_len,
                                           u32* out_byte_len) {
  if (!bytecode) return nullptr;
  const u32 nbytes = byte_len ? byte_len : scan_dx9_shader_bytes(bytecode);
  if (out_byte_len) *out_byte_len = nbytes;
  if (nbytes < 8u) return nullptr;
  return MOJOSHADER_parse(MOJOSHADER_PROFILE_HLSL, "main",
                          (const unsigned char*)bytecode, nbytes,
                          nullptr, 0, nullptr, 0, nullptr, nullptr, nullptr);
}

extern "C" void trt_d3d9_mojo_free(const void* parsed) {
  if (parsed) MOJOSHADER_freeParseData((const MOJOSHADER_parseData*)parsed);
}

extern "C" int trt_d3d9_mojo_extract(const void* parsed_v,
                                     d3d9_mojo_layout* out) {
  if (!out) return 0;
  memset(out, 0, sizeof(*out));
  const MOJOSHADER_parseData* pd = (const MOJOSHADER_parseData*)parsed_v;
  if (!pd || pd->error_count != 0) return 0;
  out->is_ps = (pd->shader_type == MOJOSHADER_TYPE_PIXEL) ? 1u : 0u;

  // Match emit_HLSL_finalize() / emit_HLSL_uniform() ordering:
  // 1) non-constant relative arrays allocate contiguous vec4 slots first;
  // 2) scalar/vec4 float uniforms, int4 uniforms, bool uniforms follow.
  for (int i = 0; i < pd->uniform_count; ++i) {
    const MOJOSHADER_uniform& u = pd->uniforms[i];
    if (u.constant) continue;
    if (u.array_count > 0 && u.type == MOJOSHADER_UNIFORM_FLOAT) {
      const u16 base = (u16)out->f4_count;
      if (out->entry_count < 512u) {
        d3d9_mojo_entry& e = out->entries[out->entry_count++];
        e.kind = 0;
        e.is_array = 1;
        e.reg_index = (u16)u.index;
        e.cb_slot = base;
        e.array_count = (u16)u.array_count;
      }
      // Bake any DEF constants that fall inside this indexed array.
      for (int c = 0; c < pd->constant_count && out->def_count < 128u; ++c) {
        const MOJOSHADER_constant& mc = pd->constants[c];
        if (mc.type == MOJOSHADER_UNIFORM_FLOAT &&
            mc.index >= u.index && mc.index < u.index + u.array_count) {
          d3d9_mojo_def& df = out->defs[out->def_count++];
          df.cb_slot = (u16)(base + (mc.index - u.index));
          memcpy(df.val, mc.value.f, sizeof(df.val));
        }
      }
      out->f4_count += (u32)u.array_count;
    }
  }
  for (int i = 0; i < pd->uniform_count; ++i) {
    const MOJOSHADER_uniform& u = pd->uniforms[i];
    if (u.constant || u.array_count > 0) continue;
    if (out->entry_count >= 512u) break;
    d3d9_mojo_entry& e = out->entries[out->entry_count++];
    e.is_array = 0;
    e.reg_index = (u16)u.index;
    e.array_count = 1;
    if (u.type == MOJOSHADER_UNIFORM_FLOAT) {
      e.kind = 0;
      e.cb_slot = (u16)out->f4_count++;
    } else if (u.type == MOJOSHADER_UNIFORM_INT) {
      e.kind = 1;
      e.cb_slot = (u16)out->i4_count++;
    } else {
      e.kind = 2;
      e.cb_slot = (u16)out->b_count++;
    }
  }
  for (int i = 0; i < pd->sampler_count; ++i) {
    const int st = pd->samplers[i].index;
    if (st >= 0 && st < 16) out->sampler_mask |= (1u << (u32)st);
    if (pd->samplers[i].texbem) out->f4_count += 2u;
  }
  return 1;
}

extern "C" int trt_d3d9_get_stream(u32 stream, d3d9_handle* vb, u32* offset,
                                   u32* stride, u32* freq) {
  if (stream >= 8u) return 0;
  if (vb) *vb = g_stream_vb[stream];
  if (offset) *offset = g_stream_offset[stream];
  if (stride) *stride = g_stream_stride[stream];
  if (freq) *freq = g_stream_freq[stream];
  return 1;
}

extern "C" u32 trt_d3d9_get_rs(u32 state) {
  return state < 256u ? g_rs[state] : 0u;
}

extern "C" u32 trt_d3d9_mojo_cb_info(const void* parsed,
                                     u32* out_sampler_mask) {
  d3d9_mojo_layout lay;
  if (!trt_d3d9_mojo_extract(parsed, &lay)) {
    if (out_sampler_mask) *out_sampler_mask = 0;
    return 0u;
  }
  if (out_sampler_mask) *out_sampler_mask = lay.sampler_mask;
  return (lay.f4_count + lay.i4_count + lay.b_count) * 16u;
}

extern "C" int trt_d3d9_mojo_pack_cb(const void* parsed, const float* cf,
                                     const i32* ci, const int* cb,
                                     void* dst_cb, u32 dst_bytes) {
  d3d9_mojo_layout lay;
  if (!trt_d3d9_mojo_extract(parsed, &lay) || !dst_cb) return 0;
  const u32 need = (lay.f4_count + lay.i4_count + lay.b_count) * 16u;
  if (need == 0u) return 1;
  if (dst_bytes < need) return 0;
  memset(dst_cb, 0, need);
  u8* base = (u8*)dst_cb;
  u8* f4_ptr = base;
  u8* i4_ptr = base + (size_t)lay.f4_count * 16u;
  u8* b_ptr = i4_ptr + (size_t)lay.i4_count * 16u;
  for (u32 i = 0; i < lay.entry_count; ++i) {
    const d3d9_mojo_entry& e = lay.entries[i];
    if (e.kind == 0) {
      if (!cf) continue;
      for (u32 k = 0; k < e.array_count; ++k) {
        const u32 r = (u32)e.reg_index + k;
        if (r < 512u && (u32)e.cb_slot + k < lay.f4_count) {
          memcpy(f4_ptr + ((size_t)e.cb_slot + k) * 16u, cf + (size_t)r * 4u, 16u);
        }
      }
    } else if (e.kind == 1) {
      if (!ci) continue;
      if (e.reg_index < 32u && e.cb_slot < lay.i4_count) {
        memcpy(i4_ptr + (size_t)e.cb_slot * 16u, ci + (size_t)e.reg_index * 4u, 16u);
      }
    } else {
      if (!cb) continue;
      if (e.reg_index < 32u && e.cb_slot < lay.b_count) {
        u32 v = cb[e.reg_index] ? 1u : 0u;
        memcpy(b_ptr + (size_t)e.cb_slot * 16u, &v, 4u);
      }
    }
  }
  for (u32 i = 0; i < lay.def_count; ++i) {
    const d3d9_mojo_def& df = lay.defs[i];
    if (df.cb_slot < lay.f4_count) {
      memcpy(f4_ptr + (size_t)df.cb_slot * 16u, df.val, 16u);
    }
  }
  return 1;
}

// forward declarations: the vtables live at the bottom (SDK order), the
// functions they point at are defined above them
extern "C" {
extern const void* g_d3d9_vtbl[17];
extern const void* g_dev9_vtbl[119];
extern const void* g_d3d9ex_vtbl[22];
extern const void* g_dev9ex_vtbl[133];
extern const void* g_tex9_vtbl[22];
extern const void* g_voltex9_vtbl[22];
extern const void* g_cube9_vtbl[22];
extern const void* g_vb9_vtbl[13];
extern const void* g_ib9_vtbl[13];
extern const void* g_vs9_vtbl[5];
extern const void* g_ps9_vtbl[5];
extern const void* g_decl9_vtbl[5];
extern const void* g_surf9_vtbl[17];
extern const void* g_offscreen_surf9_vtbl[17];
extern const void* g_vol9_vtbl[11];
extern const void* g_sb9_vtbl[6];
extern const void* g_query9_vtbl[8];
// Builds the Ex vtables once from the base vtables (defined below, next to
// the vtable tables); called from Direct3DCreate9Ex / CreateDeviceEx and
// from trt_bridge_register_d3d9.
void ensure_ex_vtbls();
}

extern "C" {

// ---- named failure helpers ----
// Fail-visible contract: every unsupported / unimplemented path leaves a
// named line in the log before returning its error (state getters, RT
// readbacks, palettes, caps). Keep the return value identical to the
// original stub — only the visibility changes.
static int d9_named_notimpl(const char* what) {
  char line[192];
  snprintf(line, sizeof(line), "d3d9: %s -> D3DERR_NOTIMPL", what);
  trt_core_log(line);
  return D3DERR_NOTIMPL_;
}
static int d9_named_invalidcall(const char* what) {
  char line[192];
  snprintf(line, sizeof(line), "d3d9: %s -> D3DERR_INVALIDCALL", what);
  trt_core_log(line);
  return D3DERR_INVALIDCALL_;
}

// ---- IDirect3DResource9 private data ----
void d9_priv_free_all(d9_obj* o) {
  d9_priv* p = o ? o->priv : nullptr;
  while (p) {
    d9_priv* n = p->next;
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
  if (o) o->priv = nullptr;
}

// ---- IUnknown ----
int TRT_GUEST_ABI d9_QI(void* self, const void*, void** ppv) {
  if (!ppv) return D3DERR_INVALIDCALL_;
  d9_obj* o = (d9_obj*)self;
  *ppv = self;
  ++o->refcount;
  return D3D_OK_;
}
u32 TRT_GUEST_ABI d9_AR(void* self) { return ++((d9_obj*)self)->refcount; }
u32 TRT_GUEST_ABI d9_Rel(void* self) {
  d9_obj* o = (d9_obj*)self;
  if (o->refcount) --o->refcount;
  if (o->refcount == 0 && o != (d9_obj*)g_d3d9_root &&
      o != (d9_obj*)g_dev && o != (d9_obj*)g_d3d9ex_root &&
      o != (d9_obj*)g_devex && o != (d9_obj*)g_backbuffer &&
      o != (d9_obj*)g_default_ds) {
    if (o->parent_tex) {
      d9_priv_free_all(o);
      if (o->mirror) { delete (d9_surf_cpu*)o->mirror; o->mirror = nullptr; }
      d9_Rel(o->parent_tex);
    } else {
      if ((o->kind == 5 || o->kind == 6) && o->extra) {
        d9_shader_blob* sb = (d9_shader_blob*)o->extra;
        if (sb->charged)
          trt_mem_budget_discharge_gpu(TRT_GPU_CLASS_SHADER, sb->charged);
        if (sb->parsed) MOJOSHADER_freeParseData(sb->parsed);
        delete sb;
        o->extra = nullptr;
      } else if (o->kind == 7 && o->extra) {
        delete (d9_decl_blob*)o->extra;
        o->extra = nullptr;
      } else if ((o->kind == 4 || o->kind == 9 || o->kind == 10) && o->extra) {
        d9_surf_cpu* cpu = (d9_surf_cpu*)o->extra;
        if (cpu->charged)
          trt_mem_budget_discharge_gpu(TRT_GPU_CLASS_SURFACE, cpu->charged);
        delete cpu;
        o->extra = nullptr;
      } else if (o->kind == 11 && o->extra) {
        delete (d9_state_block*)o->extra;
        o->extra = nullptr;
      } else if (o->kind == 12 && o->extra) {
        delete (d9_query*)o->extra;
        o->extra = nullptr;
      }
      d9_forget_object(o);
      if (g_hooks.release && o->handle) g_hooks.release(o->handle, g_hooks.user);
      gpu_free_meta(o->handle);
    }
    d9_priv_free_all(o);
    if (o->mirror) { delete (d9_surf_cpu*)o->mirror; o->mirror = nullptr; }
    obj_free(o);
    return 0;
  }
  return o->refcount;
}

// ---- IDirect3D9 (17 slots) ----
int TRT_GUEST_ABI d9_RegisterSoftwareDevice(void*, void* init) {
  // D3D9 has no pluggable software rasterizer on the console; the legacy
  // call (pluggable software device, D3D8/9 line-up probes) answers
  // D3DERR_INVALIDCALL and names itself in the log.
  char line[160];
  snprintf(line, sizeof(line),
           "d3d9: RegisterSoftwareDevice(%p) -> D3DERR_INVALIDCALL "
           "(no software rasterizer)",
           init);
  trt_core_log(line);
  return D3DERR_INVALIDCALL_;
}
u32 TRT_GUEST_ABI d9_GetAdapterCount(void*) { return 1; }
int TRT_GUEST_ABI d9_GetAdapterIdentifier(void*, u32, u32, void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  // D3DADAPTER_IDENTIFIER9: Driver[512] at 0, Description[512] at 0x200
  memset(out, 0, 0x2A0);
  memcpy((char*)out, "Tiramisu9On11", 14);
  memcpy((char*)out + 0x200, "Tiramisu D3D9 -> D3D11 bridge", 30);
  return D3D_OK_;
}
// Adapter/format knowledge shared by the IDirect3D9 capability checks.
// Display (adapter) formats the console swapchain can scan out.
bool d9_is_display_format(u32 f) {
  return f == 21u /*A8R8G8B8*/ || f == 22u /*X8R8G8B8*/ ||
         f == 23u /*R5G6B5*/ || f == 24u /*X1R5G5B5*/ || f == 25u /*A1R5G5B5*/;
}
bool d9_is_depth_format(u32 f) {
  switch (f) {
    case 70: case 71: case 73: case 75: case 77: case 79: case 80: case 82:
    case 83:  // D3DFMT_D32 .. D3DFMT_D24S8 .. D3DFMT_D24FS8
      return true;
    default:
      return false;
  }
}
bool d9_is_known_format(u32 f) {
  if (d9_is_display_format(f) || d9_is_depth_format(f)) return true;
  switch (f) {
    case 20:  // R8G8B8
    case 26: case 27: case 28: case 29: case 30: case 31: case 32: case 33:
    case 34: case 35: case 36:  // 16-bit colour variants
    case 40: case 41:  // D32F_LOCKABLE / D32_LOCKABLE
    case 50: case 51: case 52:  // L8 / A8L8 / A4L4
    case 60:  // V8U8
    case TRT_FOURCC_DXT1: case TRT_FOURCC_DXT2: case TRT_FOURCC_DXT3:
    case TRT_FOURCC_DXT4: case TRT_FOURCC_DXT5:  // DXT1..DXT5 (BC1/2/3)
    case TRT_FOURCC_ATI1: case TRT_FOURCC_ATI2:  // BC4/BC5 (normal maps)
      return true;
    default:
      return false;
  }
}
bool d9_valid_devtype(u32 t) { return t >= 1u && t <= 4u; }  // HAL..NULLREF
constexpr int D3DERR_NOTAVAILABLE_ = (int)0x8876086A;

// The single console display mode, reported for every supported display format.
u32 TRT_GUEST_ABI d9_GetAdapterModeCount(void*, u32 adapter, u32 fmt) {
  if (adapter != 0u) return 0;
  return d9_is_display_format(fmt) ? 1u : 0u;
}
int TRT_GUEST_ABI d9_EnumAdapterModes(void*, u32 adapter, u32 fmt, u32 mode, void* out) {
  if (!out || adapter != 0u) return D3DERR_INVALIDCALL_;
  if (!d9_is_display_format(fmt)) return D3DERR_INVALIDCALL_;
  if (mode > 0) return D3DERR_INVALIDCALL_;  // exactly one mode
  // D3DDISPLAYMODE { UINT Width, Height, RefreshRate; FORMAT Format; }
  u32* p = (u32*)out;
  p[0] = g_hooks.width;
  p[1] = g_hooks.height;
  p[2] = 60;
  p[3] = fmt;
  return D3D_OK_;
}
int TRT_GUEST_ABI d9_GetAdapterDisplayMode(void*, u32 adapter, void* out) {
  return d9_EnumAdapterModes(nullptr, adapter, 21 /*D3DFMT_A8R8G8B8*/, 0, out);
}
// CheckDeviceType(adapter, devtype, adapterfmt, backbuffmt, windowed)
int TRT_GUEST_ABI d9_CheckDeviceType(void*, u32 adapter, u32 devtype,
                                     u32 adapter_fmt, u32 bb_fmt, int windowed) {
  if (adapter != 0u || !d9_valid_devtype(devtype)) return D3DERR_INVALIDCALL_;
  if (!d9_is_display_format(adapter_fmt)) return D3DERR_NOTAVAILABLE_;
  if (windowed) {
    // windowed back buffers may be any render-target colour format we know
    if (!d9_is_known_format(bb_fmt) || d9_is_depth_format(bb_fmt))
      return D3DERR_NOTAVAILABLE_;
    return D3D_OK_;
  }
  if (!d9_is_display_format(bb_fmt)) return D3DERR_NOTAVAILABLE_;
  return D3D_OK_;
}
// CheckDeviceFormat(adapter, devtype, adapterfmt, usage, rtype, checkfmt)
int TRT_GUEST_ABI d9_CheckDeviceFormat(void*, u32 adapter, u32 devtype,
                                       u32 adapter_fmt, u32 usage, u32 rtype,
                                       u32 fmt) {
  if (adapter != 0u || !d9_valid_devtype(devtype)) return D3DERR_INVALIDCALL_;
  if (!d9_is_display_format(adapter_fmt)) return D3DERR_NOTAVAILABLE_;
  if (rtype < 1u || rtype > 7u) return D3DERR_INVALIDCALL_;
  if (!d9_is_known_format(fmt)) return D3DERR_NOTAVAILABLE_;
  constexpr u32 k_rt = 0x1u, k_ds = 0x2u;
  if ((usage & k_ds) && !d9_is_depth_format(fmt)) return D3DERR_NOTAVAILABLE_;
  if ((usage & k_rt) && d9_is_depth_format(fmt)) return D3DERR_NOTAVAILABLE_;
  // Block-compressed formats are never render targets (the host
  // backend creates them shader-resource only); say so instead of
  // letting a title build an RT the sampler can never read back.
  if ((usage & k_rt) && trt_texfmt_d3d9_block_bytes(fmt))
    return D3DERR_NOTAVAILABLE_;
  if (usage & 0x00020000u /*QUERY_SRGBREAD*/) {
    // BC1/2/3 have sRGB views on the host; BC4/BC5 (ATI1/ATI2) do
    // not, so they stay honestly unavailable for sRGB read.
    const bool srgb = fmt == 21u || fmt == 22u ||
                      fmt == TRT_FOURCC_DXT1 || fmt == TRT_FOURCC_DXT2 ||
                      fmt == TRT_FOURCC_DXT3 || fmt == TRT_FOURCC_DXT4 ||
                      fmt == TRT_FOURCC_DXT5;
    if (!srgb) return D3DERR_NOTAVAILABLE_;
  }
  return D3D_OK_;
}
// CheckDeviceMultiSampleType(adapter, devtype, fmt, windowed, mstype, quality*)
// The bridge renders without multisampling, so only D3DMULTISAMPLE_NONE is
// reported as available (one quality level).
int TRT_GUEST_ABI d9_CheckDeviceMultiSampleType(void*, u32 adapter, u32 devtype,
                                                int fmt, u32 windowed,
                                                u32 mstype, u32* quality) {
  (void)windowed;
  if (quality) *quality = 0;
  if (adapter != 0u || !d9_valid_devtype(devtype)) return D3DERR_INVALIDCALL_;
  if (!d9_is_known_format((u32)fmt)) return D3DERR_NOTAVAILABLE_;
  if (mstype != 0u /*D3DMULTISAMPLE_NONE*/) return D3DERR_NOTAVAILABLE_;
  if (quality) *quality = 1;
  return D3D_OK_;
}
// CheckDepthStencilMatch(adapter, devtype, adapterfmt, rtfmt, dsfmt)
int TRT_GUEST_ABI d9_CheckDepthStencilMatch(void*, u32 adapter, u32 devtype,
                                            u32 adapter_fmt, u32 rt_fmt,
                                            u32 ds_fmt) {
  if (adapter != 0u || !d9_valid_devtype(devtype)) return D3DERR_INVALIDCALL_;
  if (!d9_is_display_format(adapter_fmt)) return D3DERR_NOTAVAILABLE_;
  if (!d9_is_known_format(rt_fmt) || d9_is_depth_format(rt_fmt))
    return D3DERR_NOTAVAILABLE_;
  if (!d9_is_depth_format(ds_fmt)) return D3DERR_NOTAVAILABLE_;
  return D3D_OK_;
}
// CheckDeviceFormatConversion(adapter, devtype, srcfmt, targetfmt)
int TRT_GUEST_ABI d9_CheckDeviceFormatConversion(void*, u32 adapter, u32 devtype,
                                                 u32 src, u32 dst) {
  if (adapter != 0u || !d9_valid_devtype(devtype)) return D3DERR_INVALIDCALL_;
  if (!d9_is_known_format(src) || d9_is_depth_format(src))
    return D3DERR_NOTAVAILABLE_;
  if (!d9_is_display_format(dst)) return D3DERR_NOTAVAILABLE_;
  return D3D_OK_;
}
int TRT_GUEST_ABI d9_GetDeviceCaps(void*, u32 adapter, u32 devtype,
                                   void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  // D3DCAPS9 (d3d9caps.h, 296 bytes) filled to backend truth. The old
  // version wrote ~8 fields at shifted offsets (MaxTextureWidth landed in
  // LineCaps, VertexShaderVersion in NumSimultaneousRTs, version encoded
  // 0x00030000 instead of D3DVS_VERSION(3,0)=0xFFFE0300), so titles read
  // near-zero caps and disabled MRT/streams/skinning or refused to start.
  // Evidence per field is the host backend (src/host/d3d9_backend.hpp) and
  // this bridge's state arrays; fields the backend does not implement
  // (FFP lighting, user clip planes, alpha test, stencil ops beyond KEEP)
  // report 0/KEEP-only so titles take their CPU/fallback paths instead of
  // programming state that would be silently dropped.
  memset(out, 0, 0x128);  // sizeof(D3DCAPS9); never write past the struct
  u32* p = (u32*)out;
  float* f = (float*)out;
  p[0x00 / 4] = devtype ? devtype : 1u;  // DeviceType (HAL)
  p[0x04 / 4] = adapter;                 // AdapterOrdinal
  p[0x08 / 4] = 0x00020000;  // Caps: READ_SCANLINE (GetRasterStatus)
  p[0x0C / 4] = 0x30080000;  // Caps2: CANRENDERWINDOWED|MANAGERESOURCE|
                             //        DYNAMICTEXTURES
  p[0x10 / 4] = 0x00000320;  // Caps3: ALPHA_FULLSCREEN_FLIP_OR_DISCARD|
                             //        COPY_TO_VIDMEM|COPY_TO_SYSTEMMEM
  p[0x14 / 4] = 0x80000001;  // PresentationIntervals: IMMEDIATE|ONE
  p[0x18 / 4] = 0;           // CursorCaps: no hardware cursor
  p[0x1C / 4] = 0x0009AE90;  // DevCaps: EXECUTESYSTEMMEMORY|
                             //   TLVERTEXVIDEOMEMORY|TEXTUREVIDEOMEMORY|
                             //   DRAWPRIMTLVERTEX|CANRENDERAFTERFLIP|
                             //   DRAWPRIMITIVES2|DRAWPRIMITIVES2EX|
                             //   HWTRANSFORMANDLIGHT|HWRASTERIZATION
                             //   (transform+shaders on host GPU; FFP
                             //   lighting itself is NOT done, see
                             //   MaxActiveLights below)
  p[0x20 / 4] = 0x00045872;  // PrimitiveMiscCaps: MASKZ|CULLNONE|CULLCW|
                             //   CULLCCW|COLORWRITEENABLE|CLIPTLVERTS|
                             //   BLENDOP|MRTPOSTPIXELSHADERBLENDING
                             //   (no INDEPENDENTWRITEMASKS: one write
                             //   mask + RT0 blend state for all RTs)
  p[0x24 / 4] = 0x01400110;  // RasterCaps: ZTEST|ANISOTROPY|
                             //   COLORPERSPECTIVE|SCISSORTEST
                             //   (no fog, W-buffer, depth bias, LOD bias)
  p[0x28 / 4] = 0xFF;        // ZCmpCaps: all 8 compares (w2b_cmp)
  p[0x2C / 4] = 0x7FF;       // SrcBlendCaps: ZERO..SRCALPHASAT (map_blend)
  p[0x30 / 4] = 0x3FF;       // DestBlendCaps: ZERO..INVDESTCOLOR
  p[0x34 / 4] = 0;           // AlphaCmpCaps: no alpha test in backend
  p[0x38 / 4] = 0x8;         // ShadeCaps: COLORGOURAUDRGB
  p[0x3C / 4] = 0x1F95;      // TextureCaps: PERSPECTIVE|ALPHA|
                             //   TEXREPEATNOTSCALEDBYSIZE|PROJECTED|CUBEMAP|
                             //   VOLUMEMAP|MIPMAP|MIPCUBEMAP|MIPVOLUMEMAP
                             //   (NPOT is unrestricted on host D3D11, so no
                             //   POW2/SQUAREONLY/NONPOW2CONDITIONAL)
  // TextureFilterCaps: MINF/MAGF point+linear+aniso, MIPF point+linear
  // (w2b_get_sampler). Cube/volume/vertex-texture share the sampler; VS
  // textures are bound (VSSetShaderResources 0..3 in w2b_apply_draw_state).
  p[0x40 / 4] = 0x03070700;  // TextureFilterCaps
  p[0x44 / 4] = 0x03070700;  // CubeTextureFilterCaps
  p[0x48 / 4] = 0x03070700;  // VolumeTextureFilterCaps
  p[0x4C / 4] = 0x3F;        // TextureAddressCaps: WRAP|MIRROR|CLAMP|
                             //   BORDER|INDEPENDENTUV|MIRRORONCE (w2b_addr)
  p[0x50 / 4] = 0x3F;        // VolumeTextureAddressCaps
  p[0x54 / 4] = 0x7;         // LineCaps: TEXTURE|ZTEST|BLEND (no AA lines)
  p[0x58 / 4] = 8192;        // MaxTextureWidth (host D3D11 allows 16384;
  p[0x5C / 4] = 8192;        // MaxTextureHeight  8192 is the SM3-era max
                             //   titles size pools for)
  p[0x60 / 4] = 2048;        // MaxVolumeExtent (host Texture3D limit)
  p[0x64 / 4] = 8192;        // MaxTextureRepeat
  p[0x68 / 4] = 8192;        // MaxTextureAspectRatio
  p[0x6C / 4] = 16;          // MaxAnisotropy (sampler aniso honoured)
  f[0x70 / 4] = 1.0e10f;     // MaxVertexW
  f[0x74 / 4] = -32768.0f;   // GuardBandLeft
  f[0x78 / 4] = -32768.0f;   // GuardBandTop
  f[0x7C / 4] = 32768.0f;    // GuardBandRight
  f[0x80 / 4] = 32768.0f;    // GuardBandBottom
  f[0x84 / 4] = 0.0f;        // ExtentsAdjust
  p[0x88 / 4] = 0x1;         // StencilCaps: KEEP only (backend DSS hardcodes
                             //   KEEP/ALWAYS; ops/func state is dropped)
  p[0x8C / 4] = 8;           // FVFCaps: 8 texcoord sets
  p[0x90 / 4] = 0xF;         // TextureOpCaps: DISABLE|SELECTARG1|SELECTARG2|
                             //   MODULATE (FFP is diffuse*tex0 only)
  // Retained at 8: TSS state is stored for 8 stages, FVF carries 8 texcoord
  // sets and the shader path binds 16 samplers, but FFP stage compositing
  // beyond stage 0 is not done. Reporting 1 makes FFP titles refuse to
  // start; 8 renders stage 0 correctly and drops later stages. Known
  // retained overclaim, flagged in the finish-everything log.
  p[0x94 / 4] = 8;           // MaxTextureBlendStages
  p[0x98 / 4] = 8;           // MaxSimultaneousTextures
  p[0x9C / 4] = 0;           // VertexProcessingCaps: no FFP texgen/fog/lights
  p[0xA0 / 4] = 0;           // MaxActiveLights: FFP lighting not computed
                             //   (lights stored, never consumed)
  p[0xA4 / 4] = 0;           // MaxUserClipPlanes: planes stored, never
                             //   consumed by the backend
  p[0xA8 / 4] = 0;           // MaxVertexBlendMatrices: no FFP skinning
  p[0xAC / 4] = 0;           // MaxVertexBlendMatrixIndex
  f[0xB0 / 4] = 1.0f;        // MaxPointSize: point size not honoured
  p[0xB4 / 4] = 0x00FFFFFF;  // MaxPrimitiveCount
  p[0xB8 / 4] = 0x00FFFFFF;  // MaxVertexIndex (32-bit indices supported)
  p[0xBC / 4] = 8;           // MaxStreams (g_stream_*[8], backend binds 8)
  p[0xC0 / 4] = 2048;        // MaxStreamStride (host IASetVertexBuffers)
  p[0xC4 / 4] = 0xFFFE0300;  // VertexShaderVersion: D3DVS_VERSION(3,0)
  p[0xC8 / 4] = 256;         // MaxVertexShaderConst (512 stored)
  p[0xCC / 4] = 0xFFFF0300;  // PixelShaderVersion: D3DPS_VERSION(3,0)
  f[0xD0 / 4] = 3.4028235e38f;  // MaxPixelShaderValue (SM3 full float)
  p[0xD4 / 4] = 0xD;         // DevCaps2: STREAMOFFSET|
                             //   VERTEXELEMENTSCANSHARESTREAMOFFSET|
                             //   CAN_STRETCHRECT_FROM_TEXTURES
  p[0xD8 / 4] = 0;           // MasterAdapterOrdinal
  p[0xDC / 4] = 0;           // AdapterOrdinalInGroup
  p[0xE0 / 4] = 1;           // NumberOfAdaptersInGroup
  p[0xE4 / 4] = 0x1FFFF;     // DeclTypes: all 17 (w2b_decl_dxgi)
  p[0xE8 / 4] = 4;           // NumSimultaneousRTs (cur_rt[4], MRT bind)
  p[0xEC / 4] = 0x30000;     // StretchRectFilterCaps: MAGFPOINT|MAGFLINEAR
  p[0xF0 / 4] = 1;           // VS20Caps.Caps: PREDICATION
  p[0xF4 / 4] = 24;          // VS20Caps.DynamicFlowControlDepth
  p[0xF8 / 4] = 32;          // VS20Caps.NumTemps
  p[0xFC / 4] = 4;           // VS20Caps.StaticFlowControlDepth
  p[0x100 / 4] = 0xF;        // PS20Caps.Caps: ARBITRARYSWIZZLE|
                             //   GRADIENTINSTRUCTIONS|PREDICATION|
                             //   NODEPENDENTREADLIMIT
  p[0x104 / 4] = 24;         // PS20Caps.DynamicFlowControlDepth
  p[0x108 / 4] = 32;         // PS20Caps.NumTemps
  p[0x10C / 4] = 4;          // PS20Caps.StaticFlowControlDepth
  p[0x110 / 4] = 512;        // PS20Caps.NumInstructionSlots
  p[0x114 / 4] = 0x03070700; // VertexTextureFilterCaps (same sampler)
  p[0x118 / 4] = 65535;      // MaxVShaderInstructionsExecuted
  p[0x11C / 4] = 65535;      // MaxPShaderInstructionsExecuted
  p[0x120 / 4] = 512;        // MaxVertexShader30InstructionSlots
  p[0x124 / 4] = 512;        // MaxPixelShader30InstructionSlots
  return D3D_OK_;
}
void* TRT_GUEST_ABI d9_GetAdapterMonitor(void*, u32) { return (void*)0x11; }

// Direct3DCreate9(SDKVersion) -> IDirect3D9*  (module entry point)
void* TRT_GUEST_ABI trt_Direct3DCreate9(u32 sdk_version) {
  char line[128];
  snprintf(line, sizeof(line), "d3d9: Direct3DCreate9(sdk=%u) -> bridge",
           sdk_version);
  trt_core_log(line);
  if (!g_d3d9_root) {
    g_d3d9_root = obj_alloc(g_d3d9_vtbl, 0, 0);
    if (!g_d3d9_root) return nullptr;
  }
  ++g_d3d9_root->refcount;
  return g_d3d9_root;
}
int TRT_GUEST_ABI trt_Direct3DCreate9Ex(u32 sdk_version, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  char line[128];
  snprintf(line, sizeof(line), "d3d9: Direct3DCreate9Ex(sdk=%u) -> bridge Ex",
           sdk_version);
  trt_core_log(line);
  // The Ex object gets the 22-slot vtable: returning the plain 17-slot
  // object here (as before) let callers invoke CreateDeviceEx at slot 20
  // past the end of the vtable.
  ensure_ex_vtbls();
  if (!g_d3d9ex_root) {
    g_d3d9ex_root = obj_alloc(g_d3d9ex_vtbl, 0, 0);
    if (!g_d3d9ex_root)
      return d9_named_notimpl("Direct3DCreate9Ex: interface alloc failed");
  }
  ++g_d3d9ex_root->refcount;
  *out = g_d3d9ex_root;
  return D3D_OK_;
}

// Shared device creation for CreateDevice / CreateDeviceEx. The two flavors
// share all state, the backbuffer and the depth-stencil surface; they differ
// only in the device object's vtable (119 vs 133 slots) and singleton.
int d9_CreateDeviceImpl(u32 adapter, u32 dev_type, void* hwnd, u32 flags,
                        void* pp, void** out_dev, bool ex) {
  char line[192];
  snprintf(line, sizeof(line),
           "d3d9: CreateDevice%s(type=%u flags=0x%x) -> bridge device",
           ex ? "Ex" : "", dev_type, flags);
  trt_core_log(line);
  if (!out_dev || !pp) return D3DERR_INVALIDCALL_;
  if (!g_hooks.present) {
    trt_core_log("d3d9: CreateDevice -> D3DERR_NOTIMPL "
                 "(no host D3D11 backend bound)");
    return D3DERR_NOTIMPL_;  // no host backend bound
  }
  if (trt_telemetry_progress) trt_telemetry_progress("device9");
  init_default_state();
  g_creation.adapter = adapter;
  g_creation.devtype = dev_type ? dev_type : 1u;
  g_creation.hwnd = (u32)(uintptr_t)hwnd;
  g_creation.flags = flags;
  // D3DPRESENT_PARAMETERS: +0 BackBufferWidth, +4 Height
  u32* p = (u32*)pp;
  const u32 bw = p[0] ? p[0] : (g_hooks.width ? g_hooks.width : 1280u);
  const u32 bh = p[1] ? p[1] : (g_hooks.height ? g_hooks.height : 720u);
  g_vp = {0, 0, bw, bh, 0.f, 1.f};
  g_scissor[0] = 0; g_scissor[1] = 0; g_scissor[2] = (i32)bw; g_scissor[3] = (i32)bh;
  if (g_hooks.set_viewport) g_hooks.set_viewport(&g_vp, g_hooks.user);
  if (!g_backbuffer) g_backbuffer = obj_alloc(g_surf9_vtbl, 0, 4, bw, bh, 21);
  else { g_backbuffer->w = bw; g_backbuffer->h = bh; }
  if (!g_default_ds) g_default_ds = obj_alloc(g_surf9_vtbl, 0, 4, bw, bh, 75 /*D24S8*/);
  else { g_default_ds->w = bw; g_default_ds->h = bh; }
  if (ex) {
    ensure_ex_vtbls();
    if (!g_devex) {
      g_devex = obj_alloc(g_dev9ex_vtbl, 0, 0);
      if (!g_devex)
        return d9_named_notimpl("CreateDeviceEx: device alloc failed");
    }
    ++g_devex->refcount;
    *out_dev = g_devex;
  } else {
    if (!g_dev) {
      g_dev = obj_alloc(g_dev9_vtbl, 0, 0);
      if (!g_dev) return d9_named_notimpl("CreateDevice: device alloc failed");
    }
    ++g_dev->refcount;
    *out_dev = g_dev;
  }
  return D3D_OK_;
}

// CreateDevice(adapter, type, hwnd, flags, D3DPRESENT_PARAMETERS*, out_dev)
int TRT_GUEST_ABI d9_CreateDevice(void*, u32 adapter, u32 dev_type, void* hwnd,
                                  u32 flags, void* pp, void** out_dev) {
  return d9_CreateDeviceImpl(adapter, dev_type, hwnd, flags, pp, out_dev, false);
}

// ---- IDirect3D9Ex (root slots 17-21) ----
// D3DDISPLAYMODEEX { UINT Width, Height, RefreshRate; D3DFORMAT Format;
//                    D3DSCANLINEORDERING ScanLineOrdering; } = 20 bytes
void fill_display_mode_ex(void* out, u32 fmt) {
  u32* p = (u32*)out;
  p[0] = g_hooks.width ? g_hooks.width : 1280u;
  p[1] = g_hooks.height ? g_hooks.height : 720u;
  p[2] = 60;
  p[3] = fmt ? fmt : 21u /*D3DFMT_X8R8G8B8*/;
  p[4] = 0;  // D3DSCANLINEORDERING_UNKNOWN
}

// GetAdapterModeCountEx(adapter, D3DDISPLAYMODEFILTER*) — one mode, like the
// non-Ex enumeration (the console has a single display mode).
u32 TRT_GUEST_ABI d9_GetAdapterModeCountEx(void*, u32 adapter, const void* filter) {
  if (adapter != 0u) return 0;
  if (filter) {
    const u32* f = (const u32*)filter;
    if (f[0] != 20u) return 0;  // D3DDISPLAYMODEFILTER.Size must be 20
    if (f[1] != 0u && !d9_is_display_format(f[1])) return 0;
  }
  return 1;
}
// EnumAdapterModesEx(adapter, filter, mode, D3DDISPLAYMODEEX*)
// D3DDISPLAYMODEFILTER { UINT Size; D3DFORMAT Format;
//                        D3DSCANLINEORDERING ScanLineOrdering; }
int TRT_GUEST_ABI d9_EnumAdapterModesEx(void*, u32, const void* filter, u32 mode,
                                        void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  const u32* f = (const u32*)filter;
  if (f && f[0] != 20u) return D3DERR_INVALIDCALL_;
  if (mode > 0) return D3DERR_INVALIDCALL_;  // exactly one mode
  const u32 fmt = f ? f[1] : 0u;
  if (fmt != 0u && !d9_is_display_format(fmt)) return D3DERR_INVALIDCALL_;
  fill_display_mode_ex(out, fmt);
  return D3D_OK_;
}
// GetAdapterDisplayModeEx(adapter, D3DDISPLAYMODEEX*, D3DDISPLAYROTATION*)
int TRT_GUEST_ABI d9_GetAdapterDisplayModeEx(void*, u32, void* mode_out,
                                             void* rot_out) {
  if (!mode_out) return D3DERR_INVALIDCALL_;
  fill_display_mode_ex(mode_out, 21u /*D3DFMT_X8R8G8B8*/);
  if (rot_out) *(u32*)rot_out = 0;  // D3DDISPLAYROTATION_IDENTITY
  return D3D_OK_;
}
// CreateDeviceEx(adapter, type, hwnd, flags, D3DPRESENT_PARAMETERS*,
//                D3DDISPLAYMODEEX* fullscreen_mode, out_dev)
int TRT_GUEST_ABI d9_CreateDeviceEx(void*, u32 adapter, u32 dev_type, void* hwnd,
                                    u32 flags, void* pp, void* fullscreen_mode,
                                    void** out_dev) {
  (void)fullscreen_mode;  // always windowed here
  return d9_CreateDeviceImpl(adapter, dev_type, hwnd, flags, pp, out_dev, true);
}
// GetAdapterLUID(adapter, LUID*) — the console backend has no adapter LUID;
// a zero LUID is the honest value (D3D9On12 does the same for its adapter).
int TRT_GUEST_ABI d9_GetAdapterLUID(void*, u32, void* luid_out) {
  if (!luid_out) return D3DERR_INVALIDCALL_;
  ((u32*)luid_out)[0] = 0;
  ((u32*)luid_out)[1] = 0;
  return D3D_OK_;
}

// ---- resource creation (device slots 23-30, 86, 91, 106) ----
int TRT_GUEST_ABI dev_CreateTexture(void*, u32 w, u32 h, u32 levels, u32 usage,
                                    u32 fmt, u32 pool, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  const u32 lv = d9_norm_levels(levels, w, h, 1);
  const u64 footprint = d9_tex_footprint(w, h, 1, 1, lv, fmt);
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_TEXTURE, footprint, "CreateTexture"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  const u32 hnd = g_hooks.create_tex
                      ? g_hooks.create_tex(w, h, lv, usage, fmt, g_hooks.user)
                      : gpu_alloc(1, w, h, lv, 0, usage, fmt);
  if (hnd && hnd < 65536u && !gpu_at(hnd)) {
    gpu_bind(hnd, 1, w, h, 1, lv, 0, usage, fmt, 0);
  }
  d9_attach_charge(hnd, TRT_GPU_CLASS_TEXTURE, footprint);
  d9_obj* o = obj_alloc(g_tex9_vtbl, hnd, 1, w, h, fmt);
  if (!o) {
    d9_rollback_create(hnd);
    return d9_named_notimpl("resource create: object alloc failed");
  }
  o->sub_level = lv;
  o->pool = pool;
  *out = o;
  char line[160];
  snprintf(line, sizeof(line), "d3d9: CreateTexture(%ux%u fmt=%u) -> h%u", w,
           h, fmt, hnd);
  trt_core_log(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateVolumeTexture(void*, u32 w, u32 h, u32 depth,
                                          u32 levels, u32 usage, u32 fmt,
                                          u32 pool, void** out, void**) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  const u32 d = depth ? depth : 1u;
  const u32 lv = d9_norm_levels(levels, w, h, d);
  const u64 footprint = d9_tex_footprint(w, h, d, 1, lv, fmt);
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_TEXTURE, footprint,
                           "CreateVolumeTexture"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  const u32 hnd = g_hooks.create_tex_ex
                      ? g_hooks.create_tex_ex(9, w, h, d, lv, usage, fmt,
                                              g_hooks.user)
                      : gpu_alloc(9, w, h, lv, 0, usage, fmt, d);
  if (hnd && hnd < 65536u && !gpu_at(hnd)) {
    gpu_bind(hnd, 9, w, h, d, lv, 0, usage, fmt, 0);
  }
  d9_attach_charge(hnd, TRT_GPU_CLASS_TEXTURE, footprint);
  d9_obj* o = obj_alloc(g_voltex9_vtbl, hnd, 9, w, h, fmt);
  if (!o) {
    d9_rollback_create(hnd);
    return d9_named_notimpl("resource create: object alloc failed");
  }
  o->sub_face = d;
  o->sub_level = lv;
  o->pool = pool;
  auto* cpu = new d9_surf_cpu();
  cpu->w = w; cpu->h = h; cpu->depth = d;
  cpu->pitch = (u32)trt_d3d9_row_pitch(w, fmt);
  cpu->fmt = fmt;
  o->extra = cpu;
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateCubeTexture(void*, u32 edge, u32 levels, u32 usage,
                                        u32 fmt, u32 pool, void** out, void**) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  const u32 lv = d9_norm_levels(levels, edge, edge, 1);
  const u64 footprint = d9_tex_footprint(edge, edge, 1, 6, lv, fmt);
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_TEXTURE, footprint,
                           "CreateCubeTexture"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  const u32 hnd = g_hooks.create_tex_ex
                      ? g_hooks.create_tex_ex(8, edge, edge, 6, lv, usage, fmt,
                                              g_hooks.user)
                      : gpu_alloc(8, edge, edge, lv, 0, usage, fmt, 6);
  if (hnd && hnd < 65536u && !gpu_at(hnd)) {
    gpu_bind(hnd, 8, edge, edge, 6, lv, 0, usage, fmt, 0);
  }
  d9_attach_charge(hnd, TRT_GPU_CLASS_TEXTURE, footprint);
  d9_obj* o = obj_alloc(g_cube9_vtbl, hnd, 8, edge, edge, fmt);
  if (!o) {
    d9_rollback_create(hnd);
    return d9_named_notimpl("resource create: object alloc failed");
  }
  o->sub_face = 6;
  o->sub_level = lv;
  o->pool = pool;
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateVertexBuffer(void*, u32 bytes, u32 usage, u32 fvf,
                                         u32 pool, void** out, void** handle) {
  (void)pool; (void)handle;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_BUFFER, bytes, "CreateVertexBuffer"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  const u32 hnd = g_hooks.create_buf
                      ? g_hooks.create_buf(bytes, 0, g_hooks.user)
                      : gpu_alloc(2, 0, 0, 1, bytes, usage, fvf);
  if (hnd && hnd < 65536u && !gpu_at(hnd)) {
    gpu_bind(hnd, 2, 0, 0, 1, 1, bytes, usage, fvf, 0);
  }
  d9_attach_charge(hnd, TRT_GPU_CLASS_BUFFER, bytes);
  d9_obj* o = obj_alloc(g_vb9_vtbl, hnd, 2);
  if (!o) {
    d9_rollback_create(hnd);
    return d9_named_notimpl("resource create: object alloc failed");
  }
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateIndexBuffer(void*, u32 bytes, u32 usage, u32 fmt,
                                        u32 pool, void** out, void** handle) {
  (void)pool; (void)handle;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_BUFFER, bytes, "CreateIndexBuffer"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  const u32 hnd = g_hooks.create_buf
                      ? g_hooks.create_buf(bytes, 1, g_hooks.user)
                      : gpu_alloc(3, 0, 0, 1, bytes, usage, fmt);
  if (hnd && hnd < 65536u && !gpu_at(hnd)) {
    gpu_bind(hnd, 3, 0, 0, 1, 1, bytes, usage, fmt, 0);
  }
  d9_attach_charge(hnd, TRT_GPU_CLASS_BUFFER, bytes);
  if (g_hooks.set_index_fmt && hnd) {
    g_hooks.set_index_fmt(hnd, fmt == 102u ? 1u : 0u, g_hooks.user);
  }
  d9_obj* o = obj_alloc(g_ib9_vtbl, hnd, 3, 0, 0, fmt);
  if (!o) {
    d9_rollback_create(hnd);
    return d9_named_notimpl("resource create: object alloc failed");
  }
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateRenderTarget(void*, u32 w, u32 h, u32 fmt, u32 multi,
                                         u32 msq, int windowed, void** out,
                                         void** handle) {
  (void)multi; (void)msq; (void)windowed; (void)handle;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  const u64 footprint = d9_tex_footprint(w, h, 1, 1, 1, fmt);
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_SURFACE, footprint,
                           "CreateRenderTarget"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  const u32 hnd = g_hooks.create_tex
                      ? g_hooks.create_tex(w, h, 1, 1 /*RENDERTARGET*/, fmt,
                                           g_hooks.user)
                      : gpu_alloc(4, w, h, 1, 0, 1, fmt);
  if (hnd && hnd < 65536u && !gpu_at(hnd)) {
    gpu_bind(hnd, 4, w, h, 1, 1, 0, 1 /*RENDERTARGET*/, fmt, 0);
  }
  d9_attach_charge(hnd, TRT_GPU_CLASS_SURFACE, footprint);
  d9_obj* o = obj_alloc(g_surf9_vtbl, hnd, 4, w, h, fmt);
  if (!o) {
    d9_rollback_create(hnd);
    return d9_named_notimpl("resource create: object alloc failed");
  }
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateDepthStencilSurface(void*, u32 w, u32 h,
                                                u32 fmt, u32 multi, u32 msq,
                                                int discard, int zenable,
                                                void** out) {
  (void)multi; (void)msq; (void)discard; (void)zenable;
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  const u64 footprint = d9_tex_footprint(w, h, 1, 1, 1, fmt);
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_SURFACE, footprint,
                           "CreateDepthStencilSurface"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  const u32 hnd = g_hooks.create_tex
                      ? g_hooks.create_tex(w, h, 1, 2u /*DEPTHSTENCIL*/, fmt,
                                           g_hooks.user)
                      : gpu_alloc(4, w, h, 1, 0, 2u, fmt);
  if (hnd && hnd < 65536u && !gpu_at(hnd)) {
    gpu_bind(hnd, 4, w, h, 1, 1, 0, 2u /*DEPTHSTENCIL*/, fmt, 0);
  }
  d9_attach_charge(hnd, TRT_GPU_CLASS_SURFACE, footprint);
  d9_obj* o = obj_alloc(g_surf9_vtbl, hnd, 4, w, h, fmt);
  if (!o) {
    d9_rollback_create(hnd);
    return d9_named_notimpl("resource create: object alloc failed");
  }
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateOffscreenPlainSurface(void*, u32 w, u32 h, u32 fmt,
                                                  u32 pool, void** out, void**) {
  (void)pool;
  if (!out || !w || !h) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  const u32 pitch = (u32)trt_d3d9_row_pitch(w, fmt);
  const u64 footprint = (u64)pitch * (u64)h;
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_SURFACE, footprint,
                           "CreateOffscreenPlainSurface"))
    return D3DERR_OUTOFVIDEOMEMORY_;
  d9_obj* o = obj_alloc(g_offscreen_surf9_vtbl, 0, 4, w, h, fmt);
  if (!o) {
    trt_mem_budget_discharge_gpu(TRT_GPU_CLASS_SURFACE, footprint);
    return d9_named_notimpl("CreateOffscreenPlainSurface: object alloc failed");
  }
  auto* cpu = new d9_surf_cpu();
  cpu->w = w; cpu->h = h; cpu->depth = 1; cpu->pitch = pitch; cpu->fmt = fmt;
  cpu->charged = footprint;
  cpu->pixels.resize((size_t)pitch * h, 0);
  o->extra = cpu;
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateShaderCommon(u32 is_ps, const u32* code, void** out) {
  if (!out || !code) return D3DERR_INVALIDCALL_;
  const u32 bytes = scan_dx9_shader_bytes(code);
  if (bytes < 8u) return D3DERR_INVALIDCALL_;
  const MOJOSHADER_parseData* pd = MOJOSHADER_parse(
      MOJOSHADER_PROFILE_HLSL, "main", (const unsigned char*)code, bytes,
      nullptr, 0, nullptr, 0, nullptr, nullptr, nullptr);
  u32 hnd = 0;
  if (g_hooks.create_shader && pd && pd->error_count == 0 && pd->output) {
    hnd = g_hooks.create_shader(is_ps, (u32)pd->major_ver, (u32)pd->minor_ver,
                                pd->output, (u32)pd->output_len, pd,
                                g_hooks.user);
  }
  if (!pd || pd->error_count != 0 || !pd->output ||
      (g_hooks.create_shader && hnd == 0)) {
    if (trt_telemetry_gfx_shader_fail) trt_telemetry_gfx_shader_fail();
  }
  const u64 footprint =
      (u64)bytes + (pd && pd->output ? (u64)pd->output_len : 0);
  if (!d9_charge_or_refuse(TRT_GPU_CLASS_SHADER, footprint,
                           is_ps ? "CreatePixelShader"
                                 : "CreateVertexShader")) {
    if (g_hooks.release && hnd) g_hooks.release(hnd, g_hooks.user);
    if (pd) MOJOSHADER_freeParseData(pd);
    *out = nullptr;
    return D3DERR_OUTOFVIDEOMEMORY_;
  }
  d9_obj* o = obj_alloc(is_ps ? g_ps9_vtbl : g_vs9_vtbl, hnd, is_ps ? 6u : 5u);
  if (!o) {
    trt_mem_budget_discharge_gpu(TRT_GPU_CLASS_SHADER, footprint);
    if (pd) MOJOSHADER_freeParseData(pd);
    return d9_named_notimpl("shader create: object alloc failed");
  }
  auto* sb = new d9_shader_blob();
  sb->bytecode.assign(code, code + (bytes / 4u));
  sb->parsed = pd;
  sb->charged = footprint;
  o->extra = sb;
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateVertexShader(void*, const u32* code, void** out) {
  return dev_CreateShaderCommon(0u, code, out);
}
int TRT_GUEST_ABI dev_CreatePixelShader(void*, const u32* code, void** out) {
  return dev_CreateShaderCommon(1u, code, out);
}
int TRT_GUEST_ABI dev_CreateVertexDeclaration(void*, const void* elems_v,
                                              void** out) {
  if (!out || !elems_v) return D3DERR_INVALIDCALL_;
  const d3d9_vert_elem* in = (const d3d9_vert_elem*)elems_v;
  u32 n = 0;
  while (n < 64u) {
    if (in[n].stream == 0xFFu) { ++n; break; }
    ++n;
  }
  if (n == 0) return D3DERR_INVALIDCALL_;
  const u32 hnd = g_hooks.create_decl
                      ? g_hooks.create_decl(in, n, g_hooks.user)
                      : 0u;
  d9_obj* o = obj_alloc(g_decl9_vtbl, hnd, 7);
  if (!o) return d9_named_notimpl("CreateVertexDeclaration: object alloc failed");
  auto* db = new d9_decl_blob();
  db->elems.assign(in, in + n);
  o->extra = db;
  *out = o;
  return D3D_OK_;
}

// ---- state marshalling & StateBlock ----
void sb_capture_block(d9_state_block* sb, u32 type) {
  if (!sb) return;
  sb->type = type;
  if (type == 1u /*ALL*/ || type == 3u /*VERTEX*/) {
    sb->has_fvf = true; sb->fvf = g_cur_fvf;
    sb->has_decl = true; sb->decl = g_cur_decl;
    sb->has_vs = true; sb->vs = g_cur_vs;
    sb->has_vs_cf = true;
    memcpy(sb->vs_cf, g_vs_const_f, sizeof(sb->vs_cf));
  }
  if (type == 1u /*ALL*/ || type == 2u /*PIXEL*/) {
    sb->has_ps = true; sb->ps = g_cur_ps;
    sb->has_ps_cf = true;
    memcpy(sb->ps_cf, g_ps_const_f, sizeof(sb->ps_cf));
    for (u32 i = 0; i < 16u; ++i) { sb->tex_mask[i] = 1u; sb->tex[i] = g_cur_tex[i]; }
  }
  for (u32 i = 0; i < 256u; ++i) {
    sb->rs_mask[i] = sb_type_has_rs(type, i) ? 1u : 0u;
    sb->rs[i] = g_rs[i];
  }
  if (sb_type_pixel(type)) {
    for (u32 st = 0; st < 16u; ++st)
      for (u32 k = 0; k < 14u; ++k) {
        sb->samp_mask[st][k] = 1u;
        sb->samp[st][k] = g_d9_samp[st][k];
      }
    for (u32 st = 0; st < 8u; ++st)
      for (u32 k = 0; k < 33u; ++k) {
        sb->tss_mask[st][k] = 1u;
        sb->tss[st][k] = g_d9_tss[st][k];
      }
    for (u32 i = 0; i < 16u; ++i) {
      sb->ps_ci_mask[i] = 1u;
      sb->ps_cb_mask[i] = 1u;
      memcpy(sb->ps_ci + i * 4u, g_ps_const_i + i * 4u, 16u);
      sb->ps_cb[i] = g_ps_const_b[i];
    }
  } else {
    for (u32 i = 0; i < 16u; ++i) { sb->tex_mask[i] = 0u; }
  }
  if (sb_type_vertex(type)) {
    for (u32 i = 0; i < 260u; ++i) {
      sb->xf_mask[i] = 1u;
      memcpy(sb->xf[i], g_transforms[i], 64u);
    }
    for (u32 i = 0; i < 6u; ++i) {
      sb->clip_mask[i] = 1u;
      memcpy(sb->clip[i], g_d9_clip_planes[i], 16u);
    }
    for (u32 i = 0; i < 8u; ++i) {
      sb->stream_mask[i] = 1u;
      sb->stream_obj[i] = g_stream_vb_obj[i];
      sb->stream_off[i] = g_stream_offset[i];
      sb->stream_stride[i] = g_stream_stride[i];
      sb->freq_mask[i] = 1u;
      sb->freq[i] = g_stream_freq[i];
    }
    sb->has_ib = true;
    sb->ib = g_index_ib_obj;
    for (u32 i = 0; i < 16u; ++i) {
      sb->vs_ci_mask[i] = 1u;
      sb->vs_cb_mask[i] = 1u;
      memcpy(sb->vs_ci + i * 4u, g_vs_const_i + i * 4u, 16u);
      sb->vs_cb[i] = g_vs_const_b[i];
    }
  }
  if (type == 1u) {
    sb->has_vp = true;
    sb->vp = g_vp;
  }
}

int TRT_GUEST_ABI dev_SetTransform(void*, u32 kind, const void* m) {
  if (!m) return D3DERR_INVALIDCALL_;
  const u32 idx = (kind < 260u) ? kind : 0u;
  if (g_recording_sb) {  // recorded, not applied to the device
    g_recording_sb->xf_mask[idx] = 1u;
    memcpy(g_recording_sb->xf[idx], m, 64);
    return D3D_OK_;
  }
  memcpy(g_transforms[idx], m, 64);
  if (g_hooks.set_transform) g_hooks.set_transform(kind, (const float*)m, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetTransform(void*, u32 kind, void* m) {
  if (!m) return D3DERR_INVALIDCALL_;
  const u32 idx = (kind < 260u) ? kind : 0u;
  memcpy(m, g_transforms[idx], 64);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_MultiplyTransform(void* self, u32 kind, const void* m_v) {
  if (!m_v) return D3DERR_INVALIDCALL_;
  const u32 idx = (kind < 260u) ? kind : 0u;
  const float* a = (const float*)m_v;
  const float* b = g_transforms[idx];
  float r[16] = {};
  for (int row = 0; row < 4; ++row)
    for (int col = 0; col < 4; ++col)
      for (int k = 0; k < 4; ++k)
        r[row * 4 + col] += a[row * 4 + k] * b[k * 4 + col];
  if (g_recording_sb) {
    // multiply against the value the recording will leave in place
    const float* base = g_recording_sb->xf_mask[idx] ? g_recording_sb->xf[idx] : b;
    float rr[16] = {};
    for (int row = 0; row < 4; ++row)
      for (int col = 0; col < 4; ++col)
        for (int k = 0; k < 4; ++k)
          rr[row * 4 + col] += a[row * 4 + k] * base[k * 4 + col];
    return dev_SetTransform(self, kind, rr);
  }
  return dev_SetTransform(self, kind, r);
}
int TRT_GUEST_ABI dev_SetViewport(void*, const void* vp) {
  if (!vp) return D3DERR_INVALIDCALL_;
  if (g_recording_sb) {
    g_recording_sb->has_vp = true;
    memcpy(&g_recording_sb->vp, vp, sizeof(g_vp));
    return D3D_OK_;
  }
  memcpy(&g_vp, vp, sizeof(g_vp));
  if (g_hooks.set_viewport) g_hooks.set_viewport(&g_vp, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetViewport(void*, void* vp) {
  if (!vp) return D3DERR_INVALIDCALL_;
  memcpy(vp, &g_vp, sizeof(g_vp));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetRenderState(void*, u32 state, u32 value) {
  if (g_recording_sb) {
    if (state < 256u) {
      g_recording_sb->rs_mask[state] = 1u;
      g_recording_sb->rs[state] = value;
    }
    return D3D_OK_;
  }
  if (state < 256u) g_rs[state] = value;
  if (g_hooks.set_rs) g_hooks.set_rs(state, value, g_hooks.user);
  if (state == 174u /*D3DRS_SCISSORTESTENABLE*/ && g_hooks.set_scissor) {
    g_hooks.set_scissor(value != 0u ? 1 : 0, g_scissor[0], g_scissor[1],
                        g_scissor[2], g_scissor[3], g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetRenderState(void*, u32 state, u32* out) {
  if (out) *out = (state < 256u) ? g_rs[state] : 0u;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetTexture(void*, u32 stage, void* tex) {
  if (g_recording_sb) {
    if (stage < 16u) {
      g_recording_sb->tex_mask[stage] = 1u;
      g_recording_sb->tex[stage] = (d9_obj*)tex;
    }
    return D3D_OK_;
  }
  if (stage < 16u) g_cur_tex[stage] = (d9_obj*)tex;
  const u32 hnd = tex ? ((d9_obj*)tex)->handle : 0;
  if (g_hooks.set_texture) g_hooks.set_texture(stage, hnd, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetTexture(void*, u32 stage, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = (stage < 16u) ? g_cur_tex[stage] : nullptr;
  if (*out) ++((d9_obj*)*out)->refcount;
  return D3D_OK_;
}
float g_d9_material[17] = {};
constexpr u32 k_d9_max_lights = 16;
u32 g_d9_lights[k_d9_max_lights][26] = {};
int g_d9_light_enabled[k_d9_max_lights] = {};
u32 g_d9_clip_status[2] = {};
u32 g_d9_cur_palette = 0;
// 256 texture palettes x 256 PALETTEENTRY (4 bytes: peRed, peGreen, peBlue,
// peFlags). D3D8 has the same store; D3D9's Set/GetPaletteEntries now round-
// trip instead of Set silently succeeding on a discarded buffer.
u8 g_d9_palettes[256][256 * 4] = {};
u16 g_d9_gamma_ramp[3 * 256] = {};
bool g_d9_gamma_set = false;

int TRT_GUEST_ABI dev_GetSamplerState(void*, u32 stage, u32 state, u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = (stage < 16u && state < 14u) ? g_d9_samp[stage][state] : 0u;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetSamplerState(void*, u32 stage, u32 state, u32 value) {
  if (g_recording_sb) {
    if (stage < 16u && state < 14u) {
      g_recording_sb->samp_mask[stage][state] = 1u;
      g_recording_sb->samp[stage][state] = value;
    }
    return D3D_OK_;
  }
  if (stage < 16u && state < 14u) g_d9_samp[stage][state] = value;
  if (g_hooks.set_sampler) g_hooks.set_sampler(stage, state, value, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetTextureStageState(void*, u32 stage, u32 state, u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = (stage < 8u && state < 33u) ? g_d9_tss[stage][state] : 0u;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetTextureStageState(void*, u32 stage, u32 state, u32 value) {
  if (g_recording_sb) {
    if (stage < 8u && state < 33u) {
      g_recording_sb->tss_mask[stage][state] = 1u;
      g_recording_sb->tss[stage][state] = value;
    }
    return D3D_OK_;
  }
  if (stage < 8u && state < 33u) g_d9_tss[stage][state] = value;
  if (g_hooks.set_sampler) g_hooks.set_sampler(stage, state, value, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetFVF(void*, u32 fvf) {
  if (g_recording_sb) {
    g_recording_sb->has_fvf = true;
    g_recording_sb->fvf = fvf;
    return D3D_OK_;
  }
  g_cur_fvf = fvf;
  if (g_hooks.set_fvf) g_hooks.set_fvf(fvf, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetVertexDeclaration(void*, void* decl) {
  if (g_recording_sb) {
    g_recording_sb->has_decl = true;
    g_recording_sb->decl = (d9_obj*)decl;
    return D3D_OK_;
  }
  g_cur_decl = (d9_obj*)decl;
  if (g_hooks.set_decl)
    g_hooks.set_decl(decl ? ((d9_obj*)decl)->handle : 0u, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetVertexDeclaration(void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = g_cur_decl;
  if (g_cur_decl) ++g_cur_decl->refcount;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetVertexShader(void*, void* vs) {
  if (g_recording_sb) {
    g_recording_sb->has_vs = true;
    g_recording_sb->vs = (d9_obj*)vs;
    return D3D_OK_;
  }
  g_cur_vs = (d9_obj*)vs;
  if (g_hooks.set_shader)
    g_hooks.set_shader(0u, vs ? ((d9_obj*)vs)->handle : 0u, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetVertexShader(void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = g_cur_vs;
  if (g_cur_vs) ++g_cur_vs->refcount;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetPixelShader(void*, void* ps) {
  if (g_recording_sb) {
    g_recording_sb->has_ps = true;
    g_recording_sb->ps = (d9_obj*)ps;
    return D3D_OK_;
  }
  g_cur_ps = (d9_obj*)ps;
  if (g_hooks.set_shader)
    g_hooks.set_shader(1u, ps ? ((d9_obj*)ps)->handle : 0u, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetPixelShader(void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = g_cur_ps;
  if (g_cur_ps) ++g_cur_ps->refcount;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetVertexShaderConstantF(void*, u32 start, const float* d,
                                               u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 512u) {
    const u32 n = (start + count <= 512u) ? count : (512u - start);
    if (g_recording_sb) {
      g_recording_sb->has_vs_cf = true;
      if (start < 256u) {
        const u32 nc = (start + n <= 256u) ? n : (256u - start);
        memcpy(g_recording_sb->vs_cf + start * 4u, d, nc * 16u);
      }
      return D3D_OK_;
    }
    memcpy(g_vs_const_f + start * 4u, d, n * 16u);
  }
  if (g_hooks.set_shader_const_f)
    g_hooks.set_shader_const_f(0u, start, d, count, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetVertexShaderConstantF(void*, u32 start, float* d,
                                               u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 512u) {
    const u32 n = (start + count <= 512u) ? count : (512u - start);
    memcpy(d, g_vs_const_f + start * 4u, n * 16u);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetPixelShaderConstantF(void*, u32 start, const float* d,
                                              u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 512u) {
    const u32 n = (start + count <= 512u) ? count : (512u - start);
    if (g_recording_sb) {
      g_recording_sb->has_ps_cf = true;
      if (start < 224u) {
        const u32 nc = (start + n <= 224u) ? n : (224u - start);
        memcpy(g_recording_sb->ps_cf + start * 4u, d, nc * 16u);
      }
      return D3D_OK_;
    }
    memcpy(g_ps_const_f + start * 4u, d, n * 16u);
  }
  if (g_hooks.set_shader_const_f)
    g_hooks.set_shader_const_f(1u, start, d, count, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetPixelShaderConstantF(void*, u32 start, float* d,
                                              u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 512u) {
    const u32 n = (start + count <= 512u) ? count : (512u - start);
    memcpy(d, g_ps_const_f + start * 4u, n * 16u);
  }
  return D3D_OK_;
}

// ---- StateBlock methods & device creation ----
// defined further down; state-block Apply replays through the setters
int TRT_GUEST_ABI dev_SetSamplerState(void*, u32, u32, u32);
int TRT_GUEST_ABI dev_SetTextureStageState(void*, u32, u32, u32);
int TRT_GUEST_ABI dev_SetClipPlane(void*, u32, const float*);
int TRT_GUEST_ABI dev_SetStreamSource(void*, u32, void*, u32, u32);
int TRT_GUEST_ABI dev_SetIndices(void*, void*);
int TRT_GUEST_ABI dev_SetStreamSourceFreq(void*, u32, u32);
int TRT_GUEST_ABI dev_SetVertexShaderConstantI(void*, u32, const int*, u32);
int TRT_GUEST_ABI dev_SetVertexShaderConstantB(void*, u32, const int*, u32);
int TRT_GUEST_ABI dev_SetPixelShaderConstantI(void*, u32, const int*, u32);
int TRT_GUEST_ABI dev_SetPixelShaderConstantB(void*, u32, const int*, u32);
int TRT_GUEST_ABI sb_Capture(void* self) {
  d9_obj* o = (d9_obj*)self;
  d9_state_block* sb = (d9_state_block*)o->extra;
  if (!sb) return D3DERR_INVALIDCALL_;
  sb_capture_block(sb, sb->type);
  return D3D_OK_;
}
int TRT_GUEST_ABI sb_Apply(void* self) {
  d9_obj* o = (d9_obj*)self;
  const d9_state_block* sb = (const d9_state_block*)o->extra;
  if (!sb) return D3DERR_INVALIDCALL_;
  d9_state_block* prev = g_recording_sb;
  g_recording_sb = nullptr;
  for (u32 i = 0; i < 256u; ++i) {
    if (sb->rs_mask[i]) dev_SetRenderState(nullptr, i, sb->rs[i]);
  }
  for (u32 i = 0; i < 16u; ++i) {
    if (sb->tex_mask[i]) dev_SetTexture(nullptr, i, sb->tex[i]);
  }
  if (sb->has_fvf) dev_SetFVF(nullptr, sb->fvf);
  if (sb->has_decl) dev_SetVertexDeclaration(nullptr, sb->decl);
  if (sb->has_vs) dev_SetVertexShader(nullptr, sb->vs);
  if (sb->has_ps) dev_SetPixelShader(nullptr, sb->ps);
  if (sb->has_vs_cf) dev_SetVertexShaderConstantF(nullptr, 0u, sb->vs_cf, 256u);
  if (sb->has_ps_cf) dev_SetPixelShaderConstantF(nullptr, 0u, sb->ps_cf, 224u);
  for (u32 st = 0; st < 16u; ++st)
    for (u32 k = 0; k < 14u; ++k)
      if (sb->samp_mask[st][k]) dev_SetSamplerState(nullptr, st, k, sb->samp[st][k]);
  for (u32 st = 0; st < 8u; ++st)
    for (u32 k = 0; k < 33u; ++k)
      if (sb->tss_mask[st][k]) dev_SetTextureStageState(nullptr, st, k, sb->tss[st][k]);
  for (u32 i = 0; i < 260u; ++i)
    if (sb->xf_mask[i]) dev_SetTransform(nullptr, i, sb->xf[i]);
  if (sb->has_vp) dev_SetViewport(nullptr, &sb->vp);
  for (u32 i = 0; i < 6u; ++i)
    if (sb->clip_mask[i]) dev_SetClipPlane(nullptr, i, sb->clip[i]);
  for (u32 i = 0; i < 8u; ++i) {
    if (sb->stream_mask[i])
      dev_SetStreamSource(nullptr, i, sb->stream_obj[i], sb->stream_off[i],
                          sb->stream_stride[i]);
    if (sb->freq_mask[i]) dev_SetStreamSourceFreq(nullptr, i, sb->freq[i]);
  }
  if (sb->has_ib) dev_SetIndices(nullptr, sb->ib);
  for (u32 i = 0; i < 16u; ++i) {
    if (sb->vs_ci_mask[i]) dev_SetVertexShaderConstantI(nullptr, i, sb->vs_ci + i * 4u, 1u);
    if (sb->vs_cb_mask[i]) dev_SetVertexShaderConstantB(nullptr, i, sb->vs_cb + i, 1u);
    if (sb->ps_ci_mask[i]) dev_SetPixelShaderConstantI(nullptr, i, sb->ps_ci + i * 4u, 1u);
    if (sb->ps_cb_mask[i]) dev_SetPixelShaderConstantB(nullptr, i, sb->ps_cb + i, 1u);
  }
  g_recording_sb = prev;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_CreateStateBlock(void*, u32 type, void** out) {
  if (!out || type < 1u || type > 3u) return D3DERR_INVALIDCALL_;
  auto* sb = new d9_state_block();
  sb_capture_block(sb, type);
  d9_obj* o = obj_alloc(g_sb9_vtbl, 0, 11);
  if (!o) { delete sb; return d9_named_notimpl("CreateStateBlock: object alloc failed"); }
  o->extra = sb;
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_BeginStateBlock(void*) {
  if (g_recording_sb) return D3DERR_INVALIDCALL_;
  g_recording_sb = new d9_state_block();
  g_recording_sb->type = 1u;
  memset(g_recording_sb->rs_mask, 0, sizeof(g_recording_sb->rs_mask));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_EndStateBlock(void*, void** out) {
  if (!g_recording_sb) return D3DERR_INVALIDCALL_;
  d9_state_block* sb = g_recording_sb;
  g_recording_sb = nullptr;
  if (!out) { delete sb; return D3DERR_INVALIDCALL_; }
  d9_obj* o = obj_alloc(g_sb9_vtbl, 0, 11);
  if (!o) { delete sb; return d9_named_notimpl("CreateStateBlock: object alloc failed"); }
  o->extra = sb;
  *out = o;
  return D3D_OK_;
}

// ---- frame lifecycle ----
// Pixel-format helpers (defined with the surface-copy code below): every CPU
// mirror write goes through the surface's real byte layout, never a raw
// 32-bit store into a 16/24/8-bit surface.
u32 d9_fmt_bpp(u32 fmt);
static void d9_store_px(u8* row, int x, u32 fmt, u32 color);
static u32 d9_load_px(const u8* row, int x, u32 fmt);
static void d9_fill_pixels(u8* bits, size_t len, u32 pitch, u32 fmt, int w,
                           int h, int rx, int ry, int rw, int rh, u32 color);
static bool d9_fill_surface_cpu(d9_obj* o, int rx, int ry, int rw, int rh,
                                u32 color);

int TRT_GUEST_ABI dev_BeginScene(void*) { return D3D_OK_; }
int TRT_GUEST_ABI dev_EndScene(void*) { return D3D_OK_; }
int TRT_GUEST_ABI dev_Clear(void*, u32 count, const void* rects, u32 flags,
                            u32 color, float z, u32 stencil) {
  // Keep the CPU mirror of the current target in step with the clear: a
  // legacy title that clears then reads back through GetRenderTargetData /
  // GetFrontBufferData / StretchRect sees the cleared colour, encoded in the
  // target's real pixel format (alpha included). Rect clears are left to the
  // backend: mirroring a partial clear with no rect parsing would invent
  // pixels.
  if ((flags & 1u /*D3DCLEAR_TARGET*/) && !count && !rects) {
    d9_obj* tgt = g_cur_rt[0] ? g_cur_rt[0] : g_backbuffer;
    if (tgt) d9_fill_surface_cpu(tgt, 0, 0, (int)tgt->w, (int)tgt->h, color);
  }
  if (g_hooks.clear) g_hooks.clear(flags, color, z, stencil, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_Present(void*, const void*, const void*, const void*,
                              void*) {
  if (g_hooks.present) g_hooks.present(g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetRenderTarget(void*, u32 index, void* rt) {
  if (index >= 4u) return D3DERR_INVALIDCALL_;
  g_cur_rt[index] = (d9_obj*)rt;
  if (g_hooks.set_render_target)
    g_hooks.set_render_target(index, rt ? ((d9_obj*)rt)->handle : 0u, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetRenderTarget(void*, u32 index, void** out) {
  if (!out || index >= 4u) return D3DERR_INVALIDCALL_;
  d9_obj* rt = g_cur_rt[index];
  if (!rt && index == 0u) rt = g_backbuffer;
  if (!rt) { *out = nullptr; return D3DERR_NOTFOUND_; }
  ++rt->refcount;
  *out = rt;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetDepthStencilSurface(void*, void* ds) {
  g_cur_ds = (d9_obj*)ds;
  if (g_hooks.set_depth_stencil)
    g_hooks.set_depth_stencil(ds ? ((d9_obj*)ds)->handle : 0u, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetDepthStencilSurface(void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  d9_obj* ds = g_cur_ds ? g_cur_ds : g_default_ds;
  if (!ds) { *out = nullptr; return D3DERR_NOTFOUND_; }
  ++ds->refcount;
  *out = ds;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_Reset(void*, void* pp) {
  char line[96];
  snprintf(line, sizeof(line), "d3d9: Reset -> D3D_OK (device-lost recovery)");
  trt_core_log(line);
  g_state_inited = false;
  init_default_state();
  if (pp) {
    u32* p = (u32*)pp;
    const u32 bw = p[0] ? p[0] : (g_hooks.width ? g_hooks.width : 1280u);
    const u32 bh = p[1] ? p[1] : (g_hooks.height ? g_hooks.height : 720u);
    g_vp = {0, 0, bw, bh, 0.f, 1.f};
    g_scissor[0] = 0; g_scissor[1] = 0; g_scissor[2] = (i32)bw; g_scissor[3] = (i32)bh;
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetBackBuffer(void*, u32, u32, u32, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  if (!g_backbuffer) {
    g_backbuffer = obj_alloc(g_surf9_vtbl, 0, 4);
    if (!g_backbuffer) return d9_named_notimpl("GetBackBuffer: backbuffer alloc failed");
  }
  ++g_backbuffer->refcount;
  *out = g_backbuffer;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_TestCooperativeLevel(void*) { return D3D_OK_; }
int TRT_GUEST_ABI dev_GetDirect3D(void* self, void** out) {
  // An Ex device answers with the Ex root: its vtable is a strict superset
  // of the plain one, so returning the plain root here would let the caller
  // invoke CreateDeviceEx past the end of a 17-slot vtable.
  d9_obj* root =
      (self == (void*)g_devex && g_d3d9ex_root) ? g_d3d9ex_root : g_d3d9_root;
  if (!out || !root) return D3DERR_INVALIDCALL_;
  ++root->refcount;
  *out = root;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetDeviceCaps(void* self, void* out) {
  (void)self;
  return d9_GetDeviceCaps(nullptr, 0, 0, out);
}
void TRT_GUEST_ABI dev_SetCursorPosition(void*, u32, u32, u32) {}
int TRT_GUEST_ABI dev_ShowCursor(void*, int b) { return b; }
int TRT_GUEST_ABI dev_SetCursorProperties(void*, u32, u32, void*) {
  return D3D_OK_;
}
u32 TRT_GUEST_ABI dev_GetAvailableTextureMem(void*) {
  // Governor-consistent: dedicated adapter budget minus ledger commit,
  // floored so titles do not refuse to start under pressure and capped
  // below 2GiB because era titles store the result in a signed int.
  const u64 dedicated = trt_adapter_dedicated_bytes();
  const u64 committed = trt_mem_budget_committed();
  u64 avail = dedicated > committed ? dedicated - committed : 0;
  if (avail < (128ULL << 20)) avail = 128ULL << 20;
  if (avail > 0x7F000000ULL) avail = 0x7F000000ULL;
  return (u32)avail;
}
int TRT_GUEST_ABI dev_EvictManagedResources(void*) {
  // Managed resources here are guest-owned objects (no separate managed
  // pool to discard), so the honest eviction is the governor's cache
  // evictors (mapped views, FMOD PCM, Vulkan shader cache): real bytes
  // freed, counted, and logged — not a silent no-op success.
  const u64 reclaimed = trt_mem_budget_pressure_evict_now(90);
  char line[128];
  snprintf(line, sizeof(line),
           "d3d9: EvictManagedResources reclaimed %llu KB via governor "
           "cache evictors",
           (unsigned long long)(reclaimed / 1024ULL));
  trt_core_log(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetDisplayMode(void*, u32 swapchain, void* out) {
  (void)swapchain;
  return d9_GetAdapterDisplayMode(nullptr, 0, out);
}

// ---- IDirect3DDevice9Ex (device slots 119-132) ----
// XNA 4.0's device-lost path calls ResetEx + CheckDeviceState; the rest is
// either a thin delegate onto the matching non-Ex method or an honest
// NOTIMPL for something the console backend cannot observe (residency,
// convolution kernels, rect composition).
int TRT_GUEST_ABI devex_SetConvolutionMonoKernel(void*, u32 w, u32 h, const float*,
                                                 const float*) {
  char line[160];
  snprintf(line, sizeof(line),
           "d3d9: SetConvolutionMonoKernel(%ux%u) -> D3DERR_NOTIMPL "
           "(no monochrome convolution filter)", w, h);
  trt_core_log(line);
  return D3DERR_NOTIMPL_;
}
int TRT_GUEST_ABI devex_ComposeRects(void*, void* src, void* dst, void* src_v,
                                     u32, void*, u32, i32, i32) {
  char line[160];
  snprintf(line, sizeof(line),
           "d3d9: ComposeRects(src=%p dst=%p vectors=%p) -> D3DERR_NOTIMPL "
           "(no GUI rect composition)",
           src, dst, src_v);
  trt_core_log(line);
  return D3DERR_NOTIMPL_;
}
int TRT_GUEST_ABI devex_PresentEx(void*, const void*, const void*, const void*,
                                  const void*, u32) {
  if (g_hooks.present) g_hooks.present(g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI devex_GetGPUThreadPriority(void*, i32* prio) {
  if (!prio) return D3DERR_INVALIDCALL_;
  *prio = g_gpu_thread_priority;  // last value accepted by SetGPUThreadPriority
  return D3D_OK_;
}
int TRT_GUEST_ABI devex_SetGPUThreadPriority(void*, i32 prio) {
  if (prio < -7 || prio > 7) return D3DERR_INVALIDCALL_;
  g_gpu_thread_priority = prio;
  return D3D_OK_;
}
int TRT_GUEST_ABI devex_WaitForVBlank(void*, u32 swapchain) {
  // No vsync-wait primitive on the console backend; Present already syncs
  // through the swapchain, so there is nothing to wait for.
  if (swapchain != 0u) return D3DERR_INVALIDCALL_;
  return D3D_OK_;
}
int TRT_GUEST_ABI devex_CheckResourceResidency(void*, void** resources,
                                               u32 count) {
  // D3D9Ex residency is a hint for the driver's eviction policy. Every
  // resource this bridge hands out is backed by guest CPU storage or a
  // host object that is never moved off the console's unified pool, so
  // nothing is ever evicted: all resources are resident/busy. Report
  // D3D_OK truthfully (and name the answer in the log).
  if (count && !resources) {
    return d9_named_invalidcall("CheckResourceResidency(null array)");
  }
  char line[160];
  snprintf(line, sizeof(line),
           "d3d9: CheckResourceResidency(%u resources) -> D3D_OK "
           "(all resident/busy: bridge owns every resource)",
           count);
  trt_core_log(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI devex_SetMaximumFrameLatency(void*, u32 max_latency) {
  if (max_latency > 16u) return D3DERR_INVALIDCALL_;  // DXGI/D3D9Ex limit
  g_frame_latency = max_latency ? max_latency : 3u;  // 0 restores the default
  return D3D_OK_;
}
int TRT_GUEST_ABI devex_CheckDeviceState(void*, void*) {
  return D3D_OK_;  // the device is never lost in this model (cf. slot 3)
}
int TRT_GUEST_ABI devex_CreateRenderTargetEx(void* self, u32 w, u32 h, u32 fmt,
                                             u32 multi, u32 msq, int lockable,
                                             void** out, void** shared,
                                             u32 usage) {
  (void)lockable; (void)shared; (void)usage;  // no shared handles on console
  return dev_CreateRenderTarget(self, w, h, fmt, multi, msq, 1 /*windowed*/,
                                out, nullptr);
}
int TRT_GUEST_ABI devex_CreateOffscreenPlainSurfaceEx(void* self, u32 w, u32 h,
                                                      u32 fmt, u32 pool,
                                                      void** out, void** shared,
                                                      u32 usage) {
  (void)shared; (void)usage;
  return dev_CreateOffscreenPlainSurface(self, w, h, fmt, pool, out, nullptr);
}
int TRT_GUEST_ABI devex_CreateDepthStencilSurfaceEx(void* self, u32 w, u32 h,
                                                    u32 fmt, u32 multi, u32 msq,
                                                    int discard, void** out,
                                                    void** shared, u32 usage) {
  (void)shared; (void)usage;
  return dev_CreateDepthStencilSurface(self, w, h, fmt, multi, msq, discard,
                                       1 /*zenable*/, out);
}
int TRT_GUEST_ABI devex_ResetEx(void* self, void* pp, void* fullscreen_mode) {
  (void)fullscreen_mode;  // always windowed here
  return dev_Reset(self, pp);
}
int TRT_GUEST_ABI devex_GetDisplayModeEx(void*, u32, void* mode_out,
                                         void* rot_out) {
  if (!mode_out) return D3DERR_INVALIDCALL_;
  fill_display_mode_ex(mode_out, 21u /*D3DFMT_X8R8G8B8*/);
  if (rot_out) *(u32*)rot_out = 0;  // D3DDISPLAYROTATION_IDENTITY
  return D3D_OK_;
}

// ---- draws ----
// Occlusion queries: the host hooks expose no sample counter, so the bridge
// estimates passed samples from the submitted geometry rasterized over the
// current viewport (each triangle covers roughly half its bounding box). The
// result is an upper bound on visible samples, never a fabricated constant.
u64 d9_estimate_samples(u32 prim, u32 count) {
  const u64 px = (u64)g_vp.w * (u64)g_vp.h;
  switch (prim) {
    case 4: case 5: case 6: return px ? (u64)count * px / 2u : (u64)count;
    default: return count;  // points / lines: ~1 sample each
  }
}
void d9_count_draw(u32 prim, u32 count) {
  if (count) g_samples_passed += d9_estimate_samples(prim, count);
}

int TRT_GUEST_ABI dev_DrawPrimitive(void*, u32 prim, u32 start_v, u32 count) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  d9_count_draw(prim, count);
  if (g_hooks.draw)
    g_hooks.draw(prim, g_stream_vb[0], 0, 0, start_v, count * 3 + 1, 0, count,
                 g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_DrawIndexedPrimitive(void*, u32 prim, i32 base_idx,
                                           u32 min_idx, u32 num_verts,
                                           u32 start_idx, u32 count) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  d9_count_draw(prim, count);
  if (g_hooks.draw)
    g_hooks.draw(prim, g_stream_vb[0], g_index_ib, (u32)base_idx, min_idx,
                 num_verts, start_idx, count, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_DrawPrimitiveUP(void*, u32 prim, u32 count,
                                      const void* verts, u32 stride) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  d9_count_draw(prim, count);
  if (g_hooks.draw_up && verts && stride) {
    g_hooks.draw_up(prim, verts, stride, trt_d3d9_prim_verts(prim, count),
                    nullptr, 0, 0, count, g_hooks.user);
  } else if (g_hooks.draw) {
    g_hooks.draw(prim, 0, 0, 0, 0, count * 3 + 1, 0, count, g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_DrawIndexedPrimitiveUP(void*, u32 prim, u32 min_idx,
                                             u32 num_verts, u32 count,
                                             const void* indices, u32 idx_fmt,
                                             const void* verts, u32 stride) {
  g_last_draw = (prim << 16) | (count & 0xFFFF);
  d9_count_draw(prim, count);
  if (g_hooks.draw_up && verts && stride) {
    const u32 icount = indices ? trt_d3d9_prim_verts(prim, count) : 0;
    g_hooks.draw_up(prim, verts, stride, min_idx + num_verts, indices,
                    idx_fmt == 102 ? 1u : 0u, icount, count, g_hooks.user);
  } else if (g_hooks.draw) {
    g_hooks.draw(prim, 0, 0, 0, min_idx, num_verts, 0, count, g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetStreamSource(void*, u32 stream, void* vb, u32 offset,
                                      u32 stride) {
  if (g_recording_sb) {
    if (stream < 8u) {
      g_recording_sb->stream_mask[stream] = 1u;
      g_recording_sb->stream_obj[stream] = (d9_obj*)vb;
      g_recording_sb->stream_off[stream] = offset;
      g_recording_sb->stream_stride[stream] = stride;
    }
    return D3D_OK_;
  }
  if (stream < 8u) {
    g_stream_vb_obj[stream] = (d9_obj*)vb;
    g_stream_vb[stream] = vb ? ((d9_obj*)vb)->handle : 0u;
    g_stream_offset[stream] = offset;
    g_stream_stride[stream] = stride;
  }
  if (g_hooks.set_stream_stride)
    g_hooks.set_stream_stride(stream, stride, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetStreamSource(void*, u32 stream, void** vb_out,
                                      u32* offset_out, u32* stride_out) {
  if (!vb_out || stream >= 8u) return D3DERR_INVALIDCALL_;
  *vb_out = g_stream_vb_obj[stream];
  if (*vb_out) ++((d9_obj*)*vb_out)->refcount;
  if (offset_out) *offset_out = g_stream_offset[stream];
  if (stride_out) *stride_out = g_stream_stride[stream];
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetIndices(void*, void* ib) {
  if (g_recording_sb) {
    g_recording_sb->has_ib = true;
    g_recording_sb->ib = (d9_obj*)ib;
    return D3D_OK_;
  }
  g_index_ib_obj = (d9_obj*)ib;
  g_index_ib = ib ? ((d9_obj*)ib)->handle : 0u;
  if (g_hooks.set_index_fmt && ib) {
    const u32 idx32 = (((d9_obj*)ib)->fmt == 102u) ? 1u : 0u;
    g_hooks.set_index_fmt(g_index_ib, idx32, g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetIndices(void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = g_index_ib_obj;
  if (g_index_ib_obj) ++g_index_ib_obj->refcount;
  return D3D_OK_;
}

// ---- surface copies & fills (slots 30, 31, 32, 34, 35) ----
// CPU-side view of a surface's pixels (offscreen plain surfaces keep their own
// buffer; texture levels / render targets use the owning gpu_obj cpu_copy;
// handle-less surfaces such as the backbuffer use a lazily allocated mirror).
struct d9_px_view {
  u8* bits = nullptr;
  u32 pitch = 0, w = 0, h = 0, fmt = 0, bpp = 4;
};
u32 d9_fmt_bpp(u32 fmt) {
  switch (fmt) {
    case 28: case 50: return 1;
    case 23: case 24: case 25: case 26: case 51: return 2;
    case 20: return 3;
    default: return 4;
  }
}
bool d9_fmt_compressed(u32 fmt) {
  return trt_texfmt_d3d9_block_bytes(fmt) != 0u;
}

// ---- pixel encode/decode: D3DCOLOR (0xAARRGGBB) <-> surface byte layout ----
// D3DFMT_A8R8G8B8 / X8R8G8B8 store BGRA in memory on little-endian (a raw
// u32 D3DCOLOR store matches only these), R8G8B8 is three bytes B,G,R,
// R5G6B5 / X1R5G5B5 / A1R5G5B5 / A4R4G4B4 are packed 16-bit words, and
// A8/L8/A8L8 are 1-2 bytes. A raw 32-bit store into a narrower surface
// overran the row and the buffer, and interpreting a 16-bit surface as
// A8R8G8B8 reads swapped/inverted channels (#14).
static u32 d9_pack_px(u32 fmt, u32 color) {
  const u32 a = (color >> 24) & 0xFFu, r = (color >> 16) & 0xFFu,
            g = (color >> 8) & 0xFFu, b = color & 0xFFu;
  const u32 l8 = (r * 77u + g * 150u + b * 29u) >> 8;
  switch (fmt) {
    case 23:  // R5G6B5
      return ((r * 31u + 127u) / 255u) << 11 |
             ((g * 63u + 127u) / 255u) << 5 | ((b * 31u + 127u) / 255u);
    case 24:  // X1R5G5B5 (alpha bit unused)
    case 25:  // A1R5G5B5
      return ((a ? 1u : 0u) << 15) | ((r * 31u + 127u) / 255u) << 10 |
             ((g * 31u + 127u) / 255u) << 5 | ((b * 31u + 127u) / 255u);
    case 26:  // A4R4G4B4
      return ((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4);
    case 28:  // A8
      return a;
    case 50:  // L8
      return l8;
    case 51:  // A8L8: luminance in the low byte, alpha in the high byte
      return (a << 8) | l8;
    case 20:  // R8G8B8: memory order B,G,R
      return (b & 0xFFu) | ((g & 0xFFu) << 8) | ((r & 0xFFu) << 16);
    default:  // A8R8G8B8 / X8R8G8B8 (and any other 32-bit format): verbatim
      return color;
  }
}
static u32 d9_unpack_px(u32 fmt, u32 px) {
  switch (fmt) {
    case 23: {
      const u32 r5 = (px >> 11) & 31u, g6 = (px >> 5) & 63u, b5 = px & 31u;
      return 0xFF000000u | ((r5 * 255u / 31u) << 16) |
             ((g6 * 255u / 63u) << 8) | (b5 * 255u / 31u);
    }
    case 24:
    case 25: {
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
    case 28:
      return (px & 0xFFu) << 24;
    case 50:
      return 0xFF000000u | ((px & 0xFFu) << 16) | ((px & 0xFFu) << 8) |
             (px & 0xFFu);
    case 51:
      return (((px >> 8) & 0xFFu) << 24) | ((px & 0xFFu) << 16) |
             ((px & 0xFFu) << 8) | (px & 0xFFu);
    case 20:
      return 0xFF000000u | ((px & 0xFFu) << 16) | (((px >> 8) & 0xFFu) << 8) |
             ((px >> 16) & 0xFFu);
    case 22:
      return px | 0xFF000000u;
    default:
      return px;
  }
}
static void d9_store_px(u8* row, int x, u32 fmt, u32 color) {
  const u32 bpp = d9_fmt_bpp(fmt);
  const u32 v = d9_pack_px(fmt, color);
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
static u32 d9_load_px(const u8* row, int x, u32 fmt) {
  const u32 bpp = d9_fmt_bpp(fmt);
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
  return d9_unpack_px(fmt, raw);
}
// Fill a rectangle of a CPU pixel store in the surface's own encoding.
static void d9_fill_pixels(u8* bits, size_t len, u32 pitch, u32 fmt, int w,
                           int h, int rx, int ry, int rw, int rh, u32 color) {
  if (!bits || !pitch) return;
  const u32 bpp = d9_fmt_bpp(fmt);
  if (bpp == 0 || bpp > 4u || d9_fmt_compressed(fmt)) return;
  if (rx < 0) { rw += rx; rx = 0; }
  if (ry < 0) { rh += ry; ry = 0; }
  for (int y = ry; y < ry + rh && y < h; ++y) {
    const size_t row_off = (size_t)y * pitch;
    if (row_off >= len) break;
    u8* row = bits + row_off;
    for (int x = rx; x < rx + rw && x < w; ++x) {
      if (row_off + (size_t)x * bpp + bpp > len) break;
      d9_store_px(row, x, fmt, color);
    }
  }
}

// CPU mirror for surfaces with no CPU storage of their own (the swapchain
// backbuffer wraps a host handle 0, so offline/clone readbacks need one).
static d9_surf_cpu* d9_mirror_of(d9_obj* o, bool create) {
  if (!o || o->kind != 4) return nullptr;
  d9_surf_cpu* m = (d9_surf_cpu*)o->mirror;
  if (m && (m->w != o->w || m->h != o->h || m->fmt != o->fmt)) {
    delete m;
    m = nullptr;
    o->mirror = nullptr;
  }
  if (!m && create && o->w && o->h && !d9_fmt_compressed(o->fmt)) {
    m = new d9_surf_cpu();
    m->w = o->w; m->h = o->h; m->depth = 1; m->fmt = o->fmt;
    m->pitch = (u32)trt_d3d9_row_pitch(o->w, o->fmt);
    const size_t need = (size_t)m->pitch * (size_t)o->h;
    if (need > (64u << 20)) { delete m; return nullptr; }
    m->pixels.assign(need, 0);
    o->mirror = m;
  }
  return m;
}
// Fill one rectangle of a surface's CPU storage (offscreen pixels, gpu_obj
// cpu_copy, or the handle-less mirror). Returns true when something was
// written. Format-aware: see d9_pack_px.
static bool d9_fill_surface_cpu(d9_obj* o, int rx, int ry, int rw, int rh,
                                u32 color) {
  if (!o || o->kind != 4 || d9_fmt_compressed(o->fmt)) return false;
  if (rw <= 0 || rh <= 0) return false;
  if (o->extra) {
    auto* c = (d9_surf_cpu*)o->extra;
    if (c->pixels.empty()) return false;
    d9_fill_pixels(c->pixels.data(), c->pixels.size(), c->pitch, o->fmt,
                   (int)c->w, (int)c->h, rx, ry, rw, rh, color);
    return true;
  }
  if (o->sub_level == 0u && o->sub_face == 0u) {
    if (gpu_obj* g = gpu_at(o->handle)) {
      if (g->w && g->h && !d9_fmt_compressed(o->fmt)) {
        const u32 pitch = (u32)trt_d3d9_row_pitch(g->w, o->fmt);
        const size_t need = (size_t)pitch * (size_t)g->h;
        if (need <= (64u << 20)) {
          if (g->cpu_copy.size() < need) g->cpu_copy.resize(need, 0);
          d9_fill_pixels(g->cpu_copy.data(), g->cpu_copy.size(), pitch, o->fmt,
                         (int)g->w, (int)g->h, rx, ry, rw, rh, color);
          return true;
        }
      }
    }
  }
  // Handle-less surfaces (the swapchain backbuffer): mirror in a CPU store so
  // Clear/ColorFill are readable by GetFrontBufferData/GetRenderTargetData.
  if (o->handle == 0u && o->parent_tex == nullptr) {
    if (d9_surf_cpu* m = d9_mirror_of(o, true)) {
      d9_fill_pixels(m->pixels.data(), m->pixels.size(), m->pitch, o->fmt,
                     (int)m->w, (int)m->h, rx, ry, rw, rh, color);
      return true;
    }
  }
  return false;
}

void copy_cpu_surface_data(d9_obj* dst, d9_obj* src) {
  if (!dst || !src) return;
  const gpu_obj* sg = gpu_at(src->handle);
  gpu_obj* dg = gpu_at(dst->handle);
  if (sg && dg && !sg->cpu_copy.empty()) {
    dg->cpu_copy = sg->cpu_copy;
    return;
  }
  const d9_surf_cpu* sc = nullptr;
  if (src->extra && (src->kind == 4 || src->kind == 9)) {
    sc = (const d9_surf_cpu*)src->extra;
  } else if (src->mirror) {
    sc = (const d9_surf_cpu*)src->mirror;
  }
  if (sc && !sc->pixels.empty()) {
    if (dg) {
      dg->cpu_copy = sc->pixels;
    } else if (dst->extra && (dst->kind == 4 || dst->kind == 9)) {
      ((d9_surf_cpu*)dst->extra)->pixels = sc->pixels;
    }
    return;
  }
  if (sg && !sg->cpu_copy.empty() && dst->extra && dst->kind == 4) {
    ((d9_surf_cpu*)dst->extra)->pixels = sg->cpu_copy;
  }
}

bool d9_get_px_view(d9_obj* o, d9_px_view* v) {
  if (!o) return false;
  v->w = o->w; v->h = o->h; v->fmt = o->fmt;
  v->bpp = d9_fmt_bpp(o->fmt);
  if (o->extra && o->kind == 4) {
    auto* c = (d9_surf_cpu*)o->extra;
    if (c->pixels.empty()) return false;
    v->bits = c->pixels.data();
    v->pitch = c->pitch;
    return true;
  }
  // A texture-level surface mirrors only level 0 (and face 0) in the
  // parent's cpu_copy; a plain texture object (kind 1) is always level 0 even
  // though its sub_level field holds the level COUNT.
  if (o->kind == 4 && o->parent_tex &&
      (o->sub_level != 0u || o->sub_face != 0u))
    return false;
  if (o->kind == 4 || o->kind == 1) {
    gpu_obj* g = gpu_at(o->handle);
    if (g && !g->cpu_copy.empty()) {
      // only level 0 is mirrored in cpu_copy
      v->w = g->w; v->h = g->h;
      v->pitch = (u32)trt_d3d9_row_pitch(g->w, o->fmt);
      v->bits = g->cpu_copy.data();
      return (size_t)v->pitch * v->h <= g->cpu_copy.size();
    }
    if (o->kind == 4) {
      if (d9_surf_cpu* m = d9_mirror_of(o, false)) {
        if (!m->pixels.empty()) {
          v->bits = m->pixels.data();
          v->pitch = m->pitch;
          v->w = m->w; v->h = m->h;
          return true;
        }
      }
    }
  }
  return false;
}
// Copies a rectangle; when both views exist and are uncompressed. Matching
// formats take a raw row copy; different (uncompressed) formats are converted
// through D3DCOLOR so byte order / channel layout / alpha are never ignored.
void d9_copy_rect_cpu(d9_obj* dst, int dx, int dy, d9_obj* src, int sx, int sy,
                      int w, int h) {
  d9_px_view s, d;
  if (!d9_get_px_view(src, &s) || !d9_get_px_view(dst, &d)) return;
  if (d9_fmt_compressed(s.fmt) || d9_fmt_compressed(d.fmt)) return;
  if (w <= 0 || h <= 0) return;
  if (sx < 0 || sy < 0 || dx < 0 || dy < 0) return;
  if ((u32)(sx + w) > s.w || (u32)(sy + h) > s.h) return;
  if ((u32)(dx + w) > d.w || (u32)(dy + h) > d.h) return;
  if (s.fmt == d.fmt) {
    const size_t row = (size_t)w * s.bpp;
    std::vector<u8> tmp(row * (size_t)h);
    for (int y = 0; y < h; ++y)
      memcpy(tmp.data() + (size_t)y * row,
             s.bits + (size_t)(sy + y) * s.pitch + (size_t)sx * s.bpp, row);
    for (int y = 0; y < h; ++y)
      memcpy(d.bits + (size_t)(dy + y) * d.pitch + (size_t)dx * d.bpp,
             tmp.data() + (size_t)y * row, row);
    return;
  }
  for (int y = 0; y < h; ++y) {
    const u8* srow = s.bits + (size_t)(sy + y) * s.pitch;
    u8* drow = d.bits + (size_t)(dy + y) * d.pitch;
    for (int x = 0; x < w; ++x) {
      const u32 c = d9_load_px(srow, sx + x, s.fmt);
      d9_store_px(drow, dx + x, d.fmt, c);
    }
  }
}
// Nearest/linear resample between CPU views (32-bit formats only for linear;
// other formats fall back to nearest).
void d9_stretch_cpu(d9_obj* dst, int dx, int dy, int dw, int dh, d9_obj* src,
                    int sx, int sy, int sw, int sh, u32 filter) {
  d9_px_view s, d;
  if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
  if (!d9_get_px_view(src, &s) || !d9_get_px_view(dst, &d)) return;
  if (d9_fmt_compressed(s.fmt) || s.bpp != d.bpp || s.bpp != 4u) return;
  if (sx < 0 || sy < 0 || dx < 0 || dy < 0) return;
  if ((u32)(sx + sw) > s.w || (u32)(sy + sh) > s.h) return;
  if ((u32)(dx + dw) > d.w || (u32)(dy + dh) > d.h) return;
  std::vector<u8> tmp((size_t)dw * (size_t)dh * 4u);
  const bool linear = filter == 2u;
  for (int y = 0; y < dh; ++y) {
    for (int x = 0; x < dw; ++x) {
      u8* o = tmp.data() + ((size_t)y * (size_t)dw + (size_t)x) * 4u;
      if (!linear) {
        const int px = sx + (int)(((long long)x * 2 + 1) * sw / (dw * 2));
        const int py = sy + (int)(((long long)y * 2 + 1) * sh / (dh * 2));
        memcpy(o, s.bits + (size_t)py * s.pitch + (size_t)px * 4u, 4u);
      } else {
        double fx = ((double)x + 0.5) * sw / dw - 0.5;
        double fy = ((double)y + 0.5) * sh / dh - 0.5;
        int x0 = (int)(fx < 0 ? fx - 1 : fx);
        int y0 = (int)(fy < 0 ? fy - 1 : fy);
        const double ax = fx - x0, ay = fy - y0;
        auto clampi = [](int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); };
        const int xa = clampi(sx + x0, sx, sx + sw - 1), xb = clampi(sx + x0 + 1, sx, sx + sw - 1);
        const int ya = clampi(sy + y0, sy, sy + sh - 1), yb = clampi(sy + y0 + 1, sy, sy + sh - 1);
        for (int c = 0; c < 4; ++c) {
          const double p00 = s.bits[(size_t)ya * s.pitch + (size_t)xa * 4u + (size_t)c];
          const double p10 = s.bits[(size_t)ya * s.pitch + (size_t)xb * 4u + (size_t)c];
          const double p01 = s.bits[(size_t)yb * s.pitch + (size_t)xa * 4u + (size_t)c];
          const double p11 = s.bits[(size_t)yb * s.pitch + (size_t)xb * 4u + (size_t)c];
          const double top = p00 + (p10 - p00) * ax;
          const double bot = p01 + (p11 - p01) * ax;
          o[c] = (u8)(top + (bot - top) * ay + 0.5);
        }
      }
    }
  }
  for (int y = 0; y < dh; ++y)
    memcpy(d.bits + (size_t)(dy + y) * d.pitch + (size_t)dx * 4u,
           tmp.data() + (size_t)y * (size_t)dw * 4u, (size_t)dw * 4u);
}
bool d9_rect_valid(const i32* r, const d9_obj* o) {
  if (!r) return true;
  if (r[0] < 0 || r[1] < 0 || r[2] <= r[0] || r[3] <= r[1]) return false;
  if (o->w && (u32)r[2] > o->w) return false;
  if (o->h && (u32)r[3] > o->h) return false;
  return true;
}
bool d9_is_surface_like(const d9_obj* o) {
  return o && (o->kind == 4u || o->kind == 1u);
}

int TRT_GUEST_ABI dev_UpdateSurface(void*, void* src_v, const void* srect_v,
                                    void* dst_v, const void* dpt_v) {
  if (!src_v || !dst_v) return D3DERR_INVALIDCALL_;
  d9_obj* src = (d9_obj*)src_v;
  d9_obj* dst = (d9_obj*)dst_v;
  if (!d9_is_surface_like(src) || !d9_is_surface_like(dst)) return D3DERR_INVALIDCALL_;
  if (src->fmt && dst->fmt && src->fmt != dst->fmt) return D3DERR_INVALIDCALL_;
  const i32* sr0 = (const i32*)srect_v;
  const i32* dp0 = (const i32*)dpt_v;
  if (!d9_rect_valid(sr0, src)) return D3DERR_INVALIDCALL_;
  {
    const int sw = sr0 ? sr0[2] - sr0[0] : (int)src->w;
    const int sh = sr0 ? sr0[3] - sr0[1] : (int)src->h;
    const int dx = dp0 ? dp0[0] : 0;
    const int dy = dp0 ? dp0[1] : 0;
    if (dx < 0 || dy < 0) return D3DERR_INVALIDCALL_;
    if (dst->w && (u32)(dx + sw) > dst->w) return D3DERR_INVALIDCALL_;
    if (dst->h && (u32)(dy + sh) > dst->h) return D3DERR_INVALIDCALL_;
    if (sr0 || dp0)
      d9_copy_rect_cpu(dst, dx, dy, src, sr0 ? sr0[0] : 0, sr0 ? sr0[1] : 0, sw, sh);
    else
      copy_cpu_surface_data(dst, src);
  }
  if (g_hooks.copy_rect) {
    const i32* sr = (const i32*)srect_v;
    const i32* dp = (const i32*)dpt_v;
    const int sx = sr ? sr[0] : 0;
    const int sy = sr ? sr[1] : 0;
    const int sw = sr ? (sr[2] - sr[0]) : (int)src->w;
    const int sh = sr ? (sr[3] - sr[1]) : (int)src->h;
    const int dx = dp ? dp[0] : 0;
    const int dy = dp ? dp[1] : 0;
    g_hooks.copy_rect(dst->handle, dst->sub_level, dx, dy, src->handle,
                      src->sub_level, sx, sy, sw, sh, g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_UpdateTexture(void*, void* src_v, void* dst_v) {
  if (!src_v || !dst_v) return D3DERR_INVALIDCALL_;
  d9_obj* src = (d9_obj*)src_v;
  d9_obj* dst = (d9_obj*)dst_v;
  copy_cpu_surface_data(dst, src);
  if (g_hooks.copy_rect) {
    g_hooks.copy_rect(dst->handle, 0, 0, 0, src->handle, 0, 0, 0,
                      (int)src->w, (int)src->h, g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetRenderTargetData(void*, void* src_v, void* dst_v) {
  if (!src_v || !dst_v) return D3DERR_INVALIDCALL_;
  d9_obj* src = (d9_obj*)src_v;
  d9_obj* dst = (d9_obj*)dst_v;
  if (src == dst) return d9_named_invalidcall("GetRenderTargetData: src == dst");
  if (src->kind != 4u || dst->kind != 4u)
    return d9_named_invalidcall("GetRenderTargetData: non-surface argument");
  if (src->w && dst->w && (src->w != dst->w || src->h != dst->h))
    return d9_named_invalidcall("GetRenderTargetData: size mismatch");
  const bool convert = src->fmt && dst->fmt && src->fmt != dst->fmt;
  if (convert) {
    // D3D9 lets the readback convert between colour formats the device
    // reports (CheckDeviceFormatConversion: A8R8G8B8<->X8R8G8B8, R5G6B5...).
    // Compressed and depth blocks are not colour conversions: refuse named.
    if (d9_fmt_compressed(src->fmt) || d9_fmt_compressed(dst->fmt) ||
        d9_is_depth_format(src->fmt) || d9_is_depth_format(dst->fmt))
      return d9_named_invalidcall(
          "GetRenderTargetData: unsupported format conversion");
    char line[160];
    snprintf(line, sizeof(line),
             "d3d9: GetRenderTargetData fmt %u -> %u (pixel convert)", src->fmt,
             dst->fmt);
    trt_core_log(line);
  }
  if (convert) {
    d9_copy_rect_cpu(dst, 0, 0, src, 0, 0, (int)src->w, (int)src->h);
  } else {
    copy_cpu_surface_data(dst, src);
  }
  if (g_hooks.copy_rect) {
    g_hooks.copy_rect(dst->handle, dst->sub_level, 0, 0, src->handle,
                      src->sub_level, 0, 0, (int)src->w, (int)src->h,
                      g_hooks.user);
  }
  return D3D_OK_;
}
// GetFrontBufferData(swapchain, pDestSurface): copy-through of the swapchain
// backbuffer into a caller surface. On the host the copy is handed to the
// D3D11 backend's copy_rect hook (source handle 0 = the swapchain backbuffer);
// the CPU mirror path keeps the offline readback honest after Clear/ColorFill.
int TRT_GUEST_ABI dev_GetFrontBufferData(void*, u32 swapchain, void* dst_v) {
  if (!dst_v)
    return d9_named_invalidcall("GetFrontBufferData: null destination");
  if (swapchain != 0u)
    return d9_named_invalidcall("GetFrontBufferData: swapchain != 0");
  d9_obj* dst = (d9_obj*)dst_v;
  if (dst->kind != 4u)
    return d9_named_invalidcall("GetFrontBufferData: destination not a surface");
  d9_obj* src = g_backbuffer;
  if (!src) return d9_named_invalidcall("GetFrontBufferData: no backbuffer");
  const int sw = (int)src->w, sh = (int)src->h;
  const int dw = (int)dst->w, dh = (int)dst->h;
  if (dst->extra && sw > 0 && sh > 0 && dw > 0 && dh > 0) {
    if (sw == dw && sh == dh)
      d9_copy_rect_cpu(dst, 0, 0, src, 0, 0, sw, sh);
    else
      d9_stretch_cpu(dst, 0, 0, dw, dh, src, 0, 0, sw, sh, 1u /*POINT*/);
  }
  if (g_hooks.copy_rect) {
    g_hooks.copy_rect(dst->handle, dst->sub_level, 0, 0, src->handle,
                      src->sub_level, 0, 0, sw, sh, g_hooks.user);
  }
  char line[160];
  snprintf(line, sizeof(line),
           "d3d9: GetFrontBufferData -> D3D_OK (copy-through %dx%d -> %dx%d)",
           sw, sh, dw, dh);
  trt_core_log(line);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_StretchRect(void*, void* src_v, const void* srect_v,
                                  void* dst_v, const void* drect_v, u32 filter) {
  if (!src_v || !dst_v) return D3DERR_INVALIDCALL_;
  if (filter != 0u && filter != 1u && filter != 2u) return D3DERR_INVALIDCALL_;
  d9_obj* src = (d9_obj*)src_v;
  d9_obj* dst = (d9_obj*)dst_v;
  if (src->kind != 4u || dst->kind != 4u) return D3DERR_INVALIDCALL_;
  const i32* sr1 = (const i32*)srect_v;
  const i32* dr1 = (const i32*)drect_v;
  if (!d9_rect_valid(sr1, src) || !d9_rect_valid(dr1, dst)) return D3DERR_INVALIDCALL_;
  {
    const int sw = sr1 ? sr1[2] - sr1[0] : (int)src->w;
    const int sh = sr1 ? sr1[3] - sr1[1] : (int)src->h;
    const int dw = dr1 ? dr1[2] - dr1[0] : (int)dst->w;
    const int dh = dr1 ? dr1[3] - dr1[1] : (int)dst->h;
    if (sw == dw && sh == dh) {
      if (sr1 || dr1)
        d9_copy_rect_cpu(dst, dr1 ? dr1[0] : 0, dr1 ? dr1[1] : 0, src,
                         sr1 ? sr1[0] : 0, sr1 ? sr1[1] : 0, sw, sh);
      else
        copy_cpu_surface_data(dst, src);
    } else {
      d9_stretch_cpu(dst, dr1 ? dr1[0] : 0, dr1 ? dr1[1] : 0, dw, dh, src,
                     sr1 ? sr1[0] : 0, sr1 ? sr1[1] : 0, sw, sh, filter);
    }
  }
  if (g_hooks.copy_rect) {
    const i32* sr = (const i32*)srect_v;
    const i32* dr = (const i32*)drect_v;
    g_hooks.copy_rect(dst->handle, dst->sub_level, dr ? dr[0] : 0,
                      dr ? dr[1] : 0, src->handle, src->sub_level,
                      sr ? sr[0] : 0, sr ? sr[1] : 0,
                      sr ? (sr[2] - sr[0]) : (int)src->w,
                      sr ? (sr[3] - sr[1]) : (int)src->h, g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_ColorFill(void*, void* surf_v, const void* rect_v,
                                u32 color) {
  if (!surf_v) return D3DERR_INVALIDCALL_;
  d9_obj* s = (d9_obj*)surf_v;
  const i32* r = (const i32*)rect_v;
  const int rx = r ? r[0] : 0;
  const int ry = r ? r[1] : 0;
  const int rw = r ? (r[2] - r[0]) : (int)s->w;
  const int rh = r ? (r[3] - r[1]) : (int)s->h;
  // CPU mirror write, encoded in the surface's real pixel format: offscreen
  // plain surfaces own pixels, render targets keep gpu_obj::cpu_copy, and the
  // handle-less backbuffer gets a mirror. Writing a raw D3DCOLOR into 16/24/8
  // bit formats overran rows (and inverted channels); see d9_pack_px.
  if (s->kind == 4) d9_fill_surface_cpu(s, rx, ry, rw, rh, color);
  if (g_hooks.fill_rect) {
    g_hooks.fill_rect(s->handle, s->sub_level, rx, ry, rw, rh, color,
                      g_hooks.user);
  }
  return D3D_OK_;
}

// ---- locks. With a host backend bound the backend owns the memory; the
// hook returns the pointer. Offline, a shared scratch buffer serves so the
// guest can write and read back. ----
int TRT_GUEST_ABI buf_Lock(void* self, u32 offset, u32 bytes, void** data,
                           u32) {
  if (!data) return D3DERR_INVALIDCALL_;
  if (g_hooks.lock) {
    *data = g_hooks.lock(((d9_obj*)self)->handle, 0, offset, bytes, g_hooks.user);
    if (*data) return D3D_OK_;
  }
  if (offset >= sizeof(g_scratch)) return D3DERR_INVALIDCALL_;
  if (bytes == 0 || offset + bytes > sizeof(g_scratch))
    bytes = (u32)sizeof(g_scratch) - offset;
  *data = g_scratch + offset;
  return D3D_OK_;
}
int TRT_GUEST_ABI buf_Unlock(void* self) {
  if (g_hooks.unlock) g_hooks.unlock(((d9_obj*)self)->handle, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI tex_LockRect(void* self, u32 level, void* lr, const void*,
                               u32) {
  if (!lr) return D3DERR_INVALIDCALL_;
  // D3DLOCKED_RECT { INT Pitch; void* pBits; } — x64: pBits at +8
  d9_obj* o = (d9_obj*)self;
  i32* p = (i32*)lr;
  const u32 mw = (o->w && level < 32) ? ((o->w >> level) ? (o->w >> level) : 1u) : 0u;
  const u32 mh = (o->h && level < 32) ? ((o->h >> level) ? (o->h >> level) : 1u) : 1u;
  const i32 pitch = trt_d3d9_row_pitch(mw, o->fmt);
  void* bits = nullptr;
  if (g_hooks.lock) {
    bits = g_hooks.lock(o->handle, level, 0, 0, g_hooks.user);
  }
  if (!bits) {
    if (gpu_obj* g = gpu_at(o->handle)) {
      const size_t need = (size_t)(pitch > 0 ? pitch : 4096) * mh;
      if (need > 0 && need <= (64u << 20)) {
        if (g->cpu_copy.size() < need) g->cpu_copy.resize(need, 0);
        g->lock_level = level;
        bits = g->cpu_copy.data();
      }
    }
    if (!bits) bits = g_scratch;
  }
  p[0] = pitch;
  *(void**)(p + 2) = bits;
  return D3D_OK_;
}
int TRT_GUEST_ABI tex_UnlockRect(void* self, u32 level) {
  d9_obj* o = (d9_obj*)self;
  if (g_hooks.unlock) g_hooks.unlock(o->handle, g_hooks.user);
  if (g_hooks.unlock_sub) {
    if (const gpu_obj* g = gpu_at(o->handle)) {
      const u32 mw = (o->w && level < 32) ? ((o->w >> level) ? (o->w >> level) : 1u) : 0u;
      const i32 pitch = trt_d3d9_row_pitch(mw, o->fmt);
      if (!g->cpu_copy.empty()) {
        g_hooks.unlock_sub(o->handle, o->sub_face, level, (u32)pitch, 0u,
                           g->cpu_copy.data(), (u32)g->cpu_copy.size(),
                           g_hooks.user);
      }
    }
  }
  return D3D_OK_;
}

// ---- texture/resource shared slots ----
int TRT_GUEST_ABI res_GetDevice(void*, void** out) {
  // Prefer the Ex device when one exists: its vtable is a superset of the
  // plain device's, so plain callers still work while Ex callers (XNA calls
  // GetDevice on its textures, then ResetEx on the result) don't overrun a
  // 119-slot vtable.
  d9_obj* dev = g_devex ? g_devex : g_dev;
  if (!out || !dev) return D3DERR_INVALIDCALL_;
  ++dev->refcount;
  *out = dev;
  return D3D_OK_;
}
int TRT_GUEST_ABI res_SetPrivateData(void* self, const void* guid,
                                     const void* data, u32 size, u32 flags) {
  if (!guid || (!data && size))
    return d9_named_invalidcall("SetPrivateData: bad argument");
  d9_obj* o = (d9_obj*)self;
  if ((flags & 1u /*D3DSPD_IUNKNOWN*/) && !data)
    return d9_named_invalidcall("SetPrivateData: D3DSPD_IUNKNOWN with null data");
  d9_priv* p = nullptr;
  for (d9_priv* it = o->priv; it; it = it->next) {
    if (memcmp(it->guid, guid, 16) == 0) { p = it; break; }
  }
  if (!p) {
    p = (d9_priv*)calloc(1, sizeof(d9_priv));
    if (!p) return d9_named_notimpl("SetPrivateData: alloc failed");
    memcpy(p->guid, guid, 16);
    p->next = o->priv;
    o->priv = p;
  }
  free(p->data);
  p->data = nullptr;
  p->size = size;
  p->flags = flags;
  if (flags & 1u) {
    // D3DSPD_IUNKNOWN: data is an IUnknown pointer; hold a reference.
    void* unk = nullptr;
    memcpy(&unk, data, sizeof(void*));
    p->data = (u8*)malloc(sizeof(void*));
    if (!p->data) return d9_named_notimpl("SetPrivateData: alloc failed");
    memcpy(p->data, &unk, sizeof(void*));
    p->size = sizeof(void*);
    if (unk) {
      typedef u32(TRT_GUEST_ABI * ar_fn)(void*);
      ((ar_fn)(*(void***)unk)[1])(unk);
    }
  } else if (size) {
    p->data = (u8*)malloc(size);
    if (!p->data) return d9_named_notimpl("SetPrivateData: alloc failed");
    memcpy(p->data, data, size);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI res_GetPrivateData(void* self, const void* guid, void* data,
                                     u32* size) {
  if (!guid || !size) return D3DERR_INVALIDCALL_;
  d9_obj* o = (d9_obj*)self;
  d9_priv* p = nullptr;
  for (d9_priv* it = o->priv; it; it = it->next) {
    if (memcmp(it->guid, guid, 16) == 0) { p = it; break; }
  }
  if (!p) {
    char line[160];
    snprintf(line, sizeof(line),
             "d3d9: GetPrivateData -> D3DERR_NOTFOUND (no entry for guid)");
    trt_core_log(line);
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
int TRT_GUEST_ABI res_FreePrivateData(void* self, const void* guid) {
  if (!guid) return D3DERR_INVALIDCALL_;
  d9_obj* o = (d9_obj*)self;
  d9_priv** link = &o->priv;
  while (*link) {
    d9_priv* p = *link;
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
           "d3d9: FreePrivateData -> D3DERR_NOTFOUND (no entry for guid)");
  trt_core_log(line);
  return D3DERR_NOTFOUND_;
}
u32 TRT_GUEST_ABI res_SetPriority(void* self, u32 p) {
  // D3D9 spec: returns the PREVIOUS priority; default 0. MSDN scopes the
  // value to managed resources (Set/Get report 0 on non-managed; D3D9Ex
  // flips that to D3DPOOL_DEFAULT), but this bridge does not model pools at
  // all -- every creation path takes `(void)pool` -- so the per-object
  // store is uniform and we return exactly what we stored.
  d9_obj* o = (d9_obj*)self;
  if (!o) return 0;
  const u32 prev = o->priority;
  o->priority = p;
  return prev;
}
u32 TRT_GUEST_ABI res_GetPriority(void* self) {
  d9_obj* o = (d9_obj*)self;
  return o ? o->priority : 0;
}
void TRT_GUEST_ABI res_PreLoad(void*) {}
u32 TRT_GUEST_ABI res_GetType(void* self) {
  // D3DRESOURCETYPE (d3d9types.h): SURFACE=1, TEXTURE=3, VERTEXBUFFER=6,
  // INDEXBUFFER=7, VOLUMETEXTURE=4, CUBETEXTURE=5, VOLUME=2
  const d9_obj* o = (d9_obj*)self;
  switch (o->kind) {
    case 1: return 3;  // D3DRTYPE_TEXTURE
    case 2: return 6;  // D3DRTYPE_VERTEXBUFFER
    case 3: return 7;  // D3DRTYPE_INDEXBUFFER
    case 4: return 1;  // D3DRTYPE_SURFACE
    case 8: return 5;  // D3DRTYPE_CUBETEXTURE
    case 9: return 4;  // D3DRTYPE_VOLUMETEXTURE
    case 10: return 2; // D3DRTYPE_VOLUME
    default: return 3;
  }
}
u32 TRT_GUEST_ABI tex_GetLevelCount(void* self);  // defined just below
u32 TRT_GUEST_ABI tex_SetLOD(void* self, u32 lod) {
  d9_obj* o = (d9_obj*)self;
  const u32 prev = o->lod;
  // D3D9 scopes SetLOD to managed textures (MSDN; Wine's
  // wined3d_texture_set_lod returns early for other pools, and the D3D8
  // bridge gates the same way): on a non-managed texture this is a no-op
  // that still reports the previous LOD.
  if (o->pool == 1u) {  // D3DPOOL_MANAGED
    const u32 lv_cnt = tex_GetLevelCount(self);
    const u32 max_lod = lv_cnt ? (lv_cnt - 1u) : 0u;
    o->lod = lod > max_lod ? max_lod : lod;
  }
  return prev;
}
u32 TRT_GUEST_ABI tex_GetLOD(void* self) { return ((d9_obj*)self)->lod; }
u32 TRT_GUEST_ABI tex_GetLevelCount(void* self) {
  d9_obj* o = (d9_obj*)self;
  const gpu_obj* g = gpu_at(o->handle);
  return g ? g->levels : (o->sub_level ? o->sub_level : 1u);
}
u32 TRT_GUEST_ABI tex_SetAutoGenFilterType(void* self, u32 t) {
  // d3d9.h declares this STDMETHOD(SetAutoGenFilterType): an HRESULT, so
  // success is D3D_OK (0) and failure D3DERR_INVALIDCALL -- it does NOT
  // return the previous filter type (that is SetLOD). MSDN/Wine reject
  // D3DTEXF_NONE explicitly, and values outside the d3d9types.h enum
  // (NONE..CONVOLUTIONMONO = 0..8) are not filter types at all.
  d9_obj* o = (d9_obj*)self;
  if (!o) return (u32)D3DERR_INVALIDCALL_;
  if (t == 0u || t > 8u) return (u32)D3DERR_INVALIDCALL_;
  o->autogen_filter = t;
  return (u32)D3D_OK_;
}
u32 TRT_GUEST_ABI tex_GetAutoGenFilterType(void* self) {
  d9_obj* o = (d9_obj*)self;
  return o ? o->autogen_filter : D3DTEXF_LINEAR_;
}
void TRT_GUEST_ABI tex_GenerateMipSubLevels(void*) {
  // Audit (d3d9-misc): no observable work to do. Per D3D9 the call only
  // matters for textures created with D3DUSAGE_AUTOGENMIPMAP, and this
  // bridge models no autogen usage (no AUTOGEN handling anywhere in this
  // file). The texture model also stores no mip-chain pixels to regenerate:
  // the only CPU mirror is gpu_obj::cpu_copy and the lock paths mirror
  // level 0 only. An honest no-op beats faking work the backend cannot do.
}
int TRT_GUEST_ABI tex_GetLevelDesc(void* self, u32 level, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  d9_obj* o = (d9_obj*)self;
  const u32 lv_cnt = tex_GetLevelCount(self);
  if (level >= lv_cnt) return D3DERR_INVALIDCALL_;
  const gpu_obj* g = gpu_at(o->handle);
  u32 mw = (o->w >> level) ? (o->w >> level) : 1u;
  u32 mh = (o->h >> level) ? (o->h >> level) : 1u;
  if (!o->w) mw = 0;
  if (!o->h) mh = 0;
  u32* d = (u32*)desc;
  d[0] = o->fmt;
  d[1] = 1;  // D3DRTYPE_SURFACE
  d[2] = g ? g->usage : 0u;
  d[3] = 0;  // D3DPOOL_DEFAULT
  d[4] = 0;  // MultiSampleType
  d[5] = 0;  // MultiSampleQuality
  d[6] = mw;
  d[7] = mh;
  return D3D_OK_;
}
int TRT_GUEST_ABI tex_GetSurfaceLevel(void* self, u32 level, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  d9_obj* parent = (d9_obj*)self;
  const u32 lv_cnt = tex_GetLevelCount(self);
  if (level >= lv_cnt) { *out = nullptr; return D3DERR_INVALIDCALL_; }
  u32 mw = (parent->w >> level) ? (parent->w >> level) : 1u;
  u32 mh = (parent->h >> level) ? (parent->h >> level) : 1u;
  if (!parent->w) mw = 0;
  if (!parent->h) mh = 0;
  d9_obj* sub = obj_alloc(g_surf9_vtbl, parent->handle, 4, mw, mh, parent->fmt);
  if (!sub) return d9_named_notimpl("GetSurfaceLevel: sub-surface alloc failed");
  ++parent->refcount;
  sub->parent_tex = parent;
  sub->sub_level = level;
  *out = sub;
  return D3D_OK_;
}
int TRT_GUEST_ABI tex_AddDirtyRect(void*, const void*) { return D3D_OK_; }

// Cube texture methods
int TRT_GUEST_ABI cube_GetCubeMapSurface(void* self, u32 face, u32 level,
                                         void** out) {
  if (!out || face >= 6u)
    return d9_named_invalidcall("GetCubeMapSurface: bad face/output");
  d9_obj* parent = (d9_obj*)self;
  const u32 lv_cnt = tex_GetLevelCount(self);
  if (level >= lv_cnt) {
    *out = nullptr;
    return d9_named_invalidcall("GetCubeMapSurface: level out of range");
  }
  u32 mw = (parent->w >> level) ? (parent->w >> level) : 1u;
  u32 mh = (parent->h >> level) ? (parent->h >> level) : 1u;
  d9_obj* sub = obj_alloc(g_surf9_vtbl, parent->handle, 4, mw, mh, parent->fmt);
  if (!sub) return d9_named_notimpl("GetCubeMapSurface: sub-surface alloc failed");
  ++parent->refcount;
  sub->parent_tex = parent;
  sub->sub_face = face;
  sub->sub_level = level;
  *out = sub;
  return D3D_OK_;
}
int TRT_GUEST_ABI cube_LockRect(void* self, u32 face, u32 level, void* lr,
                                const void* r, u32 flags) {
  ((d9_obj*)self)->sub_face = face;
  return tex_LockRect(self, level, lr, r, flags);
}
int TRT_GUEST_ABI cube_UnlockRect(void* self, u32 face, u32 level) {
  ((d9_obj*)self)->sub_face = face;
  return tex_UnlockRect(self, level);
}
int TRT_GUEST_ABI cube_AddDirtyRect(void*, u32, const void*) { return D3D_OK_; }

// Volume & VolumeTexture methods
int TRT_GUEST_ABI voltex_GetLevelDesc(void* self, u32 level, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  d9_obj* o = (d9_obj*)self;
  const u32 lv_cnt = tex_GetLevelCount(self);
  if (level >= lv_cnt) return D3DERR_INVALIDCALL_;
  const gpu_obj* g = gpu_at(o->handle);
  const u32 d0 = g ? g->depth : (o->sub_face ? o->sub_face : 1u);
  u32* out = (u32*)desc;
  out[0] = o->fmt;
  out[1] = 2u;  // D3DRTYPE_VOLUME
  out[2] = g ? g->usage : 0u;
  out[3] = 0u;
  out[4] = (o->w >> level) ? (o->w >> level) : 1u;
  out[5] = (o->h >> level) ? (o->h >> level) : 1u;
  out[6] = (d0 >> level) ? (d0 >> level) : 1u;
  return D3D_OK_;
}
int TRT_GUEST_ABI vol_GetDesc(void* self, void* desc) {
  d9_obj* o = (d9_obj*)self;
  return o->parent_tex ? voltex_GetLevelDesc(o->parent_tex, o->sub_level, desc)
                       : d9_named_invalidcall("Volume GetDesc: no container");
}
int TRT_GUEST_ABI voltex_LockBox(void* self, u32 level, void* lb, const void*,
                                 u32) {
  if (!lb) return D3DERR_INVALIDCALL_;
  d9_obj* o = (d9_obj*)self;
  const u32 mw = (o->w >> level) ? (o->w >> level) : 1u;
  const u32 mh = (o->h >> level) ? (o->h >> level) : 1u;
  const u32 rp = (u32)trt_d3d9_row_pitch(mw, o->fmt);
  const u32 sp = rp * mh;
  void* bits = g_scratch;
  if (d9_surf_cpu* cpu = (d9_surf_cpu*)o->extra) {
    const size_t need = (size_t)sp * (cpu->depth ? cpu->depth : 1u);
    if (need > 0 && need <= (64u << 20)) {
      if (cpu->pixels.size() < need) cpu->pixels.resize(need, 0);
      bits = cpu->pixels.data();
    }
  }
  u32* p = (u32*)lb;
  p[0] = rp;
  p[1] = sp;
  *(void**)(p + 2) = bits;
  return D3D_OK_;
}
int TRT_GUEST_ABI voltex_UnlockBox(void* self, u32 level) {
  d9_obj* o = (d9_obj*)self;
  if (g_hooks.unlock_sub && o && o->handle) {
    if (const d9_surf_cpu* cpu = (const d9_surf_cpu*)o->extra) {
      if (!cpu->pixels.empty()) {
        const u32 mw = (o->w >> level) ? (o->w >> level) : 1u;
        const u32 mh = (o->h >> level) ? (o->h >> level) : 1u;
        const u32 rp = (u32)trt_d3d9_row_pitch(mw, o->fmt);
        const u32 sp = rp * mh;
        g_hooks.unlock_sub(o->handle, 0u, level, rp, sp, cpu->pixels.data(),
                           (u32)cpu->pixels.size(), g_hooks.user);
      }
    }
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI voltex_AddDirtyBox(void*, const void*) { return D3D_OK_; }
int TRT_GUEST_ABI vol_LockBox(void* self, void* lb, const void* box, u32 flags) {
  d9_obj* o = (d9_obj*)self;
  return o->parent_tex ? voltex_LockBox(o->parent_tex, o->sub_level, lb, box, flags)
                       : D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI vol_UnlockBox(void* self) {
  d9_obj* o = (d9_obj*)self;
  return o->parent_tex ? voltex_UnlockBox(o->parent_tex, o->sub_level)
                       : D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI voltex_GetVolumeLevel(void* self, u32 level, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  d9_obj* parent = (d9_obj*)self;
  if (level >= tex_GetLevelCount(self)) { *out = nullptr; return D3DERR_INVALIDCALL_; }
  d9_obj* sub = obj_alloc(g_vol9_vtbl, parent->handle, 10, parent->w, parent->h, parent->fmt);
  if (!sub) return d9_named_notimpl("GetVolumeLevel: volume alloc failed");
  ++parent->refcount;
  sub->parent_tex = parent;
  sub->sub_level = level;
  *out = sub;
  return D3D_OK_;
}

int TRT_GUEST_ABI shader_GetFunction(void* self, void* data, u32* size_out) {
  if (!size_out) return D3DERR_INVALIDCALL_;
  const d9_obj* o = (const d9_obj*)self;
  const d9_shader_blob* sb = (const d9_shader_blob*)o->extra;
  if (!sb) return d9_named_notimpl("Shader GetFunction: no bytecode blob");
  const u32 sz = (u32)(sb->bytecode.size() * 4u);
  if (!data) {
    *size_out = sz;
    return D3D_OK_;
  }
  if (*size_out < sz) {
    *size_out = sz;
    return D3DERR_INVALIDCALL_;
  }
  if (sz > 0) memcpy(data, sb->bytecode.data(), sz);
  *size_out = sz;
  return D3D_OK_;
}
int TRT_GUEST_ABI decl_GetDeclaration(void* self, void* elems_out,
                                      u32* count_out) {
  if (!count_out) return D3DERR_INVALIDCALL_;
  const d9_obj* o = (const d9_obj*)self;
  const d9_decl_blob* db = (const d9_decl_blob*)o->extra;
  if (!db) return d9_named_notimpl("VertexDeclaration GetDeclaration: no blob");
  const u32 cnt = (u32)db->elems.size();
  *count_out = cnt;
  if (elems_out && cnt > 0) {
    memcpy(elems_out, db->elems.data(), cnt * sizeof(d3d9_vert_elem));
  }
  return D3D_OK_;
}

// ---- remaining device slots (only genuinely absent legacy/query slots stubbed) ----
#define DEV_STUB_FN(n, name)                                              \
  int TRT_GUEST_ABI dev_stub_##n(void* self) {                            \
    (void)self;                                                           \
    char line[96];                                                        \
    snprintf(line, sizeof(line), "d3d9: device slot %u (%s) called "      \
                                 "(unimplemented)", n, name);             \
    trt_core_log(line);                                                   \
    return D3DERR_NOTIMPL_;                                               \
  }

DEV_STUB_FN(14, "GetSwapChain")
DEV_STUB_FN(85, "ProcessVertices")
DEV_STUB_FN(115, "DrawRectPatch")
DEV_STUB_FN(116, "DrawTriPatch")
DEV_STUB_FN(117, "DeletePatch")

// CreateAdditionalSwapChain(pp, out): the console presents through ONE
// swapchain (the CoreWindow one); a second swapchain cannot be composed, so
// the call fails NAMED instead of handing back a dead object.
int TRT_GUEST_ABI dev_CreateAdditionalSwapChain(void*, void* pp, void** out) {
  if (out) *out = nullptr;
  u32 w = 0, h = 0;
  if (pp) {
    const u32* p = (const u32*)pp;
    w = p[0];
    h = p[1];
  }
  char line[160];
  snprintf(line, sizeof(line),
           "d3d9: CreateAdditionalSwapChain(%ux%u) -> D3DERR_NOTIMPL "
           "(single console swapchain)",
           w, h);
  trt_core_log(line);
  return D3DERR_NOTIMPL_;
}

// GetCreationParameters(D3DDEVICE_CREATION_PARAMETERS*): AdapterOrdinal,
// DeviceType, hFocusWindow, BehaviorFlags (x64: HWND at +8, flags at +16).
int TRT_GUEST_ABI dev_GetCreationParameters(void*, void* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  u32* p = (u32*)out;
  p[0] = g_creation.adapter;
  p[1] = g_creation.devtype;
  *(u64*)(p + 2) = (u64)g_creation.hwnd;
  p[4] = g_creation.flags;
  return D3D_OK_;
}
// GetRasterStatus(swapchain, D3DRASTER_STATUS*): { BOOL InVBlank; UINT ScanLine; }
// Presentation is synchronized through the swapchain, so the reported state
// is "not in vblank, scanline 0" unless the host reports otherwise.
int TRT_GUEST_ABI dev_GetRasterStatus(void*, u32 swapchain, void* out) {
  if (!out || swapchain != 0u) return D3DERR_INVALIDCALL_;
  u32* p = (u32*)out;
  p[0] = 0;
  p[1] = 0;
  return D3D_OK_;
}

// ---- IDirect3DQuery9 ----
// Slots: 0 QI, 1 AddRef, 2 Release, 3 GetDevice, 4 GetType, 5 GetDataSize,
//        6 Issue, 7 GetData. Supported types are the ones the bridge can
//        answer truthfully from its own state; others report NOTAVAILABLE.
constexpr u32 D3DQUERYTYPE_EVENT_ = 8;
constexpr u32 D3DQUERYTYPE_OCCLUSION_ = 9;
constexpr u32 D3DQUERYTYPE_TIMESTAMP_ = 10;
constexpr u32 D3DQUERYTYPE_TIMESTAMPDISJOINT_ = 11;
constexpr u32 D3DQUERYTYPE_TIMESTAMPFREQ_ = 12;
constexpr int S_FALSE_ = 1;
u32 query_data_size(u32 type) {
  switch (type) {
    case D3DQUERYTYPE_EVENT_: return 4;
    case D3DQUERYTYPE_OCCLUSION_: return 4;
    case D3DQUERYTYPE_TIMESTAMP_: return 8;
    case D3DQUERYTYPE_TIMESTAMPDISJOINT_: return 4;
    case D3DQUERYTYPE_TIMESTAMPFREQ_: return 8;
    default: return 0;
  }
}
u32 TRT_GUEST_ABI query_GetType(void* self) {
  const d9_query* q = (const d9_query*)((d9_obj*)self)->extra;
  return q ? q->type : 0u;
}
u32 TRT_GUEST_ABI query_GetDataSize(void* self) {
  return query_data_size(query_GetType(self));
}
int TRT_GUEST_ABI query_Issue(void* self, u32 flags) {
  d9_query* q = (d9_query*)((d9_obj*)self)->extra;
  if (!q) return D3DERR_INVALIDCALL_;
  if (flags & 2u /*D3DISSUE_BEGIN*/) {
    if (q->type != D3DQUERYTYPE_OCCLUSION_) return D3DERR_INVALIDCALL_;
    q->active = true;
    q->issued = false;
    q->occlusion = 0;
    q->ts = g_samples_passed;
  }
  if (flags & 1u /*D3DISSUE_END*/) {
    if (q->type == D3DQUERYTYPE_OCCLUSION_) {
      if (q->active) q->occlusion += g_samples_passed - q->ts;
      q->active = false;
    }
    q->ts = d9_now_ns();
    q->issued = true;
  }
  if (!(flags & 3u)) return D3DERR_INVALIDCALL_;
  return D3D_OK_;
}
int TRT_GUEST_ABI query_GetData(void* self, void* data, u32 size, u32 flags) {
  (void)flags;  // the bridge executes synchronously: results are ready at END
  d9_query* q = (d9_query*)((d9_obj*)self)->extra;
  if (!q) return D3DERR_INVALIDCALL_;
  if (!q->issued) return S_FALSE_;
  if (!data) return D3D_OK_;
  const u32 need = query_data_size(q->type);
  if (size < need) return D3DERR_INVALIDCALL_;
  switch (q->type) {
    case D3DQUERYTYPE_EVENT_:
      *(u32*)data = 1u;  // all commands issued before END have completed
      break;
    case D3DQUERYTYPE_OCCLUSION_: {
      const u64 v = q->occlusion > 0xFFFFFFFFull ? 0xFFFFFFFFull : q->occlusion;
      *(u32*)data = (u32)v;
      break;
    }
    case D3DQUERYTYPE_TIMESTAMP_:
      *(u64*)data = q->ts;
      break;
    case D3DQUERYTYPE_TIMESTAMPDISJOINT_:
      *(u32*)data = 0u;  // monotonic clock: frequency never changes
      break;
    case D3DQUERYTYPE_TIMESTAMPFREQ_:
      *(u64*)data = 1000000000ull;
      break;
    default:
      return D3DERR_INVALIDCALL_;
  }
  return D3D_OK_;
}
// CreateQuery(type, IDirect3DQuery9**): a null out-pointer probes support.
int TRT_GUEST_ABI dev_CreateQuery(void*, u32 type, void** out) {
  if (query_data_size(type) == 0u) {
    if (out) *out = nullptr;
    return D3DERR_NOTAVAILABLE_;
  }
  if (!out) return D3D_OK_;
  d9_obj* o = obj_alloc(g_query9_vtbl, 0, 12);
  if (!o) { *out = nullptr; return (int)0x8007000E; }
  auto* q = new d9_query();
  q->type = type;
  o->extra = q;
  *out = o;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetDialogBoxMode(void*, int) { return D3D_OK_; }
void TRT_GUEST_ABI dev_SetGammaRamp(void*, u32, u32, const void* ramp) {
  if (!ramp) return;
  memcpy(g_d9_gamma_ramp, ramp, sizeof(g_d9_gamma_ramp));
  g_d9_gamma_set = true;
}
void TRT_GUEST_ABI dev_GetGammaRamp(void*, u32, void* ramp) {
  if (!ramp) return;
  if (!g_d9_gamma_set) {
    u16* dst = (u16*)ramp;
    for (u32 c = 0; c < 3u; ++c) {
      for (u32 i = 0; i < 256u; ++i) dst[c * 256u + i] = (u16)(i * 257u);
    }
    return;
  }
  memcpy(ramp, g_d9_gamma_ramp, sizeof(g_d9_gamma_ramp));
}
int TRT_GUEST_ABI dev_SetMaterial(void*, const void* mat) {
  if (!mat) return D3DERR_INVALIDCALL_;
  memcpy(g_d9_material, mat, sizeof(g_d9_material));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetMaterial(void*, void* mat) {
  if (!mat) return D3DERR_INVALIDCALL_;
  memcpy(mat, g_d9_material, sizeof(g_d9_material));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetLight(void*, u32 idx, const void* light) {
  if (!light) return D3DERR_INVALIDCALL_;
  if (idx < k_d9_max_lights) memcpy(g_d9_lights[idx], light, sizeof(g_d9_lights[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetLight(void*, u32 idx, void* light) {
  if (!light || idx >= k_d9_max_lights) return D3DERR_INVALIDCALL_;
  memcpy(light, g_d9_lights[idx], sizeof(g_d9_lights[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_LightEnable(void*, u32 idx, int enable) {
  if (idx < k_d9_max_lights) g_d9_light_enabled[idx] = enable ? 1 : 0;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetLightEnable(void*, u32 idx, int* enable_out) {
  if (!enable_out || idx >= k_d9_max_lights) return D3DERR_INVALIDCALL_;
  *enable_out = g_d9_light_enabled[idx];
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetClipPlane(void*, u32 idx, const float* plane) {
  if (!plane || idx >= 6u) return D3DERR_INVALIDCALL_;
  if (g_recording_sb) {
    g_recording_sb->clip_mask[idx] = 1u;
    memcpy(g_recording_sb->clip[idx], plane, sizeof(g_d9_clip_planes[0]));
    return D3D_OK_;
  }
  memcpy(g_d9_clip_planes[idx], plane, sizeof(g_d9_clip_planes[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetClipPlane(void*, u32 idx, float* plane) {
  if (!plane || idx >= 6u) return D3DERR_INVALIDCALL_;
  memcpy(plane, g_d9_clip_planes[idx], sizeof(g_d9_clip_planes[0]));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetClipStatus(void*, const void* st) {
  if (!st) return D3DERR_INVALIDCALL_;
  memcpy(g_d9_clip_status, st, sizeof(g_d9_clip_status));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetClipStatus(void*, void* st) {
  if (!st) return D3DERR_INVALIDCALL_;
  memcpy(st, g_d9_clip_status, sizeof(g_d9_clip_status));
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_ValidateDevice(void*, u32* num_passes) {
  if (num_passes) *num_passes = 1u;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetPaletteEntries(void*, u32 pal, const void* entries) {
  if (!entries || pal >= 256u)
    return d9_named_invalidcall("SetPaletteEntries: bad palette/entries");
  memcpy(g_d9_palettes[pal], entries, 256 * 4);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetPaletteEntries(void*, u32 pal, void* out) {
  if (!out || pal >= 256u)
    return d9_named_invalidcall("GetPaletteEntries: bad palette/output");
  memcpy(out, g_d9_palettes[pal], 256 * 4);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetCurrentTexturePalette(void*, u32 pal) {
  g_d9_cur_palette = pal;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetCurrentTexturePalette(void*, u32* pal_out) {
  if (!pal_out) return D3DERR_INVALIDCALL_;
  *pal_out = g_d9_cur_palette;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetScissorRect(void*, const void* rect_v) {
  if (!rect_v) return D3DERR_INVALIDCALL_;
  memcpy(g_scissor, rect_v, 16);
  if (g_hooks.set_scissor) {
    g_hooks.set_scissor(g_rs[174] != 0u ? 1 : 0, g_scissor[0], g_scissor[1],
                        g_scissor[2], g_scissor[3], g_hooks.user);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetScissorRect(void*, void* rect_v) {
  if (!rect_v) return D3DERR_INVALIDCALL_;
  memcpy(rect_v, g_scissor, 16);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetSoftwareVertexProcessing(void*, int) { return D3D_OK_; }
int TRT_GUEST_ABI dev_GetSoftwareVertexProcessing(void*) { return 0; }
void TRT_GUEST_ABI dev_SetNPatchMode(void*, float) {}
float TRT_GUEST_ABI dev_GetNPatchMode(void*) { return 0.f; }
int TRT_GUEST_ABI dev_GetFVF(void*, u32* out) {
  if (out) *out = g_cur_fvf;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetVertexShaderConstantI(void*, u32 start, const int* d,
                                               u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (g_recording_sb) {
    if (start < 16u) {
      const u32 n = (start + count <= 16u) ? count : (16u - start);
      for (u32 i = 0; i < n; ++i) g_recording_sb->vs_ci_mask[start + i] = 1u;
      memcpy(g_recording_sb->vs_ci + start * 4u, d, n * 16u);
    }
    return D3D_OK_;
  }
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(g_vs_const_i + start * 4u, d, n * 16u);
  }
  if (g_hooks.set_shader_const_i)
    g_hooks.set_shader_const_i(0u, start, d, count, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetVertexShaderConstantI(void*, u32 start, int* d,
                                               u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(d, g_vs_const_i + start * 4u, n * 16u);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetVertexShaderConstantB(void*, u32 start, const int* d,
                                               u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (g_recording_sb) {
    if (start < 16u) {
      const u32 n = (start + count <= 16u) ? count : (16u - start);
      for (u32 i = 0; i < n; ++i) g_recording_sb->vs_cb_mask[start + i] = 1u;
      memcpy(g_recording_sb->vs_cb + start, d, n * 4u);
    }
    return D3D_OK_;
  }
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(g_vs_const_b + start, d, n * 4u);
  }
  if (g_hooks.set_shader_const_b)
    g_hooks.set_shader_const_b(0u, start, d, count, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetVertexShaderConstantB(void*, u32 start, int* d,
                                               u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(d, g_vs_const_b + start, n * 4u);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetStreamSourceFreq(void*, u32 stream, u32 setting) {
  if (g_recording_sb) {
    if (stream < 8u) {
      g_recording_sb->freq_mask[stream] = 1u;
      g_recording_sb->freq[stream] = setting;
    }
    return D3D_OK_;
  }
  if (stream < 8u) g_stream_freq[stream] = setting;
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetStreamSourceFreq(void*, u32 stream, u32* out) {
  if (!out || stream >= 8u) return D3DERR_INVALIDCALL_;
  *out = g_stream_freq[stream];
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetPixelShaderConstantI(void*, u32 start, const int* d,
                                              u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (g_recording_sb) {
    if (start < 16u) {
      const u32 n = (start + count <= 16u) ? count : (16u - start);
      for (u32 i = 0; i < n; ++i) g_recording_sb->ps_ci_mask[start + i] = 1u;
      memcpy(g_recording_sb->ps_ci + start * 4u, d, n * 16u);
    }
    return D3D_OK_;
  }
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(g_ps_const_i + start * 4u, d, n * 16u);
  }
  if (g_hooks.set_shader_const_i)
    g_hooks.set_shader_const_i(1u, start, d, count, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetPixelShaderConstantI(void*, u32 start, int* d,
                                              u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(d, g_ps_const_i + start * 4u, n * 16u);
  }
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_SetPixelShaderConstantB(void*, u32 start, const int* d,
                                              u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (g_recording_sb) {
    if (start < 16u) {
      const u32 n = (start + count <= 16u) ? count : (16u - start);
      for (u32 i = 0; i < n; ++i) g_recording_sb->ps_cb_mask[start + i] = 1u;
      memcpy(g_recording_sb->ps_cb + start, d, n * 4u);
    }
    return D3D_OK_;
  }
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(g_ps_const_b + start, d, n * 4u);
  }
  if (g_hooks.set_shader_const_b)
    g_hooks.set_shader_const_b(1u, start, d, count, g_hooks.user);
  return D3D_OK_;
}
int TRT_GUEST_ABI dev_GetPixelShaderConstantB(void*, u32 start, int* d,
                                              u32 count) {
  if (!d) return D3DERR_INVALIDCALL_;
  if (start < 32u) {
    const u32 n = (start + count <= 32u) ? count : (32u - start);
    memcpy(d, g_ps_const_b + start, n * 4u);
  }
  return D3D_OK_;
}
u32 TRT_GUEST_ABI dev_GetNumberOfSwapChains(void*) { return 1u; }

// ---- Ex vtables (built once from the base vtables) ----
// IDirect3D9Ex = IDirect3D9 (17 slots) + 5 Ex slots; IDirect3DDevice9Ex =
// IDirect3DDevice9 (119 slots) + 14 Ex slots. Copying the base entries (not
// re-listing them) keeps the two vtables in lock-step by construction.
bool g_ex_vtbls_ready = false;
void ensure_ex_vtbls() {
  if (g_ex_vtbls_ready) return;
  memcpy((void*)g_d3d9ex_vtbl, g_d3d9_vtbl, sizeof(g_d3d9_vtbl));
  g_d3d9ex_vtbl[17] = (const void*)&d9_GetAdapterModeCountEx;
  g_d3d9ex_vtbl[18] = (const void*)&d9_EnumAdapterModesEx;
  g_d3d9ex_vtbl[19] = (const void*)&d9_GetAdapterDisplayModeEx;
  g_d3d9ex_vtbl[20] = (const void*)&d9_CreateDeviceEx;
  g_d3d9ex_vtbl[21] = (const void*)&d9_GetAdapterLUID;
  memcpy((void*)g_dev9ex_vtbl, g_dev9_vtbl, sizeof(g_dev9_vtbl));
  g_dev9ex_vtbl[119] = (const void*)&devex_SetConvolutionMonoKernel;
  g_dev9ex_vtbl[120] = (const void*)&devex_ComposeRects;
  g_dev9ex_vtbl[121] = (const void*)&devex_PresentEx;
  g_dev9ex_vtbl[122] = (const void*)&devex_GetGPUThreadPriority;
  g_dev9ex_vtbl[123] = (const void*)&devex_SetGPUThreadPriority;
  g_dev9ex_vtbl[124] = (const void*)&devex_WaitForVBlank;
  g_dev9ex_vtbl[125] = (const void*)&devex_CheckResourceResidency;
  g_dev9ex_vtbl[126] = (const void*)&devex_SetMaximumFrameLatency;
  g_dev9ex_vtbl[127] = (const void*)&devex_CheckDeviceState;
  g_dev9ex_vtbl[128] = (const void*)&devex_CreateRenderTargetEx;
  g_dev9ex_vtbl[129] = (const void*)&devex_CreateOffscreenPlainSurfaceEx;
  g_dev9ex_vtbl[130] = (const void*)&devex_CreateDepthStencilSurfaceEx;
  g_dev9ex_vtbl[131] = (const void*)&devex_ResetEx;
  g_dev9ex_vtbl[132] = (const void*)&devex_GetDisplayModeEx;
  g_ex_vtbls_ready = true;
}

// ---- vtables (SDK order) ----
const void* g_d3d9_vtbl[17] = {
    (const void*)&d9_QI,
    (const void*)&d9_AR,
    (const void*)&d9_Rel,
    (const void*)&d9_RegisterSoftwareDevice,          // 3
    (const void*)&d9_GetAdapterCount,                 // 4
    (const void*)&d9_GetAdapterIdentifier,            // 5
    (const void*)&d9_GetAdapterModeCount,             // 6
    (const void*)&d9_EnumAdapterModes,                // 7
    (const void*)&d9_GetAdapterDisplayMode,           // 8
    (const void*)&d9_CheckDeviceType,                 // 9
    (const void*)&d9_CheckDeviceFormat,               // 10
    (const void*)&d9_CheckDeviceMultiSampleType,      // 11
    (const void*)&d9_CheckDepthStencilMatch,          // 12
    (const void*)&d9_CheckDeviceFormatConversion,     // 13
    (const void*)&d9_GetDeviceCaps,                   // 14
    (const void*)&d9_GetAdapterMonitor,               // 15
    (const void*)&d9_CreateDevice,                    // 16
};

// Ex vtables: zero-initialised here, filled by ensure_ex_vtbls() before
// any Ex object is handed out (see above).
const void* g_d3d9ex_vtbl[22];

const void* g_dev9_vtbl[119] = {
    (const void*)&d9_QI,                              // 0
    (const void*)&d9_AR,                              // 1
    (const void*)&d9_Rel,                             // 2
    (const void*)&dev_TestCooperativeLevel,           // 3
    (const void*)&dev_GetAvailableTextureMem,         // 4
    (const void*)&dev_EvictManagedResources,          // 5
    (const void*)&dev_GetDirect3D,                    // 6
    (const void*)&dev_GetDeviceCaps,                  // 7
    (const void*)&dev_GetDisplayMode,                 // 8
    (const void*)&dev_GetCreationParameters,  // 9
    (const void*)&dev_SetCursorProperties,            // 10
    (const void*)&dev_SetCursorPosition,              // 11
    (const void*)&dev_ShowCursor,                     // 12
    (const void*)&dev_CreateAdditionalSwapChain,      // 13
    (const void*)&dev_stub_14,                        // 14
    (const void*)&dev_GetNumberOfSwapChains,          // 15
    (const void*)&dev_Reset,                          // 16
    (const void*)&dev_Present,                        // 17
    (const void*)&dev_GetBackBuffer,                  // 18
    (const void*)&dev_GetRasterStatus,        // 19
    (const void*)&dev_SetDialogBoxMode,               // 20
    (const void*)&dev_SetGammaRamp,                   // 21
    (const void*)&dev_GetGammaRamp,                   // 22
    (const void*)&dev_CreateTexture,                  // 23
    (const void*)&dev_CreateVolumeTexture,            // 24
    (const void*)&dev_CreateCubeTexture,              // 25
    (const void*)&dev_CreateVertexBuffer,             // 26
    (const void*)&dev_CreateIndexBuffer,              // 27
    (const void*)&dev_CreateRenderTarget,             // 28
    (const void*)&dev_CreateDepthStencilSurface,      // 29
    (const void*)&dev_UpdateSurface,                  // 30
    (const void*)&dev_UpdateTexture,                  // 31
    (const void*)&dev_GetRenderTargetData,            // 32
    (const void*)&dev_GetFrontBufferData,             // 33
    (const void*)&dev_StretchRect,                    // 34
    (const void*)&dev_ColorFill,                      // 35
    (const void*)&dev_CreateOffscreenPlainSurface,    // 36
    (const void*)&dev_SetRenderTarget,                // 37
    (const void*)&dev_GetRenderTarget,                // 38
    (const void*)&dev_SetDepthStencilSurface,         // 39
    (const void*)&dev_GetDepthStencilSurface,         // 40
    (const void*)&dev_BeginScene,                     // 41
    (const void*)&dev_EndScene,                       // 42
    (const void*)&dev_Clear,                          // 43
    (const void*)&dev_SetTransform,                   // 44
    (const void*)&dev_GetTransform,                   // 45
    (const void*)&dev_MultiplyTransform,              // 46
    (const void*)&dev_SetViewport,                    // 47
    (const void*)&dev_GetViewport,                    // 48
    (const void*)&dev_SetMaterial,                    // 49
    (const void*)&dev_GetMaterial,                    // 50
    (const void*)&dev_SetLight,                       // 51
    (const void*)&dev_GetLight,                       // 52
    (const void*)&dev_LightEnable,                    // 53
    (const void*)&dev_GetLightEnable,                 // 54
    (const void*)&dev_SetClipPlane,                   // 55
    (const void*)&dev_GetClipPlane,                   // 56
    (const void*)&dev_SetRenderState,                 // 57
    (const void*)&dev_GetRenderState,                 // 58
    (const void*)&dev_CreateStateBlock,               // 59
    (const void*)&dev_BeginStateBlock,                // 60
    (const void*)&dev_EndStateBlock,                  // 61
    (const void*)&dev_SetClipStatus,                  // 62
    (const void*)&dev_GetClipStatus,                  // 63
    (const void*)&dev_GetTexture,                     // 64
    (const void*)&dev_SetTexture,                     // 65
    (const void*)&dev_GetTextureStageState,           // 66
    (const void*)&dev_SetTextureStageState,           // 67
    (const void*)&dev_GetSamplerState,                // 68
    (const void*)&dev_SetSamplerState,                // 69
    (const void*)&dev_ValidateDevice,                 // 70
    (const void*)&dev_SetPaletteEntries,              // 71
    (const void*)&dev_GetPaletteEntries,              // 72
    (const void*)&dev_SetCurrentTexturePalette,       // 73
    (const void*)&dev_GetCurrentTexturePalette,       // 74
    (const void*)&dev_SetScissorRect,                 // 75
    (const void*)&dev_GetScissorRect,                 // 76
    (const void*)&dev_SetSoftwareVertexProcessing,    // 77
    (const void*)&dev_GetSoftwareVertexProcessing,    // 78
    (const void*)&dev_SetNPatchMode,                  // 79
    (const void*)&dev_GetNPatchMode,                  // 80
    (const void*)&dev_DrawPrimitive,                  // 81
    (const void*)&dev_DrawIndexedPrimitive,           // 82
    (const void*)&dev_DrawPrimitiveUP,                // 83
    (const void*)&dev_DrawIndexedPrimitiveUP,         // 84
    (const void*)&dev_stub_85,                // 85
    (const void*)&dev_CreateVertexDeclaration,        // 86
    (const void*)&dev_SetVertexDeclaration,           // 87
    (const void*)&dev_GetVertexDeclaration,           // 88
    (const void*)&dev_SetFVF,                         // 89
    (const void*)&dev_GetFVF,                         // 90
    (const void*)&dev_CreateVertexShader,             // 91
    (const void*)&dev_SetVertexShader,                // 92
    (const void*)&dev_GetVertexShader,                // 93
    (const void*)&dev_SetVertexShaderConstantF,       // 94
    (const void*)&dev_GetVertexShaderConstantF,       // 95
    (const void*)&dev_SetVertexShaderConstantI,       // 96
    (const void*)&dev_GetVertexShaderConstantI,       // 97
    (const void*)&dev_SetVertexShaderConstantB,       // 98
    (const void*)&dev_GetVertexShaderConstantB,       // 99
    (const void*)&dev_SetStreamSource,                // 100
    (const void*)&dev_GetStreamSource,                // 101
    (const void*)&dev_SetStreamSourceFreq,            // 102
    (const void*)&dev_GetStreamSourceFreq,            // 103
    (const void*)&dev_SetIndices,                     // 104
    (const void*)&dev_GetIndices,                     // 105
    (const void*)&dev_CreatePixelShader,              // 106
    (const void*)&dev_SetPixelShader,                 // 107
    (const void*)&dev_GetPixelShader,                 // 108
    (const void*)&dev_SetPixelShaderConstantF,        // 109
    (const void*)&dev_GetPixelShaderConstantF,        // 110
    (const void*)&dev_SetPixelShaderConstantI,        // 111
    (const void*)&dev_GetPixelShaderConstantI,        // 112
    (const void*)&dev_SetPixelShaderConstantB,        // 113
    (const void*)&dev_GetPixelShaderConstantB,        // 114
    (const void*)&dev_stub_115,                  // 115
    (const void*)&dev_stub_116,                   // 116
    (const void*)&dev_stub_117,                    // 117
    (const void*)&dev_CreateQuery,                 // 118
};

const void* g_dev9ex_vtbl[133];

const void* g_tex9_vtbl[22] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice,          // 3
    (const void*)&res_SetPrivateData,     // 4
    (const void*)&res_GetPrivateData,     // 5
    (const void*)&res_FreePrivateData,    // 6
    (const void*)&res_SetPriority,        // 7
    (const void*)&res_GetPriority,        // 8
    (const void*)&res_PreLoad,            // 9
    (const void*)&res_GetType,            // 10
    (const void*)&tex_SetLOD,             // 11
    (const void*)&tex_GetLOD,             // 12
    (const void*)&tex_GetLevelCount,      // 13
    (const void*)&tex_SetAutoGenFilterType,  // 14
    (const void*)&tex_GetAutoGenFilterType,  // 15
    (const void*)&tex_GenerateMipSubLevels,  // 16
    (const void*)&tex_GetLevelDesc,       // 17
    (const void*)&tex_GetSurfaceLevel,    // 18
    (const void*)&tex_LockRect,           // 19
    (const void*)&tex_UnlockRect,         // 20
    (const void*)&tex_AddDirtyRect,       // 21
};

const void* g_vb9_vtbl[13] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice, (const void*)&res_SetPrivateData,
    (const void*)&res_GetPrivateData, (const void*)&res_FreePrivateData,
    (const void*)&res_SetPriority, (const void*)&res_GetPriority,
    (const void*)&res_PreLoad, (const void*)&res_GetType,
    (const void*)&buf_Lock,    // 11
    (const void*)&buf_Unlock,  // 12
};

const void* g_ib9_vtbl[13] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice, (const void*)&res_SetPrivateData,
    (const void*)&res_GetPrivateData, (const void*)&res_FreePrivateData,
    (const void*)&res_SetPriority, (const void*)&res_GetPriority,
    (const void*)&res_PreLoad, (const void*)&res_GetType,
    (const void*)&buf_Lock, (const void*)&buf_Unlock,
};

const void* g_vs9_vtbl[5] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice,
    (const void*)&shader_GetFunction,  // 4
};
const void* g_ps9_vtbl[5] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice, (const void*)&shader_GetFunction,
};
const void* g_decl9_vtbl[5] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice, (const void*)&decl_GetDeclaration,
};

// ---- IDirect3DSurface9 slots 11..16 ----
int TRT_GUEST_ABI surf_GetContainer(void* self, const void*, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  d9_obj* o = (d9_obj*)self;
  if (o->parent_tex) {
    d9_obj* parent = (d9_obj*)o->parent_tex;
    ++parent->refcount;
    *out = parent;
    return D3D_OK_;
  }
  // Standalone surfaces (render targets, depth-stencils, offscreen plain
  // surfaces and the backbuffer) are owned by the device: D3D9's GetContainer
  // hands back the IDirect3DDevice9. Returning E_NOINTERFACE here broke the
  // common "ascertain my owner" probe at line-up.
  d9_obj* dev = g_devex ? g_devex : g_dev;
  if (dev) {
    ++dev->refcount;
    *out = dev;
    return D3D_OK_;
  }
  *out = nullptr;
  char line[160];
  snprintf(line, sizeof(line),
           "d3d9: Surface GetContainer -> E_NOINTERFACE (no device; "
           "standalone surface has no container)");
  trt_core_log(line);
  return (int)0x80004002;  // E_NOINTERFACE
}
// D3DSURFACE_DESC: Format, Type, Usage, Pool, MSType, MSQuality, Width, Height
int TRT_GUEST_ABI surf_GetDesc(void* self, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  const d9_obj* o = (const d9_obj*)self;
  u32* d = (u32*)desc;
  d[0] = o->fmt;
  d[1] = 1;  // D3DRTYPE_SURFACE
  if (o->extra && o->kind == 4) {
    d[2] = 0;  // offscreen plain surface
    d[3] = 3;  // D3DPOOL_SYSTEMMEM
  } else if (o->parent_tex) {
    const gpu_obj* g = gpu_at(o->handle);
    d[2] = g ? g->usage : 0u;
    d[3] = 0;
  } else {
    d[2] = 1;  // D3DUSAGE_RENDERTARGET
    d[3] = 0;  // D3DPOOL_DEFAULT
  }
  d[4] = 0;  // D3DMULTISAMPLE_NONE
  d[5] = 0;
  d[6] = o->w;
  d[7] = o->h;
  return D3D_OK_;
}
// Texture-backed sub-surfaces (except RT/DS textures) forward LockRect to their
// parent texture; parentless render-target/backbuffer surfaces fail D3DERR_INVALIDCALL.
int TRT_GUEST_ABI surf_LockRect(void* self, void* lr, const void* r, u32 flags) {
  d9_obj* o = (d9_obj*)self;
  if (o->parent_tex) {
    d9_obj* p = (d9_obj*)o->parent_tex;
    const gpu_obj* g = gpu_at(p->handle);
    if (!g || !(g->usage & 3u)) {
      if (p->kind == 8)
        return cube_LockRect(p, o->sub_face, o->sub_level, lr, r, flags);
      return tex_LockRect(p, o->sub_level, lr, r, flags);
    }
  }
  if (lr) memset(lr, 0, 16);
  return d9_named_invalidcall(
      "Surface LockRect on non-lockable render target/backbuffer");
}
int TRT_GUEST_ABI surf_UnlockRect(void* self) {
  d9_obj* o = (d9_obj*)self;
  if (o->parent_tex) {
    d9_obj* p = (d9_obj*)o->parent_tex;
    const gpu_obj* g = gpu_at(p->handle);
    if (!g || !(g->usage & 3u)) {
      if (p->kind == 8) return cube_UnlockRect(p, o->sub_face, o->sub_level);
      return tex_UnlockRect(p, o->sub_level);
    }
  }
  return d9_named_invalidcall(
      "Surface UnlockRect on non-lockable render target/backbuffer");
}
int TRT_GUEST_ABI off_LockRect(void* self, void* lr, const void*, u32) {
  if (!lr) return D3DERR_INVALIDCALL_;
  memset(lr, 0, 16);
  d9_obj* o = (d9_obj*)self;
  d9_surf_cpu* cpu = (d9_surf_cpu*)o->extra;
  if (!cpu)
    return d9_named_invalidcall("OffscreenSurface LockRect: no CPU store");
  if (cpu->pixels.empty()) {
    const u32 p = cpu->pitch ? cpu->pitch : (u32)trt_d3d9_row_pitch(o->w, o->fmt);
    cpu->pitch = p;
    cpu->pixels.resize((size_t)p * (o->h ? o->h : 1u), 0);
  }
  i32* out = (i32*)lr;
  out[0] = (i32)cpu->pitch;
  *(void**)(out + 2) = cpu->pixels.data();
  return D3D_OK_;
}
int TRT_GUEST_ABI off_UnlockRect(void*) { return D3D_OK_; }
int TRT_GUEST_ABI surf_GetDC(void*, void** hdc) {
  if (hdc) *hdc = nullptr;
  return d9_named_invalidcall(
      "Surface GetDC -> no GDI device context on the console");
}
int TRT_GUEST_ABI surf_ReleaseDC(void*, void*) {
  return d9_named_invalidcall("Surface ReleaseDC: no GDI device context");
}

const void* g_surf9_vtbl[17] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice, (const void*)&res_SetPrivateData,
    (const void*)&res_GetPrivateData, (const void*)&res_FreePrivateData,
    (const void*)&res_SetPriority, (const void*)&res_GetPriority,
    (const void*)&res_PreLoad, (const void*)&res_GetType,
    (const void*)&surf_GetContainer, (const void*)&surf_GetDesc,    // 11, 12
    (const void*)&surf_LockRect, (const void*)&surf_UnlockRect,     // 13, 14
    (const void*)&surf_GetDC, (const void*)&surf_ReleaseDC,         // 15, 16
};

const void* g_offscreen_surf9_vtbl[17] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice, (const void*)&res_SetPrivateData,
    (const void*)&res_GetPrivateData, (const void*)&res_FreePrivateData,
    (const void*)&res_SetPriority, (const void*)&res_GetPriority,
    (const void*)&res_PreLoad, (const void*)&res_GetType,
    (const void*)&surf_GetContainer, (const void*)&surf_GetDesc,    // 11, 12
    (const void*)&off_LockRect, (const void*)&off_UnlockRect,       // 13, 14
    (const void*)&surf_GetDC, (const void*)&surf_ReleaseDC,         // 15, 16
};

const void* g_voltex9_vtbl[22] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice,          // 3
    (const void*)&res_SetPrivateData,     // 4
    (const void*)&res_GetPrivateData,     // 5
    (const void*)&res_FreePrivateData,    // 6
    (const void*)&res_SetPriority,        // 7
    (const void*)&res_GetPriority,        // 8
    (const void*)&res_PreLoad,            // 9
    (const void*)&res_GetType,            // 10
    (const void*)&tex_SetLOD,             // 11
    (const void*)&tex_GetLOD,             // 12
    (const void*)&tex_GetLevelCount,      // 13
    (const void*)&tex_SetAutoGenFilterType,  // 14
    (const void*)&tex_GetAutoGenFilterType,  // 15
    (const void*)&tex_GenerateMipSubLevels,  // 16
    (const void*)&voltex_GetLevelDesc,    // 17
    (const void*)&voltex_GetVolumeLevel,  // 18
    (const void*)&voltex_LockBox,         // 19
    (const void*)&voltex_UnlockBox,       // 20
    (const void*)&voltex_AddDirtyBox,     // 21
};

const void* g_cube9_vtbl[22] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice,          // 3
    (const void*)&res_SetPrivateData,     // 4
    (const void*)&res_GetPrivateData,     // 5
    (const void*)&res_FreePrivateData,    // 6
    (const void*)&res_SetPriority,        // 7
    (const void*)&res_GetPriority,        // 8
    (const void*)&res_PreLoad,            // 9
    (const void*)&res_GetType,            // 10
    (const void*)&tex_SetLOD,             // 11
    (const void*)&tex_GetLOD,             // 12
    (const void*)&tex_GetLevelCount,      // 13
    (const void*)&tex_SetAutoGenFilterType,  // 14
    (const void*)&tex_GetAutoGenFilterType,  // 15
    (const void*)&tex_GenerateMipSubLevels,  // 16
    (const void*)&tex_GetLevelDesc,       // 17
    (const void*)&cube_GetCubeMapSurface, // 18
    (const void*)&cube_LockRect,          // 19
    (const void*)&cube_UnlockRect,        // 20
    (const void*)&cube_AddDirtyRect,      // 21
};

const void* g_vol9_vtbl[11] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice,          // 3
    (const void*)&res_SetPrivateData,     // 4
    (const void*)&res_GetPrivateData,     // 5
    (const void*)&res_FreePrivateData,    // 6
    (const void*)&surf_GetContainer,      // 7
    (const void*)&vol_GetDesc,            // 8
    (const void*)&vol_LockBox,            // 9
    (const void*)&vol_UnlockBox,          // 10
};

const void* g_sb9_vtbl[6] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice,          // 3
    (const void*)&sb_Capture,             // 4
    (const void*)&sb_Apply,               // 5
};

const void* g_query9_vtbl[8] = {
    (const void*)&d9_QI, (const void*)&d9_AR, (const void*)&d9_Rel,
    (const void*)&res_GetDevice,          // 3
    (const void*)&query_GetType,          // 4
    (const void*)&query_GetDataSize,      // 5
    (const void*)&query_Issue,            // 6
    (const void*)&query_GetData,          // 7
};

u32 TRT_GUEST_ABI trt_D3DPERF_GetStatus(void* dev) { (void)dev; return 0; }
int TRT_GUEST_ABI trt_D3DPERF_BeginEvent(u32 col, const u16* name) { (void)col; (void)name; return 0; }
int TRT_GUEST_ABI trt_D3DPERF_EndEvent(void) { return 0; }
void TRT_GUEST_ABI trt_D3DPERF_SetMarker(u32 col, const u16* name) { (void)col; (void)name; }
void TRT_GUEST_ABI trt_D3DPERF_SetOptions(u32 opt) { (void)opt; }
int TRT_GUEST_ABI trt_D3DPERF_QueryRepeatFrame(void) { return 0; }

int trt_bridge_register_d3d9(void) {
  ensure_ex_vtbls();  // Ex objects are servable from the first call
  static const trt_named_fn k_fns[] = {
      {"Direct3DCreate9", (void*)&trt_Direct3DCreate9},
      {"Direct3DCreate9Ex", (void*)&trt_Direct3DCreate9Ex},
      {"D3DPERF_GetStatus", (void*)&trt_D3DPERF_GetStatus},
      {"D3DPERF_BeginEvent", (void*)&trt_D3DPERF_BeginEvent},
      {"D3DPERF_EndEvent", (void*)&trt_D3DPERF_EndEvent},
      {"D3DPERF_SetMarker", (void*)&trt_D3DPERF_SetMarker},
      {"D3DPERF_SetOptions", (void*)&trt_D3DPERF_SetOptions},
      {"D3DPERF_QueryRepeatFrame", (void*)&trt_D3DPERF_QueryRepeatFrame},
  };
  trt_module_register("d3d9.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3d9core.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

u32 trt_d3d9_last_draw(void) { return g_last_draw; }

void trt_d3d9_set_hooks(const d3d9_hooks* hooks) {
  if (hooks) g_hooks = *hooks;
}
const d3d9_hooks* trt_d3d9_hooks_get(void) { return &g_hooks; }

}  // extern "C"

size_t trt_d3d9_generate_ffp_vs(u32 fvf, char* out, size_t cap) {
  // Minimal synthetic HLSL vertex shader for the fixed-function pipeline.
  // Covers common FVF position/color/texcoord layouts. This is a scaffold
  // for pre-shader D3D9 titles; full texture-stage emulation is future work.
  const bool has_color = (fvf & 0x00000040u) != 0u; // D3DFVF_DIFFUSE
  const bool has_tex = (fvf & 0x00000100u) != 0u;    // D3DFVF_TEX1
  char buf[1024];
  int n = snprintf(buf, sizeof(buf),
    "struct VS_IN { float4 pos : POSITION; %s%s%s };\n"
    "struct VS_OUT { float4 pos : SV_POSITION; %s%s };\n"
    "VS_OUT main(VS_IN i) {\n"
    "  VS_OUT o;\n"
    "  o.pos = i.pos;\n"
    "  %s\n"
    "  %s\n"
    "  return o;\n"
    "}\n",
    has_color ? "float4 color : COLOR0; " : "",
    has_tex ? "float2 tex : TEXCOORD0; " : "",
    "",
    has_color ? "float4 color : COLOR0; " : "",
    has_tex ? "float2 tex : TEXCOORD0; " : "",
    has_color ? "o.color = i.color;" : "",
    has_tex ? "o.tex = i.tex;" : "");
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
  size_t to_copy = (size_t)n;
  if (to_copy + 1 > cap) to_copy = cap ? cap - 1 : 0;
  if (out && cap) {
    memcpy(out, buf, to_copy);
    out[to_copy] = '\0';
  }
  return (size_t)n;
}

size_t trt_d3d9_generate_ffp_ps(u32 tex_stage_mask, char* out, size_t cap) {
  // Minimal synthetic HLSL pixel shader for the fixed-function texture pipeline.
  // Stage 0 modulates diffuse color by texture 0 when present.
  char buf[1024];
  int n = 0;
  if (tex_stage_mask & 1u) {
    n = snprintf(buf, sizeof(buf),
      "Texture2D t0 : register(t0);\n"
      "SamplerState s0 : register(s0);\n"
      "float4 main(float4 color : COLOR0, float2 tex : TEXCOORD0) : SV_TARGET {\n"
      "  return color * t0.Sample(s0, tex);\n"
      "}\n");
  } else {
    n = snprintf(buf, sizeof(buf),
      "float4 main(float4 color : COLOR0) : SV_TARGET {\n"
      "  return color;\n"
      "}\n");
  }
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
  size_t to_copy = (size_t)n;
  if (to_copy + 1 > cap) to_copy = cap ? cap - 1 : 0;
  if (out && cap) {
    memcpy(out, buf, to_copy);
    out[to_copy] = '\0';
  }
  return (size_t)n;
}

size_t trt_d3d9_generate_ffp_vs_lit(u32 fvf, char* out, size_t cap) {
  // Synthetic HLSL vertex shader with a single directional light (FFP lighting).
  (void)fvf;
  const char* src =
    "struct VS_IN { float4 pos : POSITION; float3 nrm : NORMAL; float4 col : COLOR0; float2 tex : TEXCOORD0; };\n"
    "struct VS_OUT { float4 pos : SV_POSITION; float4 col : COLOR0; float2 tex : TEXCOORD0; };\n"
    "cbuffer cb0 : register(b0) { float4x4 wvp; float3 lightDir; float3 lightCol; float3 amb; };\n"
    "VS_OUT main(VS_IN i) {\n"
    "  VS_OUT o;\n"
    "  o.pos = mul(i.pos, wvp);\n"
    "  float ndl = saturate(dot(normalize(i.nrm), normalize(lightDir)));\n"
    "  o.col = float4(i.col.rgb * (amb + lightCol * ndl), i.col.a);\n"
    "  o.tex = i.tex;\n"
    "  return o;\n"
    "}\n";
  size_t len = strlen(src);
  size_t to_copy = len;
  if (to_copy + 1 > cap) to_copy = cap ? cap - 1 : 0;
  if (out && cap) {
    memcpy(out, src, to_copy);
    out[to_copy] = '\0';
  }
  return len;
}
