// bridge_d3dx9_surface.cpp -- D3DX9 cube/volume/surface load+save,
// texture shaders (TX fill), normal maps, SH cube projection and the
// FVF/declaration helpers.  Worker 4 of the remaining-93 batch (35
// functions).
//
// Ported from Wine 12.0-rc1 (commit 42c95e6,
// https://github.com/wine-mirror/wine)
//   dlls/d3dx9_36/texture.c   (CreateCube/VolumeTextureFromFile*,
//                              D3DXSHProjectCubeMap, mip-filter and
//                              alpha-replacement rules)
//   dlls/d3dx9_36/surface.c   (LoadSurfaceFrom*, SaveSurfaceToFileW,
//                              staging for un-lockable surfaces)
//   dlls/d3dx9_36/volume.c    (LoadVolumeFrom*, SaveVolumeToFile*)
//   dlls/d3dx9_36/shader.c    (D3DXCreateTextureShader, Fill*TX)
//   dlls/d3dx9_36/preshader.c (the TX_1 preshader VM: CLIT/FXLC/CTAB
//                              parsing and the preshader opcodes)
//   dlls/d3dx9_36/mesh.c      (D3DXFVFFromDeclarator, GetDeclLength,
//                              GetDeclVertexSize, GetFVFVertexSize)
//   dlls/d3dx9_36/d3dx_helpers.c (filter validation, direct-copy rule,
//                              colour-key and sRGB conversion rules,
//                              non-DDS saves keep only slice 0)
// Wine leaves D3DXComputeNormalMap and D3DXFillVolumeTextureTX as
// stubs and every ID3DXTextureShader constant setter E_NOTIMPL; those
// are implemented here for real (central-difference height normals,
// the same preshader evaluation as the 2D/cube TX fills, and CTAB
// constant storage the VM actually reads).
//
// Tiramisu adaptation: file/resource reads go through the bridge VFS
// and .rsrc surface, images decode locally (DDS incl. cube/volume/
// mips/DX10, BMP/DIB, TGA, PPM/PFM) or through bridge_img.cpp
// (PNG/JPG/...), and every pixel transfer runs through one filtered
// blit (NONE/POINT/LINEAR/TRIANGLE/BOX, mirror flags, colour key,
// sRGB in/out, format conversion incl. DXT1-5 decode+encode) into
// the COM objects bridge_d3d9.cpp creates.  Mip levels are loaded
// highest-first: the d3d9 bridge shares one CPU copy across levels
// and faces, so this leaves level 0 resident after the load while
// each unlock still uploads the right level to the host.
//
// SPDX-License-Identifier: LGPL-2.1-or-later (Wine portions)

#include "trt.h"
#include "bridge_res.h"
#include "bridge_d3d9.h"
#include "bridge_img.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <utility>
#include <vector>

extern "C" {

// ---- functions defined in bridge_d3dx9.cpp ----
int TRT_GUEST_ABI dx_CreateBuffer(u32 bytes, void** pp_buffer);
using dxs_fill2d_fn = void (TRT_GUEST_ABI*)(float*, const float*,
                                            const float*, void*);
using dxs_fill3d_fn = void (TRT_GUEST_ABI*)(float*, const float*,
                                            const float*, void*);
int TRT_GUEST_ABI dx_FillTexture(void* tex, dxs_fill2d_fn fn, void* data);
int TRT_GUEST_ABI dx_FillCubeTexture(void* tex, dxs_fill3d_fn fn, void* data);
int TRT_GUEST_ABI dx_FillVolumeTexture(void* tex, dxs_fill3d_fn fn,
                                       void* data);

// ---- functions defined in bridge_d3dx9_io.cpp ----
u32 TRT_GUEST_ABI dx_GetShaderSize(const u32* byte_code);

// ---- functions defined in bridge_d3dx9_full.cpp ----
float* TRT_GUEST_ABI dx_SHEvalDirection(float* out, u32 order,
                                        const float* dir);
float* TRT_GUEST_ABI dx_SHScale(float* out, u32 order, const float* a,
                                const float scale);

// ---- file reads (bridge_d3dx.cpp) ----
u8* read_guest_file_utf8(const char* path, u32* size);
u8* read_guest_file_utf16(const u16* path, u32* size);

// ---- COM vtables (bridge_d3d9.cpp), for object-kind checks ----
extern const void* g_tex9_vtbl[22];
extern const void* g_cube9_vtbl[22];
extern const void* g_voltex9_vtbl[22];
extern const void* g_surf9_vtbl[17];
extern const void* g_offscreen_surf9_vtbl[17];
extern const void* g_vol9_vtbl[11];

}  // extern "C"

namespace {

constexpr int k_ok = 0;
constexpr int k_e_fail = (int)0x80004005u;
constexpr int k_e_notimpl = (int)0x80004001u;
constexpr int k_e_invalidarg = (int)0x80070057u;
constexpr int k_e_outofmemory = (int)0x8007000eu;
constexpr int k_d3derr_invalidcall = (int)0x8876086cu;
constexpr int k_d3dxerr_invaliddata = (int)0x88760b59u;

constexpr u32 k_default = 0xffffffffu;        // D3DX_DEFAULT
constexpr u32 k_default_nonpow2 = 0xfffffffeu;
constexpr u32 k_from_file = 0xfffffffdu;  // D3DX_FROM_FILE / D3DFMT_FROM_FILE

// D3DX filter flags (d3dx9tex.h)
constexpr u32 k_filter_none = 1;
constexpr u32 k_filter_point = 2;
constexpr u32 k_filter_linear = 3;  // (the 2-tap case in axis_taps)
constexpr u32 k_filter_triangle = 4;
constexpr u32 k_filter_box = 5;
constexpr u32 k_filter_mirror_u = 0x00010000u;
constexpr u32 k_filter_mirror_v = 0x00020000u;
constexpr u32 k_filter_mirror_w = 0x00040000u;
constexpr u32 k_filter_dither = 0x00080000u;
constexpr u32 k_filter_srgb_in = 0x00200000u;
constexpr u32 k_filter_srgb_out = 0x00400000u;
constexpr u32 k_filter_invalid_bits = 0xff80fff8u;

// D3DFORMAT values used below (d3d9types.h)
constexpr u32 k_fmt_dxt1 = 0x31545844u;
constexpr u32 k_fmt_dxt2 = 0x32545844u;
constexpr u32 k_fmt_dxt3 = 0x33545844u;
constexpr u32 k_fmt_dxt4 = 0x34545844u;
constexpr u32 k_fmt_dxt5 = 0x35545844u;

struct rect_i {
  i32 l, t, r, b;
};
struct box_u {  // D3DBOX
  u32 l, t, r, b, f, back;
};
struct image_info {  // D3DXIMAGE_INFO, 28 bytes
  u32 width, height, depth, mip_levels, format, resource_type, file_format;
};
struct locked_rect {  // D3DLOCKED_RECT (x64: bits at +8)
  i32 pitch;
  i32 pad;
  void* bits;
};
struct locked_box {  // D3DLOCKED_BOX
  i32 row_pitch;
  i32 slice_pitch;
  void* bits;
};
struct surface_desc {
  u32 format, type, usage, pool, ms_type, ms_quality, width, height;
};
struct volume_desc {
  u32 format, type, usage, pool, width, height, depth;
};

u32 rd32(const u8* p) {
  u32 v;
  memcpy(&v, p, 4);
  return v;
}
u16 rd16(const u8* p) {
  u16 v;
  memcpy(&v, p, 2);
  return v;
}
void wr32(u8* p, u32 v) { memcpy(p, &v, 4); }
void wr16(u8* p, u16 v) { memcpy(p, &v, 2); }
float clampf(float v, float lo, float hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}
u32 quant(float v, u32 levels) {  // 0..1 -> 0..levels, rounded
  return (u32)(clampf(v, 0.0f, 1.0f) * (float)levels + 0.5f);
}
u32 mip_dim(u32 v, u32 level) {
  const u32 d = level >= 32 ? 0 : (v >> level);
  return d ? d : 1;
}
u32 full_mip_count(u32 w, u32 h, u32 d) {
  u32 m = w > h ? w : h;
  if (d > m) m = d;
  u32 n = 1;
  while (m > 1) {
    m >>= 1;
    ++n;
  }
  return n;
}
u32 make_pow2(u32 num) {  // Wine d3dx9_private.h
  u32 p = 1;
  while (p < num && p < 0x80000000u) p <<= 1;
  return num ? p : 1;
}

// Wine d3dx_helpers.c d3dx_validate_filter + d3dx9_handle_load_filter.
int handle_load_filter(u32* filter) {
  if (*filter == k_default) *filter = k_filter_triangle | k_filter_dither;
  if ((*filter & k_filter_invalid_bits) || !(*filter & 0x7u) ||
      ((*filter & 0x7u) > k_filter_box))
    return k_d3derr_invalidcall;
  return k_ok;
}
// Wine texture.c d3dx9_get_mip_filter_value.
u32 mip_filter_value(u32 mip_filter, u32* skip_levels) {
  u32 filter = (mip_filter == k_default)
                   ? k_filter_box
                   : mip_filter & ~k_filter_invalid_bits;
  *skip_levels = mip_filter != k_default ? mip_filter >> 26 : 0;
  *skip_levels &= 0x1fu;
  if (!(filter & 0x7u) || (filter & 0x7u) > k_filter_box)
    filter = (filter & 0x007f0000u) | k_filter_box;
  return filter;
}

// ---------------------------------------------------------------------------
// Pixel formats.  A decoded texel is float RGBA: unorm channels in
// [0,1], float formats unclamped, signed bump formats (V8U8 family)
// in [-1,1] on R/G(/B).  Palettes are PALETTEENTRY arrays (R,G,B,flags).
// ---------------------------------------------------------------------------
bool is_dxt(u32 fmt) {
  return fmt == k_fmt_dxt1 || fmt == k_fmt_dxt2 || fmt == k_fmt_dxt3 ||
         fmt == k_fmt_dxt4 || fmt == k_fmt_dxt5;
}
u32 dxt_block_bytes(u32 fmt) { return fmt == k_fmt_dxt1 ? 8 : 16; }
u32 format_bpp(u32 fmt) {  // 0 = compressed or unsupported
  switch (fmt) {
    case 27: case 28: case 41: case 50: case 52: return 1;
    case 23: case 24: case 25: case 26: case 29: case 30: case 40:
    case 51: case 60: case 61: case 81: case 111:
      return 2;
    case 20: return 3;
    case 21: case 22: case 31: case 32: case 33: case 34: case 35:
    case 62: case 63: case 64: case 67: case 112: case 114: case 117:
      return 4;
    case 36: case 110: case 113: case 115: return 8;
    case 116: return 16;
    default: return 0;
  }
}
bool format_known(u32 fmt) { return is_dxt(fmt) || format_bpp(fmt) != 0; }
bool format_has_alpha(u32 fmt) {
  switch (fmt) {
    case 20: case 22: case 23: case 24: case 27: case 30: case 33:
    case 34: case 41: case 50: case 60: case 61: case 62: case 64:
    case 81: case 111: case 112: case 114: case 115:
      return false;
    default:
      return true;
  }
}
bool format_is_index(u32 fmt) { return fmt == 40 || fmt == 41; }
u32 format_row_bytes(u32 fmt, u32 w) {
  if (is_dxt(fmt)) return ((w + 3) / 4) * dxt_block_bytes(fmt);
  return w * format_bpp(fmt);
}

float half_to_float(u16 h) {
  const u32 sign = (u32)(h & 0x8000u) << 16;
  u32 exp = (h >> 10) & 0x1fu;
  u32 frac = h & 0x3ffu;
  u32 bits;
  if (exp == 0) {
    if (!frac) {
      bits = sign;
    } else {  // subnormal
      exp = 1;
      while (!(frac & 0x400u)) {
        frac <<= 1;
        --exp;
      }
      frac &= 0x3ffu;
      bits = sign | ((exp + 112) << 23) | (frac << 13);
    }
  } else if (exp == 31) {
    bits = sign | 0x7f800000u | (frac << 13);
  } else {
    bits = sign | ((exp + 112) << 23) | (frac << 13);
  }
  float f;
  memcpy(&f, &bits, 4);
  return f;
}
u16 float_to_half(float f) {
  u32 bits;
  memcpy(&bits, &f, 4);
  const u32 sign = (bits >> 16) & 0x8000u;
  const i32 exp = (i32)((bits >> 23) & 0xffu) - 112;
  u32 frac = bits & 0x7fffffu;
  if (exp >= 31) return (u16)(sign | 0x7c00u | (frac ? 0x200u : 0u));
  if (exp <= 0) {
    if (exp < -10) return (u16)sign;
    frac |= 0x800000u;
    const u32 shift = (u32)(14 - exp);
    u32 h = frac >> shift;
    if ((frac >> (shift - 1)) & 1u) ++h;
    return (u16)(sign | h);
  }
  u32 h = sign | ((u32)exp << 10) | (frac >> 13);
  if (frac & 0x1000u) ++h;
  return (u16)h;
}

// One uncompressed texel -> RGBA.  Returns false for DXT/unknown.
bool read_texel(u32 fmt, const u8* p, const u8* palette, float out[4]) {
  out[0] = out[1] = out[2] = 0.0f;
  out[3] = 1.0f;
  switch (fmt) {
    case 21: case 22:  // A8/X8R8G8B8: memory B,G,R,A
      out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f;
      if (fmt == 21) out[3] = p[3] / 255.0f;
      return true;
    case 32: case 33:  // A8/X8B8G8R8: memory R,G,B,A
      out[0] = p[0] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[2] / 255.0f;
      if (fmt == 32) out[3] = p[3] / 255.0f;
      return true;
    case 20:  // R8G8B8: memory B,G,R
      out[0] = p[2] / 255.0f; out[1] = p[1] / 255.0f; out[2] = p[0] / 255.0f;
      return true;
    case 23: {  // R5G6B5
      const u32 v = rd16(p);
      out[0] = ((v >> 11) & 31u) / 31.0f;
      out[1] = ((v >> 5) & 63u) / 63.0f;
      out[2] = (v & 31u) / 31.0f;
      return true;
    }
    case 24: case 25: {  // X1/A1R5G5B5
      const u32 v = rd16(p);
      out[0] = ((v >> 10) & 31u) / 31.0f;
      out[1] = ((v >> 5) & 31u) / 31.0f;
      out[2] = (v & 31u) / 31.0f;
      if (fmt == 25) out[3] = (v & 0x8000u) ? 1.0f : 0.0f;
      return true;
    }
    case 26: case 30: {  // A4/X4R4G4B4
      const u32 v = rd16(p);
      out[0] = ((v >> 8) & 15u) / 15.0f;
      out[1] = ((v >> 4) & 15u) / 15.0f;
      out[2] = (v & 15u) / 15.0f;
      if (fmt == 26) out[3] = ((v >> 12) & 15u) / 15.0f;
      return true;
    }
    case 27:  // R3G3B2
      out[0] = ((p[0] >> 5) & 7u) / 7.0f;
      out[1] = ((p[0] >> 2) & 7u) / 7.0f;
      out[2] = (p[0] & 3u) / 3.0f;
      return true;
    case 29: {  // A8R3G3B2
      const u32 v = rd16(p);
      out[0] = ((v >> 5) & 7u) / 7.0f;
      out[1] = ((v >> 2) & 7u) / 7.0f;
      out[2] = (v & 3u) / 3.0f;
      out[3] = ((v >> 8) & 0xffu) / 255.0f;
      return true;
    }
    case 28:  // A8
      out[0] = out[1] = out[2] = 1.0f;
      out[3] = p[0] / 255.0f;
      return true;
    case 31: case 35: {  // A2B10G10R10 / A2R10G10B10
      const u32 v = rd32(p);
      const float lo = (v & 0x3ffu) / 1023.0f;
      const float mid = ((v >> 10) & 0x3ffu) / 1023.0f;
      const float hi = ((v >> 20) & 0x3ffu) / 1023.0f;
      if (fmt == 31) { out[0] = lo; out[2] = hi; }
      else { out[0] = hi; out[2] = lo; }
      out[1] = mid;
      out[3] = ((v >> 30) & 3u) / 3.0f;
      return true;
    }
    case 34:  // G16R16
      out[0] = rd16(p) / 65535.0f;
      out[1] = rd16(p + 2) / 65535.0f;
      return true;
    case 36:  // A16B16G16R16: memory R,G,B,A
      for (int i = 0; i < 4; ++i) out[i] = rd16(p + 2 * i) / 65535.0f;
      return true;
    case 40: case 41: {  // A8P8 / P8
      const u32 idx = p[0];
      if (palette) {
        out[0] = palette[idx * 4 + 0] / 255.0f;
        out[1] = palette[idx * 4 + 1] / 255.0f;
        out[2] = palette[idx * 4 + 2] / 255.0f;
      } else {
        out[0] = out[1] = out[2] = idx / 255.0f;
      }
      if (fmt == 40) out[3] = p[1] / 255.0f;
      return true;
    }
    case 50:  // L8
      out[0] = out[1] = out[2] = p[0] / 255.0f;
      return true;
    case 51:  // A8L8
      out[0] = out[1] = out[2] = p[0] / 255.0f;
      out[3] = p[1] / 255.0f;
      return true;
    case 52: {  // A4L4
      const u32 v = p[0];
      out[0] = out[1] = out[2] = (v & 15u) / 15.0f;
      out[3] = ((v >> 4) & 15u) / 15.0f;
      return true;
    }
    case 81:  // L16
      out[0] = out[1] = out[2] = rd16(p) / 65535.0f;
      return true;
    case 60:  // V8U8 (signed)
      out[0] = (i32)(signed char)p[0] / 127.0f;
      out[1] = (i32)(signed char)p[1] / 127.0f;
      return true;
    case 61: {  // L6V5U5
      const u32 v = rd16(p);
      out[0] = ((i32)((v & 31u) << 27) >> 27) / 15.0f;
      out[1] = ((i32)(((v >> 5) & 31u) << 27) >> 27) / 15.0f;
      out[2] = ((v >> 10) & 63u) / 63.0f;
      return true;
    }
    case 62:  // X8L8V8U8
      out[0] = (i32)(signed char)p[0] / 127.0f;
      out[1] = (i32)(signed char)p[1] / 127.0f;
      out[2] = p[2] / 255.0f;
      return true;
    case 63:  // Q8W8V8U8
      out[0] = (i32)(signed char)p[0] / 127.0f;
      out[1] = (i32)(signed char)p[1] / 127.0f;
      out[2] = (i32)(signed char)p[2] / 127.0f;
      out[3] = (i32)(signed char)p[3] / 127.0f;
      return true;
    case 64:  // V16U16
      out[0] = (i16)rd16(p) / 32767.0f;
      out[1] = (i16)rd16(p + 2) / 32767.0f;
      return true;
    case 67: {  // A2W10V10U10 (signed 10-bit)
      const u32 v = rd32(p);
      out[0] = ((i32)((v & 0x3ffu) << 22) >> 22) / 511.0f;
      out[1] = ((i32)(((v >> 10) & 0x3ffu) << 22) >> 22) / 511.0f;
      out[2] = ((i32)(((v >> 20) & 0x3ffu) << 22) >> 22) / 511.0f;
      out[3] = ((v >> 30) & 3u) / 3.0f;
      return true;
    }
    case 110:  // Q16W16V16U16
      for (int i = 0; i < 4; ++i) out[i] = (i16)rd16(p + 2 * i) / 32767.0f;
      return true;
    case 117:  // CxV8U8: U,V plus computed Z in byte 2..3 area
      out[0] = (i32)(signed char)p[0] / 127.0f;
      out[1] = (i32)(signed char)p[1] / 127.0f;
      out[2] = p[2] / 255.0f;
      return true;
    case 111: out[0] = half_to_float(rd16(p)); return true;
    case 112:
      out[0] = half_to_float(rd16(p));
      out[1] = half_to_float(rd16(p + 2));
      return true;
    case 113:
      for (int i = 0; i < 4; ++i) out[i] = half_to_float(rd16(p + 2 * i));
      return true;
    case 114: memcpy(&out[0], p, 4); return true;
    case 115:
      memcpy(&out[0], p, 4);
      memcpy(&out[1], p + 4, 4);
      return true;
    case 116:
      for (int i = 0; i < 4; ++i) memcpy(&out[i], p + 4 * i, 4);
      return true;
    default:
      return false;
  }
}

i32 quant_signed(float v, i32 levels) {
  const float s = clampf(v, -1.0f, 1.0f) * (float)levels;
  return (i32)(s >= 0.0f ? s + 0.5f : s - 0.5f);
}
float luminance(const float c[4]) {
  return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
}
u32 nearest_palette_index(const u8* palette, const float c[4]) {
  u32 best = 0;
  float best_d = 1e30f;
  for (u32 i = 0; i < 256; ++i) {
    const float dr = palette[i * 4 + 0] / 255.0f - c[0];
    const float dg = palette[i * 4 + 1] / 255.0f - c[1];
    const float db = palette[i * 4 + 2] / 255.0f - c[2];
    const float d = dr * dr + dg * dg + db * db;
    if (d < best_d) {
      best_d = d;
      best = i;
    }
  }
  return best;
}

// RGBA -> one uncompressed texel.  Returns false for DXT/unknown.
bool write_texel(u32 fmt, u8* p, const u8* palette, const float c[4]) {
  switch (fmt) {
    case 21: case 22:
      p[0] = (u8)quant(c[2], 255); p[1] = (u8)quant(c[1], 255);
      p[2] = (u8)quant(c[0], 255);
      p[3] = fmt == 21 ? (u8)quant(c[3], 255) : 0xffu;
      return true;
    case 32: case 33:
      p[0] = (u8)quant(c[0], 255); p[1] = (u8)quant(c[1], 255);
      p[2] = (u8)quant(c[2], 255);
      p[3] = fmt == 32 ? (u8)quant(c[3], 255) : 0xffu;
      return true;
    case 20:
      p[0] = (u8)quant(c[2], 255); p[1] = (u8)quant(c[1], 255);
      p[2] = (u8)quant(c[0], 255);
      return true;
    case 23:
      wr16(p, (u16)((quant(c[0], 31) << 11) | (quant(c[1], 63) << 5) |
                    quant(c[2], 31)));
      return true;
    case 24: case 25:
      wr16(p, (u16)(((fmt == 24 || c[3] >= 0.5f) ? 0x8000u : 0u) |
                    (quant(c[0], 31) << 10) | (quant(c[1], 31) << 5) |
                    quant(c[2], 31)));
      return true;
    case 26: case 30:
      wr16(p, (u16)(((fmt == 26 ? quant(c[3], 15) : 15u) << 12) |
                    (quant(c[0], 15) << 8) | (quant(c[1], 15) << 4) |
                    quant(c[2], 15)));
      return true;
    case 27:
      p[0] = (u8)((quant(c[0], 7) << 5) | (quant(c[1], 7) << 2) |
                  quant(c[2], 3));
      return true;
    case 29:
      wr16(p, (u16)((quant(c[3], 255) << 8) | (quant(c[0], 7) << 5) |
                    (quant(c[1], 7) << 2) | quant(c[2], 3)));
      return true;
    case 28: p[0] = (u8)quant(c[3], 255); return true;
    case 31:
      wr32(p, (quant(c[3], 3) << 30) | (quant(c[2], 1023) << 20) |
                  (quant(c[1], 1023) << 10) | quant(c[0], 1023));
      return true;
    case 35:
      wr32(p, (quant(c[3], 3) << 30) | (quant(c[0], 1023) << 20) |
                  (quant(c[1], 1023) << 10) | quant(c[2], 1023));
      return true;
    case 34:
      wr16(p, (u16)quant(c[0], 65535));
      wr16(p + 2, (u16)quant(c[1], 65535));
      return true;
    case 36:
      for (int i = 0; i < 4; ++i) wr16(p + 2 * i, (u16)quant(c[i], 65535));
      return true;
    case 40: case 41:
      p[0] = palette ? (u8)nearest_palette_index(palette, c)
                     : (u8)quant(luminance(c), 255);
      if (fmt == 40) p[1] = (u8)quant(c[3], 255);
      return true;
    case 50: p[0] = (u8)quant(luminance(c), 255); return true;
    case 51:
      p[0] = (u8)quant(luminance(c), 255);
      p[1] = (u8)quant(c[3], 255);
      return true;
    case 52:
      p[0] = (u8)((quant(c[3], 15) << 4) | quant(luminance(c), 15));
      return true;
    case 81: wr16(p, (u16)quant(luminance(c), 65535)); return true;
    case 60:
      p[0] = (u8)quant_signed(c[0], 127);
      p[1] = (u8)quant_signed(c[1], 127);
      return true;
    case 61:
      wr16(p, (u16)((quant(c[2], 63) << 10) |
                    (((u32)quant_signed(c[1], 15)) & 31u) << 5 |
                    (((u32)quant_signed(c[0], 15)) & 31u)));
      return true;
    case 62:
      p[0] = (u8)quant_signed(c[0], 127);
      p[1] = (u8)quant_signed(c[1], 127);
      p[2] = (u8)quant(c[2], 255);
      p[3] = 0xffu;
      return true;
    case 63:
      for (int i = 0; i < 4; ++i) p[i] = (u8)quant_signed(c[i], 127);
      return true;
    case 64:
      wr16(p, (u16)quant_signed(c[0], 32767));
      wr16(p + 2, (u16)quant_signed(c[1], 32767));
      return true;
    case 67:
      wr32(p, (quant(c[3], 3) << 30) |
                  ((((u32)quant_signed(c[2], 511)) & 0x3ffu) << 20) |
                  ((((u32)quant_signed(c[1], 511)) & 0x3ffu) << 10) |
                  (((u32)quant_signed(c[0], 511)) & 0x3ffu));
      return true;
    case 110:
      for (int i = 0; i < 4; ++i)
        wr16(p + 2 * i, (u16)quant_signed(c[i], 32767));
      return true;
    case 117:
      p[0] = (u8)quant_signed(c[0], 127);
      p[1] = (u8)quant_signed(c[1], 127);
      p[2] = (u8)quant(c[2], 255);
      p[3] = 0;
      return true;
    case 111: wr16(p, float_to_half(c[0])); return true;
    case 112:
      wr16(p, float_to_half(c[0]));
      wr16(p + 2, float_to_half(c[1]));
      return true;
    case 113:
      for (int i = 0; i < 4; ++i) wr16(p + 2 * i, float_to_half(c[i]));
      return true;
    case 114: memcpy(p, &c[0], 4); return true;
    case 115:
      memcpy(p, &c[0], 4);
      memcpy(p + 4, &c[1], 4);
      return true;
    case 116:
      for (int i = 0; i < 4; ++i) memcpy(p + 4 * i, &c[i], 4);
      return true;
    default:
      return false;
  }
}

// ---- DXT1-5 (BC1/2/3) blocks ----
void bc_color(u16 v, float c[3]) {
  c[0] = ((v >> 11) & 31u) / 31.0f;
  c[1] = ((v >> 5) & 63u) / 63.0f;
  c[2] = (v & 31u) / 31.0f;
}
void decode_dxt_block(u32 fmt, const u8* b, float out[16][4]) {
  const u8* color = b + (fmt == k_fmt_dxt1 ? 0 : 8);
  const u16 e0 = rd16(color), e1 = rd16(color + 2);
  float pal[4][4];
  bc_color(e0, pal[0]);
  bc_color(e1, pal[1]);
  pal[0][3] = pal[1][3] = 1.0f;
  if (e0 > e1 || fmt != k_fmt_dxt1) {
    for (int i = 0; i < 3; ++i) {
      pal[2][i] = (2.0f * pal[0][i] + pal[1][i]) / 3.0f;
      pal[3][i] = (pal[0][i] + 2.0f * pal[1][i]) / 3.0f;
    }
    pal[2][3] = pal[3][3] = 1.0f;
  } else {
    for (int i = 0; i < 3; ++i) {
      pal[2][i] = (pal[0][i] + pal[1][i]) / 2.0f;
      pal[3][i] = 0.0f;
    }
    pal[2][3] = 1.0f;
    pal[3][3] = 0.0f;
  }
  const u32 indices = rd32(color + 4);
  for (int i = 0; i < 16; ++i)
    memcpy(out[i], pal[(indices >> (2 * i)) & 3u], sizeof(out[i]));
  if (fmt == k_fmt_dxt2 || fmt == k_fmt_dxt3) {
    for (int i = 0; i < 16; ++i)
      out[i][3] = ((b[i / 2] >> (4 * (i & 1))) & 15u) / 15.0f;
  } else if (fmt == k_fmt_dxt4 || fmt == k_fmt_dxt5) {
    float a[8];
    a[0] = b[0] / 255.0f;
    a[1] = b[1] / 255.0f;
    if (b[0] > b[1]) {
      for (int i = 1; i <= 6; ++i) a[1 + i] = ((7 - i) * a[0] + i * a[1]) / 7.0f;
    } else {
      for (int i = 1; i <= 4; ++i) a[1 + i] = ((5 - i) * a[0] + i * a[1]) / 5.0f;
      a[6] = 0.0f;
      a[7] = 1.0f;
    }
    u64 bits = 0;
    for (int i = 0; i < 6; ++i) bits |= (u64)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; ++i) out[i][3] = a[(bits >> (3 * i)) & 7u];
  }
  if (fmt == k_fmt_dxt2 || fmt == k_fmt_dxt4) {  // premultiplied
    for (int i = 0; i < 16; ++i)
      if (out[i][3] > 0.0f)
        for (int c = 0; c < 3; ++c) out[i][c] /= out[i][3];
  }
}
u16 bc_pack565(const float c[3]) {
  return (u16)((quant(c[0], 31) << 11) | (quant(c[1], 63) << 5) |
               quant(c[2], 31));
}
void encode_dxt_block(u32 fmt, const float in[16][4], u8* b) {
  float px[16][4];
  memcpy(px, in, sizeof(px));
  if (fmt == k_fmt_dxt2 || fmt == k_fmt_dxt4)
    for (int i = 0; i < 16; ++i)
      for (int c = 0; c < 3; ++c) px[i][c] *= clampf(px[i][3], 0.0f, 1.0f);
  bool punch = false;
  if (fmt == k_fmt_dxt1)
    for (int i = 0; i < 16; ++i) punch = punch || px[i][3] < 0.5f;
  // Colour bounding box over the opaque texels, inset like a real BC
  // encoder so the interpolated entries cover the block.
  float lo[3] = {1.0f, 1.0f, 1.0f}, hi[3] = {0.0f, 0.0f, 0.0f};
  bool any = false;
  for (int i = 0; i < 16; ++i) {
    if (punch && px[i][3] < 0.5f) continue;
    any = true;
    for (int c = 0; c < 3; ++c) {
      const float v = clampf(px[i][c], 0.0f, 1.0f);
      if (v < lo[c]) lo[c] = v;
      if (v > hi[c]) hi[c] = v;
    }
  }
  if (!any) {
    memset(b, 0, dxt_block_bytes(fmt));
    if (fmt == k_fmt_dxt1) wr32(b + 4, 0xffffffffu);
    return;
  }
  float e_lo[3], e_hi[3];
  for (int c = 0; c < 3; ++c) {
    e_lo[c] = clampf((lo[c] * 15.0f + hi[c]) / 16.0f, 0.0f, 1.0f);
    e_hi[c] = clampf((hi[c] * 15.0f + lo[c]) / 16.0f, 0.0f, 1.0f);
  }
  u16 e0 = bc_pack565(e_hi), e1 = bc_pack565(e_lo);
  if (!punch && e0 < e1) std::swap(e0, e1);
  if (punch && e0 > e1) std::swap(e0, e1);
  u8* color = b + (fmt == k_fmt_dxt1 ? 0 : 8);
  wr16(color, e0);
  wr16(color + 2, e1);
  float pal[4][3];
  bc_color(e0, pal[0]);
  bc_color(e1, pal[1]);
  if (punch) {
    for (int c = 0; c < 3; ++c) {
      pal[2][c] = (pal[0][c] + pal[1][c]) / 2.0f;
      pal[3][c] = 0.0f;
    }
  } else {
    for (int c = 0; c < 3; ++c) {
      pal[2][c] = (2.0f * pal[0][c] + pal[1][c]) / 3.0f;
      pal[3][c] = (pal[0][c] + 2.0f * pal[1][c]) / 3.0f;
    }
  }
  u32 indices = 0;
  for (int i = 0; i < 16; ++i) {
    u32 best = 3;
    if (!(punch && px[i][3] < 0.5f)) {
      float best_d = 1e30f;
      best = 0;
      for (u32 k = 0; k < (punch ? 3u : 4u); ++k) {
        float d = 0.0f;
        for (int c = 0; c < 3; ++c) {
          const float dd = pal[k][c] - clampf(px[i][c], 0.0f, 1.0f);
          d += dd * dd;
        }
        if (d < best_d) {
          best_d = d;
          best = k;
        }
      }
    }
    indices |= best << (2 * i);
  }
  wr32(color + 4, indices);
  if (fmt == k_fmt_dxt2 || fmt == k_fmt_dxt3) {
    for (int i = 0; i < 8; ++i)
      b[i] = (u8)(quant(px[2 * i][3], 15) | (quant(px[2 * i + 1][3], 15) << 4));
  } else if (fmt == k_fmt_dxt4 || fmt == k_fmt_dxt5) {
    float amin = 1.0f, amax = 0.0f;
    for (int i = 0; i < 16; ++i) {
      const float v = clampf(px[i][3], 0.0f, 1.0f);
      if (v < amin) amin = v;
      if (v > amax) amax = v;
    }
    b[0] = (u8)quant(amax, 255);
    b[1] = (u8)quant(amin, 255);
    if (b[0] == b[1] && b[0] < 255) ++b[0];  // keep the 7-step ramp
    float a[8];
    a[0] = b[0] / 255.0f;
    a[1] = b[1] / 255.0f;
    for (int i = 1; i <= 6; ++i) a[1 + i] = ((7 - i) * a[0] + i * a[1]) / 7.0f;
    u64 bits = 0;
    for (int i = 0; i < 16; ++i) {
      u32 best = 0;
      float best_d = 1e30f;
      for (u32 k = 0; k < 8; ++k) {
        const float d = fabsf(a[k] - clampf(px[i][3], 0.0f, 1.0f));
        if (d < best_d) {
          best_d = d;
          best = k;
        }
      }
      bits |= (u64)best << (3 * i);
    }
    for (int i = 0; i < 6; ++i) b[2 + i] = (u8)(bits >> (8 * i));
  }
}

// A rectangular window into a (possibly compressed) pixel store.
struct pix_view {
  u8* data = nullptr;  // start of the whole store
  u32 fmt = 21;
  i64 row_pitch = 0;
  i64 slice_pitch = 0;
  u32 ox = 0, oy = 0, oz = 0;  // window origin, in texels
  u32 w = 0, h = 0, d = 1;
  const u8* palette = nullptr;
};

void view_read(const pix_view& v, u32 x, u32 y, u32 z, float out[4]) {
  const u32 ax = v.ox + x, ay = v.oy + y;
  u8* slice = v.data + v.slice_pitch * (i64)(v.oz + z);
  if (is_dxt(v.fmt)) {
    const u8* block = slice + v.row_pitch * (i64)(ay / 4) +
                      (i64)(ax / 4) * dxt_block_bytes(v.fmt);
    float px[16][4];
    decode_dxt_block(v.fmt, block, px);
    memcpy(out, px[(ay % 4) * 4 + (ax % 4)], sizeof(float) * 4);
    return;
  }
  read_texel(v.fmt, slice + v.row_pitch * (i64)ay + (i64)ax * format_bpp(v.fmt),
             v.palette, out);
}
void view_write(const pix_view& v, u32 x, u32 y, u32 z, const float c[4]) {
  const u32 ax = v.ox + x, ay = v.oy + y;
  u8* slice = v.data + v.slice_pitch * (i64)(v.oz + z);
  write_texel(v.fmt,
              slice + v.row_pitch * (i64)ay + (i64)ax * format_bpp(v.fmt),
              v.palette, c);
}

float srgb_to_linear(float v) {
  v = clampf(v, 0.0f, 1.0f);
  return v <= 0.04045f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
}
float linear_to_srgb(float v) {
  v = clampf(v, 0.0f, 1.0f);
  return v <= 0.0031308f ? v * 12.92f
                         : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}

// Colour key (Wine d3dx_helpers.c d3dx_init_color_key/check_color_key):
// a source texel matching the D3DCOLOR on every channel the source
// format carries becomes transparent black.
bool color_key_match(u32 fmt, const float c[4], u32 key) {
  const float k[4] = {((key >> 16) & 0xffu) / 255.0f,
                      ((key >> 8) & 0xffu) / 255.0f, (key & 0xffu) / 255.0f,
                      ((key >> 24) & 0xffu) / 255.0f};
  for (int i = 0; i < 3; ++i)
    if (fabsf(clampf(c[i], 0.0f, 1.0f) - k[i]) > 0.5f / 255.0f) return false;
  if (format_has_alpha(fmt) &&
      fabsf(clampf(c[3], 0.0f, 1.0f) - k[3]) > 0.5f / 255.0f)
    return false;
  return true;
}

struct tap {
  i32 idx;
  float w;
};
i32 map_index(i32 i, u32 n, bool mirror) {
  if (!mirror) return i < 0 ? 0 : (i >= (i32)n ? (i32)n - 1 : i);
  if (n == 1) return 0;
  const i32 period = 2 * (i32)n - 2;
  i32 m = i % period;
  if (m < 0) m += period;
  return m < (i32)n ? m : period - m;
}
// Filter taps for destination texel i of dn, from sn source texels.
void axis_taps(u32 filter, u32 i, u32 dn, u32 sn, bool mirror,
               std::vector<tap>* out) {
  out->clear();
  const float scale = (float)sn / (float)dn;
  if (filter == k_filter_point || sn == dn) {
    const i32 s = sn == dn ? (i32)i
                           : (i32)((i + 0.5f) * scale);
    out->push_back({map_index(s, sn, mirror), 1.0f});
    return;
  }
  if (filter == k_filter_box) {
    const float lo = i * scale, hi = (i + 1) * scale;
    for (i32 s = (i32)floorf(lo); s < (i32)ceilf(hi); ++s) {
      const float a = lo > (float)s ? lo : (float)s;
      const float b = hi < (float)(s + 1) ? hi : (float)(s + 1);
      if (b > a) out->push_back({map_index(s, sn, mirror), (b - a) / scale});
    }
    if (out->empty()) out->push_back({map_index((i32)lo, sn, mirror), 1.0f});
    return;
  }
  // LINEAR (2 taps) and TRIANGLE (support widened when shrinking).
  const float center = (i + 0.5f) * scale - 0.5f;
  const float support =
      filter == k_filter_triangle && scale > 1.0f ? scale : 1.0f;
  (void)k_filter_linear;
  float total = 0.0f;
  for (i32 s = (i32)ceilf(center - support); s <= (i32)floorf(center + support);
       ++s) {
    const float w = 1.0f - fabsf((float)s - center) / support;
    if (w > 0.0f) {
      out->push_back({map_index(s, sn, mirror), w});
      total += w;
    }
  }
  if (out->empty() || total <= 0.0f) {
    out->clear();
    out->push_back({map_index((i32)(center + 0.5f), sn, mirror), 1.0f});
    return;
  }
  for (tap& t : *out) t.w /= total;
}

// The one pixel transfer everything below uses (Wine
// d3dx_load_pixels_from_pixels): byte copy when format, size and
// alignment all match and no key/conversion is in play, otherwise a
// filtered, format-converting resample.  FILTER_NONE copies the
// overlapping texels 1:1.  Dither bits are accepted; texels are
// rounded, not dithered.
int blit_pixels(const pix_view& src, const pix_view& dst, u32 filter_flags,
                u32 color_key) {
  if (!format_known(src.fmt) || !format_known(dst.fmt)) return k_e_notimpl;
  if (!src.data || !dst.data || !src.w || !src.h || !src.d || !dst.w ||
      !dst.h || !dst.d)
    return k_d3derr_invalidcall;
  const u32 filter = filter_flags & 0x7u;
  // Wine: sRGB conversion only when exactly one direction is asked for.
  const bool srgb_in = (filter_flags & k_filter_srgb_in) &&
                       !(filter_flags & k_filter_srgb_out);
  const bool srgb_out = (filter_flags & k_filter_srgb_out) &&
                        !(filter_flags & k_filter_srgb_in);
  const bool block_aligned =
      !is_dxt(src.fmt) || ((src.ox % 4) == 0 && (src.oy % 4) == 0 &&
                           (dst.ox % 4) == 0 && (dst.oy % 4) == 0);
  if (src.fmt == dst.fmt && src.w == dst.w && src.h == dst.h &&
      src.d == dst.d && !color_key && !srgb_in && !srgb_out &&
      block_aligned && src.palette == dst.palette) {
    const u32 rows = is_dxt(src.fmt) ? (src.h + 3) / 4 : src.h;
    const u32 row_bytes = format_row_bytes(src.fmt, src.w);
    for (u32 z = 0; z < src.d; ++z) {
      for (u32 y = 0; y < rows; ++y) {
        const u32 sy = is_dxt(src.fmt) ? src.oy / 4 + y : src.oy + y;
        const u32 dy = is_dxt(dst.fmt) ? dst.oy / 4 + y : dst.oy + y;
        const i64 sx = is_dxt(src.fmt)
                           ? (i64)(src.ox / 4) * dxt_block_bytes(src.fmt)
                           : (i64)src.ox * format_bpp(src.fmt);
        const i64 dx = is_dxt(dst.fmt)
                           ? (i64)(dst.ox / 4) * dxt_block_bytes(dst.fmt)
                           : (i64)dst.ox * format_bpp(dst.fmt);
        memcpy(dst.data + dst.slice_pitch * (i64)(dst.oz + z) +
                   dst.row_pitch * (i64)dy + dx,
               src.data + src.slice_pitch * (i64)(src.oz + z) +
                   src.row_pitch * (i64)sy + sx,
               row_bytes);
      }
    }
    return k_ok;
  }

  auto fetch = [&](u32 x, u32 y, u32 z, float c[4]) {
    view_read(src, x, y, z, c);
    if (color_key && color_key_match(src.fmt, c, color_key)) {
      c[0] = c[1] = c[2] = c[3] = 0.0f;
      return;
    }
    if (srgb_in)
      for (int i = 0; i < 3; ++i) c[i] = srgb_to_linear(c[i]);
  };
  auto sample = [&](u32 x, u32 y, u32 z, float c[4]) {
    c[0] = c[1] = c[2] = c[3] = 0.0f;
    if (filter == k_filter_none) {
      fetch(x, y, z, c);
    } else {
      std::vector<tap> tx, ty, tz;
      axis_taps(filter, x, dst.w, src.w, (filter_flags & k_filter_mirror_u) != 0,
                &tx);
      axis_taps(filter, y, dst.h, src.h, (filter_flags & k_filter_mirror_v) != 0,
                &ty);
      axis_taps(filter, z, dst.d, src.d, (filter_flags & k_filter_mirror_w) != 0,
                &tz);
      for (const tap& a : tz)
        for (const tap& b : ty)
          for (const tap& t : tx) {
            float s[4];
            fetch((u32)t.idx, (u32)b.idx, (u32)a.idx, s);
            const float w = t.w * b.w * a.w;
            for (int i = 0; i < 4; ++i) c[i] += s[i] * w;
          }
    }
    if (srgb_out)
      for (int i = 0; i < 3; ++i) c[i] = linear_to_srgb(c[i]);
  };

  const u32 ew = filter == k_filter_none ? (src.w < dst.w ? src.w : dst.w) : dst.w;
  const u32 eh = filter == k_filter_none ? (src.h < dst.h ? src.h : dst.h) : dst.h;
  const u32 ed = filter == k_filter_none ? (src.d < dst.d ? src.d : dst.d) : dst.d;
  if (!is_dxt(dst.fmt)) {
    for (u32 z = 0; z < ed; ++z)
      for (u32 y = 0; y < eh; ++y)
        for (u32 x = 0; x < ew; ++x) {
          float c[4];
          sample(x, y, z, c);
          view_write(dst, x, y, z, c);
        }
    return k_ok;
  }
  // Compressed destination: re-encode every block the window touches,
  // preserving the texels outside the window.
  for (u32 z = 0; z < ed; ++z) {
    const u32 bx0 = dst.ox / 4, by0 = dst.oy / 4;
    const u32 bx1 = (dst.ox + ew + 3) / 4, by1 = (dst.oy + eh + 3) / 4;
    for (u32 by = by0; by < by1; ++by) {
      for (u32 bx = bx0; bx < bx1; ++bx) {
        u8* block = dst.data + dst.slice_pitch * (i64)(dst.oz + z) +
                    dst.row_pitch * (i64)by +
                    (i64)bx * dxt_block_bytes(dst.fmt);
        float px[16][4];
        decode_dxt_block(dst.fmt, block, px);
        for (u32 j = 0; j < 4; ++j) {
          for (u32 i = 0; i < 4; ++i) {
            const u32 ax = bx * 4 + i, ay = by * 4 + j;
            if (ax >= dst.ox && ax < dst.ox + ew && ay >= dst.oy &&
                ay < dst.oy + eh)
              sample(ax - dst.ox, ay - dst.oy, z, px[j * 4 + i]);
          }
        }
        encode_dxt_block(dst.fmt, px, block);
      }
    }
  }
  return k_ok;
}

// ---------------------------------------------------------------------------
// Image containers
// ---------------------------------------------------------------------------
struct sub_image {
  const u8* data = nullptr;
  u32 row_pitch = 0, slice_pitch = 0, w = 0, h = 0, d = 1;
};
struct decoded_image {
  u32 w = 0, h = 0, depth = 1, mips = 1;
  u32 fmt = 21;       // format of the pixel data below
  u32 info_fmt = 21;  // format reported in D3DXIMAGE_INFO
  u32 resource_type = 3;  // D3DRTYPE_TEXTURE/VOLUMETEXTURE/CUBETEXTURE
  u32 file_format = 4;    // D3DXIMAGE_FILEFORMAT
  bool cube = false;
  bool face_present[6] = {true, false, false, false, false, false};
  // subs[face * mips + level]; volume/2D use face 0 only.
  std::vector<sub_image> subs;
  std::vector<u8> owned;      // decoded pixels, when not a file view
  std::vector<u8> palette;    // 256 PALETTEENTRYs, when indexed
  const sub_image& sub(u32 face, u32 level) const {
    return subs[(size_t)face * mips + level];
  }
};

u32 dds_format_from_masks(u32 flags, u32 bits, u32 r, u32 g, u32 b, u32 a) {
  if (flags & 0x20u) return 41;              // DDPF_PALETTEINDEXED8
  if (flags & 0x2u) return bits == 8 ? 28 : 0;  // DDPF_ALPHA
  if (flags & 0x20000u) {                    // DDPF_LUMINANCE
    if (bits == 8) return 50;
    if (bits == 16) return a ? 51 : 81;
    return 0;
  }
  if (flags & 0x80000u) {  // DDPF_BUMPDUDV
    if (bits == 16) return 60;
    if (bits == 32) return a ? 63 : 62;
    return 0;
  }
  struct entry {
    u32 bits, r, g, b, a, fmt;
  };
  static const entry k_table[] = {
      {32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000, 21},
      {32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0, 22},
      {32, 0x000000ff, 0x0000ff00, 0x00ff0000, 0xff000000, 32},
      {32, 0x000000ff, 0x0000ff00, 0x00ff0000, 0, 33},
      {32, 0x3ff00000, 0x000ffc00, 0x000003ff, 0xc0000000, 35},
      {32, 0x000003ff, 0x000ffc00, 0x3ff00000, 0xc0000000, 31},
      {32, 0x0000ffff, 0xffff0000, 0, 0, 34},
      {24, 0x00ff0000, 0x0000ff00, 0x000000ff, 0, 20},
      {16, 0xf800, 0x07e0, 0x001f, 0, 23},
      {16, 0x7c00, 0x03e0, 0x001f, 0, 24},
      {16, 0x7c00, 0x03e0, 0x001f, 0x8000, 25},
      {16, 0x0f00, 0x00f0, 0x000f, 0xf000, 26},
      {16, 0x0f00, 0x00f0, 0x000f, 0, 30},
      {16, 0x00e0, 0x001c, 0x0003, 0xff00, 29},
      {8, 0xe0, 0x1c, 0x03, 0, 27},
  };
  for (const entry& e : k_table)
    if (e.bits == bits && e.r == r && e.g == g && e.b == b && e.a == a)
      return e.fmt;
  return 0;
}

int decode_dds(const u8* d, u32 bytes, decoded_image* img) {
  if (bytes < 128 || memcmp(d, "DDS ", 4) != 0) return k_d3dxerr_invaliddata;
  const u32 header_flags = rd32(d + 8);
  img->h = rd32(d + 12);
  img->w = rd32(d + 16);
  const u32 pitch_or_linear = rd32(d + 20);
  const u32 depth = rd32(d + 24);
  img->mips = rd32(d + 28);
  if (!img->mips) img->mips = 1;
  const u32 pf_flags = rd32(d + 80);
  const u32 fourcc = rd32(d + 84);
  const u32 bit_count = rd32(d + 88);
  const u32 caps2 = rd32(d + 112);
  if (!img->w || !img->h || img->w > 32768 || img->h > 32768 || img->mips > 20)
    return k_d3dxerr_invaliddata;
  img->file_format = 4;  // D3DXIFF_DDS
  u32 offset = 128;
  bool volume = (caps2 & 0x200000u) != 0;  // DDSCAPS2_VOLUME
  img->cube = (caps2 & 0x200u) != 0;       // DDSCAPS2_CUBEMAP
  u32 fmt = 0;
  if ((pf_flags & 0x4u) && fourcc == 0x30315844u) {  // "DX10"
    if (bytes < 148) return k_d3dxerr_invaliddata;
    const u32 dxgi = rd32(d + 128);
    const u32 dimension = rd32(d + 132);
    const u32 misc = rd32(d + 136);
    offset = 148;
    img->cube = (misc & 0x4u) != 0;
    volume = dimension == 4;  // D3D10_RESOURCE_DIMENSION_TEXTURE3D
    switch (dxgi) {
      case 2: fmt = 116; break;    // R32G32B32A32_FLOAT
      case 10: fmt = 113; break;   // R16G16B16A16_FLOAT
      case 11: fmt = 36; break;    // R16G16B16A16_UNORM
      case 24: fmt = 35; break;    // R10G10B10A2_UNORM (A2R10G10B10 order)
      case 28: case 29: fmt = 32; break;  // R8G8B8A8_UNORM(_SRGB)
      case 34: fmt = 112; break;   // R16G16_FLOAT
      case 35: fmt = 34; break;    // R16G16_UNORM
      case 41: fmt = 114; break;   // R32_FLOAT
      case 54: fmt = 111; break;   // R16_FLOAT
      case 56: fmt = 81; break;    // R16_UNORM
      case 61: fmt = 50; break;    // R8_UNORM
      case 65: fmt = 28; break;    // A8_UNORM
      case 71: case 72: fmt = k_fmt_dxt1; break;
      case 74: case 75: fmt = k_fmt_dxt3; break;
      case 77: case 78: fmt = k_fmt_dxt5; break;
      case 85: fmt = 23; break;    // B5G6R5_UNORM
      case 86: fmt = 25; break;    // B5G5R5A1_UNORM
      case 87: case 91: fmt = 21; break;  // B8G8R8A8_UNORM(_SRGB)
      case 88: case 93: fmt = 22; break;  // B8G8R8X8_UNORM(_SRGB)
      case 115: fmt = 26; break;   // B4G4R4A4_UNORM
      default: return k_e_notimpl;
    }
  } else if (pf_flags & 0x4u) {  // DDPF_FOURCC
    if (is_dxt(fourcc))
      fmt = fourcc;
    else if (fourcc == 34 || fourcc == 36 || fourcc == 64 || fourcc == 110 ||
             (fourcc >= 111 && fourcc <= 116))
      fmt = fourcc;  // numeric D3DFORMAT fourccs
    else
      return k_e_notimpl;
  } else {
    fmt = dds_format_from_masks(pf_flags, bit_count, rd32(d + 92), rd32(d + 96),
                                rd32(d + 100), rd32(d + 104));
    if (!fmt) return k_e_notimpl;
  }
  img->fmt = img->info_fmt = fmt;
  if (img->cube) {
    img->resource_type = 5;  // D3DRTYPE_CUBETEXTURE
    img->depth = 1;
    static const u32 k_face_bits[6] = {0x400, 0x800, 0x1000,
                                       0x2000, 0x4000, 0x8000};
    bool any_bit = false;
    for (int i = 0; i < 6; ++i) any_bit = any_bit || (caps2 & k_face_bits[i]);
    for (int i = 0; i < 6; ++i)
      img->face_present[i] = !any_bit || (caps2 & k_face_bits[i]) != 0;
  } else if (volume) {
    img->resource_type = 4;  // D3DRTYPE_VOLUMETEXTURE
    img->depth = depth ? depth : 1;
    if (img->depth > 8192) return k_d3dxerr_invaliddata;
  } else {
    img->resource_type = 3;
    img->depth = 1;
  }
  if (fmt == 41) {  // indexed DDS carries a 256-entry BGRA palette
    if ((u64)offset + 1024 > bytes) return k_d3dxerr_invaliddata;
    img->palette.assign(1024, 0);
    for (u32 i = 0; i < 256; ++i) {
      img->palette[i * 4 + 0] = d[offset + i * 4 + 2];
      img->palette[i * 4 + 1] = d[offset + i * 4 + 1];
      img->palette[i * 4 + 2] = d[offset + i * 4 + 0];
      img->palette[i * 4 + 3] = d[offset + i * 4 + 3];
    }
    offset += 1024;
  }
  const u32 faces = img->cube ? 6 : 1;
  img->subs.assign((size_t)faces * img->mips, sub_image{});
  u64 at = offset;
  for (u32 f = 0; f < faces; ++f) {
    if (img->cube && !img->face_present[f]) continue;
    for (u32 m = 0; m < img->mips; ++m) {
      sub_image s;
      s.w = mip_dim(img->w, m);
      s.h = mip_dim(img->h, m);
      s.d = volume ? mip_dim(img->depth, m) : 1;
      s.row_pitch = format_row_bytes(fmt, s.w);
      if (m == 0 && (header_flags & 0x8u) && !is_dxt(fmt) &&
          pitch_or_linear >= s.row_pitch)
        s.row_pitch = pitch_or_linear;  // DDSD_PITCH
      const u32 rows = is_dxt(fmt) ? (s.h + 3) / 4 : s.h;
      s.slice_pitch = s.row_pitch * rows;
      const u64 size = (u64)s.slice_pitch * s.d;
      if (at + size > bytes) return k_d3dxerr_invaliddata;
      s.data = d + at;
      img->subs[(size_t)f * img->mips + m] = s;
      at += size;
    }
  }
  return k_ok;
}

// BMP (with file header) and DIB (BITMAPINFOHEADER first, as RT_BITMAP
// resources carry).  Decoded to BGRA rows.
int decode_bmp(const u8* d, u32 bytes, decoded_image* img) {
  u32 info_at = 0, data_at = 0;
  bool dib = false;
  if (bytes >= 54 && d[0] == 'B' && d[1] == 'M') {
    data_at = rd32(d + 10);
    info_at = 14;
  } else if (bytes >= 40 && rd32(d) >= 40 && rd32(d) <= 124) {
    dib = true;
    info_at = 0;
  } else {
    return k_d3dxerr_invaliddata;
  }
  if ((u64)info_at + 40 > bytes) return k_d3dxerr_invaliddata;
  const u32 info_size = rd32(d + info_at);
  const i32 w32 = (i32)rd32(d + info_at + 4);
  const i32 h32 = (i32)rd32(d + info_at + 8);
  const u32 bpp = rd16(d + info_at + 14);
  const u32 compression = rd32(d + info_at + 16);
  u32 colors = rd32(d + info_at + 32);
  if (w32 <= 0 || !h32 || w32 > 32768 || (compression != 0 && compression != 3))
    return k_d3dxerr_invaliddata;
  if (bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return k_e_notimpl;
  img->w = (u32)w32;
  img->h = (u32)(h32 < 0 ? -h32 : h32);
  if (img->h > 32768) return k_d3dxerr_invaliddata;
  const u32 palette_at = info_at + info_size + (compression == 3 ? 12 : 0);
  if (bpp == 8) {
    if (!colors || colors > 256) colors = 256;
    if ((u64)palette_at + (u64)colors * 4 > bytes) return k_d3dxerr_invaliddata;
    img->palette.assign(1024, 0);
    for (u32 i = 0; i < colors; ++i) {
      img->palette[i * 4 + 0] = d[palette_at + i * 4 + 2];
      img->palette[i * 4 + 1] = d[palette_at + i * 4 + 1];
      img->palette[i * 4 + 2] = d[palette_at + i * 4 + 0];
      img->palette[i * 4 + 3] = 0xff;
    }
  }
  if (dib) data_at = palette_at + (bpp == 8 ? colors * 4 : 0);
  const u32 src_row = ((img->w * bpp + 31) / 32) * 4;
  if ((u64)data_at + (u64)src_row * img->h > bytes)
    return k_d3dxerr_invaliddata;
  img->owned.assign((size_t)img->w * img->h * 4, 0);
  for (u32 y = 0; y < img->h; ++y) {
    const u32 sy = h32 < 0 ? y : img->h - 1 - y;  // positive = bottom-up
    const u8* row = d + data_at + (size_t)sy * src_row;
    u8* out = img->owned.data() + (size_t)y * img->w * 4;
    for (u32 x = 0; x < img->w; ++x) {
      u8* px = out + x * 4;
      px[3] = 0xff;
      if (bpp == 32) {
        memcpy(px, row + x * 4, 4);
      } else if (bpp == 24) {
        memcpy(px, row + x * 3, 3);
      } else if (bpp == 16) {
        float c[4];
        read_texel(24, row + x * 2, nullptr, c);
        write_texel(21, px, nullptr, c);
      } else {
        const u8* e = &img->palette[(size_t)row[x] * 4];
        px[0] = e[2]; px[1] = e[1]; px[2] = e[0];
      }
    }
  }
  img->fmt = 21;
  img->info_fmt = bpp == 32 ? 21 : bpp == 8 ? 41 : 22;
  img->file_format = dib ? 6 : 0;  // D3DXIFF_DIB / BMP
  img->subs.assign(1, sub_image{img->owned.data(), img->w * 4,
                                img->w * 4 * img->h, img->w, img->h, 1});
  return k_ok;
}

int decode_tga(const u8* d, u32 bytes, decoded_image* img) {
  if (bytes < 18) return k_d3dxerr_invaliddata;
  const u32 type = d[2];
  if (type != 2 && type != 3 && type != 10 && type != 11)
    return k_d3dxerr_invaliddata;
  img->w = rd16(d + 12);
  img->h = rd16(d + 14);
  const u32 bpp = d[16];
  const u32 descriptor = d[17];
  if (!img->w || !img->h || (bpp != 8 && bpp != 24 && bpp != 32))
    return k_d3dxerr_invaliddata;
  const u32 src_bpp = bpp / 8;
  u64 at = 18ull + d[0];
  std::vector<u8> raw((size_t)img->w * img->h * src_bpp, 0);
  const u64 texels = (u64)img->w * img->h;
  if (type == 10 || type == 11) {  // RLE
    u64 done = 0;
    while (done < texels) {
      if (at >= bytes) return k_d3dxerr_invaliddata;
      const u32 head = d[at++];
      const u32 count = (head & 0x7fu) + 1;
      if (done + count > texels) return k_d3dxerr_invaliddata;
      if (head & 0x80u) {
        if (at + src_bpp > bytes) return k_d3dxerr_invaliddata;
        for (u32 i = 0; i < count; ++i)
          memcpy(raw.data() + (size_t)(done + i) * src_bpp, d + at, src_bpp);
        at += src_bpp;
      } else {
        if (at + (u64)count * src_bpp > bytes) return k_d3dxerr_invaliddata;
        memcpy(raw.data() + (size_t)done * src_bpp, d + at,
               (size_t)count * src_bpp);
        at += (u64)count * src_bpp;
      }
      done += count;
    }
  } else {
    if (at + texels * src_bpp > bytes) return k_d3dxerr_invaliddata;
    memcpy(raw.data(), d + at, raw.size());
  }
  img->owned.assign((size_t)texels * 4, 0);
  const bool top = (descriptor & 0x20u) != 0;
  const bool right = (descriptor & 0x10u) != 0;
  for (u32 y = 0; y < img->h; ++y) {
    for (u32 x = 0; x < img->w; ++x) {
      const u32 sx = right ? img->w - 1 - x : x;
      const u32 sy = top ? y : img->h - 1 - y;
      const u8* s = raw.data() + ((size_t)sy * img->w + sx) * src_bpp;
      u8* px = img->owned.data() + ((size_t)y * img->w + x) * 4;
      px[3] = 0xff;
      if (bpp == 8)
        px[0] = px[1] = px[2] = s[0];
      else
        memcpy(px, s, src_bpp);  // TGA is BGR(A) already
    }
  }
  img->fmt = 21;
  img->info_fmt = bpp == 32 ? 21 : bpp == 8 ? 50 : 22;
  img->file_format = 2;  // D3DXIFF_TGA
  img->subs.assign(1, sub_image{img->owned.data(), img->w * 4,
                                img->w * 4 * img->h, img->w, img->h, 1});
  return k_ok;
}

// P6 PPM and PF/Pf PFM (the two Netpbm forms D3DX names).
int decode_pnm(const u8* d, u32 bytes, decoded_image* img) {
  if (bytes < 3 || d[0] != 'P' || (d[1] != '6' && d[1] != 'F' && d[1] != 'f'))
    return k_d3dxerr_invaliddata;
  u32 at = 2;
  auto token = [&](char* out, u32 cap) {
    while (at < bytes && (d[at] == ' ' || d[at] == '\t' || d[at] == '\r' ||
                          d[at] == '\n' || d[at] == '#')) {
      if (d[at] == '#')
        while (at < bytes && d[at] != '\n') ++at;
      else
        ++at;
    }
    u32 n = 0;
    while (at < bytes && n + 1 < cap && d[at] != ' ' && d[at] != '\t' &&
           d[at] != '\r' && d[at] != '\n')
      out[n++] = (char)d[at++];
    out[n] = 0;
    return n != 0;
  };
  char t[64];
  if (!token(t, sizeof(t))) return k_d3dxerr_invaliddata;
  img->w = (u32)strtoul(t, nullptr, 10);
  if (!token(t, sizeof(t))) return k_d3dxerr_invaliddata;
  img->h = (u32)strtoul(t, nullptr, 10);
  if (!token(t, sizeof(t))) return k_d3dxerr_invaliddata;
  if (at < bytes && (d[at] == ' ' || d[at] == '\t' || d[at] == '\r' ||
                     d[at] == '\n'))
    ++at;  // single whitespace before the raster
  if (!img->w || !img->h || img->w > 32768 || img->h > 32768)
    return k_d3dxerr_invaliddata;
  if (d[1] == '6') {
    const u32 maxval = (u32)strtoul(t, nullptr, 10);
    if (!maxval || maxval > 255) return k_e_notimpl;
    if ((u64)at + (u64)img->w * img->h * 3 > bytes)
      return k_d3dxerr_invaliddata;
    img->owned.assign((size_t)img->w * img->h * 4, 0);
    for (u64 i = 0; i < (u64)img->w * img->h; ++i) {
      u8* px = img->owned.data() + (size_t)i * 4;
      px[0] = (u8)(d[at + i * 3 + 2] * 255 / maxval);
      px[1] = (u8)(d[at + i * 3 + 1] * 255 / maxval);
      px[2] = (u8)(d[at + i * 3 + 0] * 255 / maxval);
      px[3] = 0xff;
    }
    img->fmt = img->info_fmt = 22;
    img->file_format = 5;  // D3DXIFF_PPM
  } else {
    const float scale = (float)atof(t);
    const u32 channels = d[1] == 'F' ? 3 : 1;
    if ((u64)at + (u64)img->w * img->h * channels * 4 > bytes)
      return k_d3dxerr_invaliddata;
    img->owned.assign((size_t)img->w * img->h * 16, 0);
    const float mul = scale < 0.0f ? -scale : scale;  // sign = endianness
    for (u32 y = 0; y < img->h; ++y) {  // PFM rows are bottom-up
      for (u32 x = 0; x < img->w; ++x) {
        float c[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        const u8* s = d + at + (((size_t)(img->h - 1 - y) * img->w + x) *
                                channels * 4);
        for (u32 i = 0; i < channels; ++i) {
          u8 b[4];
          memcpy(b, s + i * 4, 4);
          if (scale > 0.0f) {  // big-endian raster
            std::swap(b[0], b[3]);
            std::swap(b[1], b[2]);
          }
          memcpy(&c[i], b, 4);
          c[i] *= mul ? mul : 1.0f;
        }
        if (channels == 1) c[1] = c[2] = c[0];
        memcpy(img->owned.data() + ((size_t)y * img->w + x) * 16, c, 16);
      }
    }
    img->fmt = img->info_fmt = 116;
    img->file_format = 8;  // D3DXIFF_PFM
  }
  const u32 row = img->w * format_bpp(img->fmt);
  img->subs.assign(1, sub_image{img->owned.data(), row, row * img->h, img->w,
                                img->h, 1});
  return k_ok;
}

int decode_image(const u8* d, u32 bytes, decoded_image* img) {
  *img = decoded_image{};
  if (bytes >= 4 && memcmp(d, "DDS ", 4) == 0) return decode_dds(d, bytes, img);
  if (bytes >= 2 && d[0] == 'B' && d[1] == 'M') return decode_bmp(d, bytes, img);
  if (bytes >= 2 && d[0] == 'P' && (d[1] == '6' || d[1] == 'F' || d[1] == 'f'))
    return decode_pnm(d, bytes, img);
  const bool known_magic =
      (bytes >= 4 && memcmp(d, "\x89PNG", 4) == 0) ||
      (bytes >= 3 && d[0] == 0xff && d[1] == 0xd8) ||
      (bytes >= 4 && memcmp(d, "GIF8", 4) == 0);
  if (!known_magic && bytes >= 18 && d[1] == 0 &&
      decode_tga(d, bytes, img) == k_ok)
    return k_ok;
  *img = decoded_image{};
  // PNG/JPG/GIF/... through bridge_img.cpp (RGBA8 out).
  trt_img parsed{};
  if (trt_img_parse(d, bytes, &parsed) == 0 && parsed.rgba) {
    img->w = parsed.w;
    img->h = parsed.h;
    img->owned.assign(parsed.rgba, parsed.rgba + (size_t)parsed.w * parsed.h * 4);
    free(parsed.rgba);
    for (size_t i = 0; i + 3 < img->owned.size(); i += 4)
      std::swap(img->owned[i], img->owned[i + 2]);  // RGBA -> BGRA
    img->fmt = img->info_fmt = 21;
    img->file_format =
        (bytes >= 4 && memcmp(d, "\x89PNG", 4) == 0) ? 3 : 1;  // PNG / JPG
    img->subs.assign(1, sub_image{img->owned.data(), img->w * 4,
                                  img->w * 4 * img->h, img->w, img->h, 1});
    return k_ok;
  }
  if (decode_tga(d, bytes, img) == k_ok) return k_ok;
  *img = decoded_image{};
  return decode_bmp(d, bytes, img);  // bare DIB (RT_BITMAP)
}

void fill_image_info(const decoded_image& img, image_info* info) {
  info->width = img.w;
  info->height = img.h;
  info->depth = img.depth;
  info->mip_levels = img.mips;
  info->format = img.info_fmt;
  info->resource_type = img.resource_type;
  info->file_format = img.file_format;
}
pix_view sub_view(const decoded_image& img, const sub_image& s) {
  pix_view v;
  v.data = (u8*)s.data;
  v.fmt = img.fmt;
  v.row_pitch = s.row_pitch;
  v.slice_pitch = s.slice_pitch;
  v.w = s.w;
  v.h = s.h;
  v.d = s.d;
  v.palette = img.palette.empty() ? nullptr : img.palette.data();
  return v;
}

// ---------------------------------------------------------------------------
// COM plumbing (bridge_d3d9.cpp vtables)
// ---------------------------------------------------------------------------
void** vtbl_of(void* obj) {
  if (!obj || (uintptr_t)obj < 65536u) return nullptr;
  return *(void***)obj;
}
bool is_kind(void* obj, const void* const* vtbl) {
  void** vt = vtbl_of(obj);
  return vt && (const void* const*)vt == vtbl;
}
bool is_surface(void* obj) {
  return is_kind(obj, g_surf9_vtbl) || is_kind(obj, g_offscreen_surf9_vtbl);
}
template <typename Fn>
Fn slot(void* obj, u32 n) {
  return reinterpret_cast<Fn>(vtbl_of(obj)[n]);
}
void com_release(void* obj) {
  if (obj && vtbl_of(obj))
    slot<u32 (TRT_GUEST_ABI*)(void*)>(obj, 2)(obj);
}

// A locked surface, staging through an offscreen plain surface when the
// real one will not lock (render targets / backbuffer), as Wine's
// lock_surface does.  Writes are pushed back with UpdateSurface.
struct surface_lock {
  void* surface = nullptr;
  void* temp = nullptr;
  void* device = nullptr;
  surface_desc desc{};
  locked_rect lr{};
  bool write = false;
  pix_view view() const {
    pix_view v;
    v.data = (u8*)lr.bits;
    v.fmt = desc.format;
    v.row_pitch = lr.pitch;
    v.slice_pitch = (i64)lr.pitch * desc.height;
    v.w = desc.width;
    v.h = desc.height;
    return v;
  }
};
int lock_surface(void* surface, bool write, surface_lock* out) {
  if (!is_surface(surface)) return k_d3derr_invalidcall;
  out->surface = surface;
  out->write = write;
  int hr = slot<int (TRT_GUEST_ABI*)(void*, surface_desc*)>(surface, 12)(
      surface, &out->desc);
  if (hr != k_ok) return hr;
  if (!out->desc.width || !out->desc.height) return k_d3derr_invalidcall;
  hr = slot<int (TRT_GUEST_ABI*)(void*, locked_rect*, const void*, u32)>(
      surface, 13)(surface, &out->lr, nullptr, write ? 0 : 0x10u);
  if (hr == k_ok && out->lr.bits) return k_ok;
  // Un-lockable: stage it.
  void* dev = nullptr;
  if (slot<int (TRT_GUEST_ABI*)(void*, void**)>(surface, 3)(surface, &dev) !=
          k_ok ||
      !dev)
    return hr != k_ok ? hr : k_e_fail;
  out->device = dev;
  void* temp = nullptr;
  hr = slot<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, void**, void**)>(
      dev, 36)(dev, out->desc.width, out->desc.height, out->desc.format,
               3 /*D3DPOOL_SYSTEMMEM*/, &temp, nullptr);
  if (hr != k_ok || !temp) {
    com_release(dev);
    out->device = nullptr;
    return hr != k_ok ? hr : k_e_fail;
  }
  out->temp = temp;
  // Seed the staging copy so reads and partial writes see real pixels.
  slot<int (TRT_GUEST_ABI*)(void*, void*, void*)>(dev, 32)(dev, surface, temp);
  hr = slot<int (TRT_GUEST_ABI*)(void*, locked_rect*, const void*, u32)>(
      temp, 13)(temp, &out->lr, nullptr, write ? 0 : 0x10u);
  if (hr != k_ok || !out->lr.bits) {
    com_release(temp);
    com_release(dev);
    out->temp = out->device = nullptr;
    return hr != k_ok ? hr : k_e_fail;
  }
  return k_ok;
}
int unlock_surface(surface_lock* lk, bool update) {
  void* locked = lk->temp ? lk->temp : lk->surface;
  int hr = slot<int (TRT_GUEST_ABI*)(void*)>(locked, 14)(locked);
  if (lk->temp && update && lk->write) {
    const int uhr = slot<int (TRT_GUEST_ABI*)(void*, void*, const void*, void*,
                                              const void*)>(lk->device, 30)(
        lk->device, lk->temp, nullptr, lk->surface, nullptr);
    if (uhr != k_ok) hr = uhr;
  }
  if (lk->temp) com_release(lk->temp);
  if (lk->device) com_release(lk->device);
  lk->temp = lk->device = nullptr;
  return hr;
}

struct volume_lock {
  void* volume = nullptr;
  volume_desc desc{};
  locked_box lb{};
  pix_view view() const {
    pix_view v;
    v.data = (u8*)lb.bits;
    v.fmt = desc.format;
    v.row_pitch = lb.row_pitch;
    v.slice_pitch = lb.slice_pitch;
    v.w = desc.width;
    v.h = desc.height;
    v.d = desc.depth;
    return v;
  }
};
int lock_volume(void* volume, bool write, volume_lock* out) {
  if (!is_kind(volume, g_vol9_vtbl)) return k_d3derr_invalidcall;
  out->volume = volume;
  int hr = slot<int (TRT_GUEST_ABI*)(void*, volume_desc*)>(volume, 8)(
      volume, &out->desc);
  if (hr != k_ok) return hr;
  hr = slot<int (TRT_GUEST_ABI*)(void*, locked_box*, const void*, u32)>(
      volume, 9)(volume, &out->lb, nullptr, write ? 0 : 0x10u);
  if (hr != k_ok) return hr;
  return out->lb.bits ? k_ok : k_e_fail;
}
void unlock_volume(volume_lock* lk) {
  slot<int (TRT_GUEST_ABI*)(void*)>(lk->volume, 10)(lk->volume);
}

// Rect/box validation, Wine surface.c/volume.c rules.
int resolve_dst_rect(const rect_i* rect, u32 w, u32 h, rect_i* out) {
  if (!rect) {
    *out = {0, 0, (i32)w, (i32)h};
    return k_ok;
  }
  if (rect->l > rect->r || rect->r > (i32)w || rect->t > rect->b ||
      rect->b > (i32)h || rect->l < 0 || rect->t < 0)
    return k_d3derr_invalidcall;
  *out = *rect;
  return k_ok;
}
int resolve_dst_box(const box_u* box, const volume_desc& desc, box_u* out) {
  if (!box) {
    *out = {0, 0, desc.width, desc.height, 0, desc.depth};
    return k_ok;
  }
  if (box->l >= box->r || box->r > desc.width || box->t >= box->b ||
      box->b > desc.height || box->f >= box->back || box->back > desc.depth)
    return k_d3derr_invalidcall;
  *out = *box;
  return k_ok;
}

// ---------------------------------------------------------------------------
// File / resource IO
// ---------------------------------------------------------------------------
int resource_to_memory(void* module, const void* name, bool wide, u8** out,
                       u32* out_len) {
  *out = nullptr;
  *out_len = 0;
  // RT_RCDATA first, then RT_BITMAP (a bare DIB), as Wine does.
  for (u32 type : {10u, 2u}) {
    void* hsrc = wide ? trt_FindResourceW(module, (const u16*)name,
                                          (const u16*)(uintptr_t)type)
                      : trt_FindResourceA(module, (const char*)name,
                                          (const char*)(uintptr_t)type);
    if (!hsrc) continue;
    const u32 len = trt_SizeofResource(module, hsrc);
    void* hglob = len ? trt_LoadResource(module, hsrc) : nullptr;
    const void* locked = hglob ? trt_LockResource(hglob) : nullptr;
    if (!locked) continue;
    u8* copy = (u8*)malloc(len);
    if (!copy) return k_e_outofmemory;
    memcpy(copy, locked, len);
    *out = copy;
    *out_len = len;
    return k_ok;
  }
  return k_d3dxerr_invaliddata;
}
int write_guest_file(const char* path, const u8* data, u32 bytes) {
  FILE* f = fopen(path, "wb");
  if (!f) return (int)0x80070002u;  // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
  const size_t put = fwrite(data, 1, bytes, f);
  fclose(f);
  return put == bytes ? k_ok : k_e_fail;
}
void narrow_path(const u16* wide, char* out, size_t cap) {
  size_t i = 0;
  while (i + 1 < cap && wide[i]) {
    // UTF-16 -> UTF-8, the same paths read_guest_file_utf16 resolves
    // for ASCII/ANSI names, plus real encoding above ASCII.
    u32 cp = wide[i];
    if (cp >= 0xd800 && cp <= 0xdbff && wide[i + 1] >= 0xdc00 &&
        wide[i + 1] <= 0xdfff) {
      cp = 0x10000 + ((cp - 0xd800) << 10) + (wide[i + 1] - 0xdc00);
      ++i;
    }
    ++i;
    char enc[4];
    u32 n = 0;
    if (cp < 0x80) {
      enc[n++] = (char)cp;
    } else if (cp < 0x800) {
      enc[n++] = (char)(0xc0 | (cp >> 6));
      enc[n++] = (char)(0x80 | (cp & 0x3f));
    } else if (cp < 0x10000) {
      enc[n++] = (char)(0xe0 | (cp >> 12));
      enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
      enc[n++] = (char)(0x80 | (cp & 0x3f));
    } else {
      enc[n++] = (char)(0xf0 | (cp >> 18));
      enc[n++] = (char)(0x80 | ((cp >> 12) & 0x3f));
      enc[n++] = (char)(0x80 | ((cp >> 6) & 0x3f));
      enc[n++] = (char)(0x80 | (cp & 0x3f));
    }
    const size_t len = strlen(out);
    if (len + n + 1 > cap) break;
    memcpy(out + len, enc, n);
    out[len + n] = 0;
  }
}
int write_guest_file_w(const u16* path, const u8* data, u32 bytes) {
  char narrow[1024] = {};
  narrow_path(path, narrow, sizeof(narrow));
  return write_guest_file(narrow, data, bytes);
}

// ---------------------------------------------------------------------------
// Encoders.  Wine's save path rejects HDR/PFM/PPM and encodes
// BMP/DIB/JPG/TGA/PNG/DDS (JPG through WIC, which the console host
// has no equivalent of here, so JPG is the one honest E_NOTIMPL);
// PPM/PFM/HDR are encoded for real below instead of refused.
// Non-DDS formats keep slice 0 only, as Wine's d3dx_save_pixels does.
// ---------------------------------------------------------------------------
void append_bytes(std::vector<u8>* out, const void* p, size_t n) {
  if (!n) return;
  const u8* b = (const u8*)p;
  out->insert(out->end(), b, b + n);
}
u32 crc32_of(const u8* p, size_t n) {
  u32 crc = 0xffffffffu;
  for (size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (int k = 0; k < 8; ++k)
      crc = (crc >> 1) ^ (0xedb88320u & (u32)(-(i32)(crc & 1u)));
  }
  return crc ^ 0xffffffffu;
}
// Slice 0 as tightly packed float RGBA.
std::vector<float> slice_rgba(const pix_view& v) {
  std::vector<float> out((size_t)v.w * v.h * 4);
  for (u32 y = 0; y < v.h; ++y)
    for (u32 x = 0; x < v.w; ++x)
      view_read(v, x, y, 0, &out[((size_t)y * v.w + x) * 4]);
  return out;
}

int encode_image(const pix_view& v, u32 file_format, bool volume,
                 std::vector<u8>* out) {
  out->clear();
  if (file_format > 8) return k_d3derr_invalidcall;
  if (file_format == 1) return k_e_notimpl;  // JPG: no encoder on this host
  if (file_format == 4) {                    // DDS
    // Keep the source format when DDS can name it; convert the rest.
    u32 fmt = v.fmt;
    u32 pf_flags = 0, fourcc = 0, bits = 0, masks[4] = {0, 0, 0, 0};
    auto name_format = [&]() {
      pf_flags = fourcc = bits = 0;
      masks[0] = masks[1] = masks[2] = masks[3] = 0;
      if (is_dxt(fmt) || fmt == 34 || fmt == 36 || fmt == 64 || fmt == 110 ||
          (fmt >= 111 && fmt <= 116)) {
        pf_flags = 0x4u;
        fourcc = fmt;
        return true;
      }
      struct entry {
        u32 fmt, flags, bits, r, g, b, a;
      };
      static const entry k_table[] = {
          {21, 0x41, 32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000},
          {22, 0x40, 32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0},
          {32, 0x41, 32, 0x000000ff, 0x0000ff00, 0x00ff0000, 0xff000000},
          {33, 0x40, 32, 0x000000ff, 0x0000ff00, 0x00ff0000, 0},
          {35, 0x41, 32, 0x3ff00000, 0x000ffc00, 0x000003ff, 0xc0000000},
          {31, 0x41, 32, 0x000003ff, 0x000ffc00, 0x3ff00000, 0xc0000000},
          {20, 0x40, 24, 0x00ff0000, 0x0000ff00, 0x000000ff, 0},
          {23, 0x40, 16, 0xf800, 0x07e0, 0x001f, 0},
          {24, 0x40, 16, 0x7c00, 0x03e0, 0x001f, 0},
          {25, 0x41, 16, 0x7c00, 0x03e0, 0x001f, 0x8000},
          {26, 0x41, 16, 0x0f00, 0x00f0, 0x000f, 0xf000},
          {28, 0x2, 8, 0, 0, 0, 0xff},
          {50, 0x20000, 8, 0xff, 0, 0, 0},
          {51, 0x20001, 16, 0x00ff, 0, 0, 0xff00},
          {81, 0x20000, 16, 0xffff, 0, 0, 0},
          {60, 0x80000, 16, 0x00ff, 0xff00, 0, 0},
          {41, 0x20, 8, 0, 0, 0, 0},
      };
      for (const entry& e : k_table) {
        if (e.fmt != fmt) continue;
        pf_flags = e.flags;
        bits = e.bits;
        masks[0] = e.r; masks[1] = e.g; masks[2] = e.b; masks[3] = e.a;
        return true;
      }
      return false;
    };
    if (!name_format() || (fmt == 41 && !v.palette)) {
      fmt = format_has_alpha(v.fmt) ? 21 : 22;
      name_format();
    }
    const u32 depth = volume ? v.d : 1;
    const u32 row = format_row_bytes(fmt, v.w);
    const u32 rows = is_dxt(fmt) ? (v.h + 3) / 4 : v.h;
    u8 hdr[128] = {};
    memcpy(hdr, "DDS ", 4);
    wr32(hdr + 4, 124);
    wr32(hdr + 8, 0x1u | 0x2u | 0x4u | 0x1000u |
                      (is_dxt(fmt) ? 0x80000u : 0x8u) |
                      (volume && depth > 1 ? 0x800000u : 0u));
    wr32(hdr + 12, v.h);
    wr32(hdr + 16, v.w);
    wr32(hdr + 20, is_dxt(fmt) ? row * rows : row);
    wr32(hdr + 24, volume ? depth : 0);
    wr32(hdr + 28, 1);
    wr32(hdr + 76, 32);
    wr32(hdr + 80, pf_flags);
    wr32(hdr + 84, fourcc);
    wr32(hdr + 88, bits);
    for (int i = 0; i < 4; ++i) wr32(hdr + 92 + 4 * i, masks[i]);
    wr32(hdr + 108, 0x1000u);  // DDSCAPS_TEXTURE
    wr32(hdr + 112, volume && depth > 1 ? 0x200000u : 0u);
    append_bytes(out, hdr, sizeof(hdr));
    if (fmt == 41) {
      for (u32 i = 0; i < 256; ++i) {
        const u8 e[4] = {v.palette[i * 4 + 2], v.palette[i * 4 + 1],
                         v.palette[i * 4 + 0], v.palette[i * 4 + 3]};
        append_bytes(out, e, 4);
      }
    }
    std::vector<u8> pixels((size_t)row * rows * depth, 0);
    pix_view dst;
    dst.data = pixels.data();
    dst.fmt = fmt;
    dst.row_pitch = row;
    dst.slice_pitch = (i64)row * rows;
    dst.w = v.w;
    dst.h = v.h;
    dst.d = depth;
    dst.palette = v.palette;
    pix_view src = v;
    src.d = depth;
    const int hr = blit_pixels(src, dst, k_filter_none, 0);
    if (hr != k_ok) return hr;
    append_bytes(out, pixels.data(), pixels.size());
    return k_ok;
  }

  const std::vector<float> rgba = slice_rgba(v);
  auto texel = [&](u32 x, u32 y) -> const float* {
    return &rgba[((size_t)y * v.w + x) * 4];
  };
  if (file_format == 0 || file_format == 6) {  // BMP / DIB, 32-bit BGRA
    const u32 pixel_bytes = v.w * v.h * 4;
    if (file_format == 0) {
      u8 fh[14] = {};
      fh[0] = 'B';
      fh[1] = 'M';
      wr32(fh + 2, 54 + pixel_bytes);
      wr32(fh + 10, 54);
      append_bytes(out, fh, sizeof(fh));
    }
    u8 ih[40] = {};
    wr32(ih, 40);
    wr32(ih + 4, v.w);
    wr32(ih + 8, v.h);  // bottom-up
    wr16(ih + 12, 1);
    wr16(ih + 14, 32);
    wr32(ih + 20, pixel_bytes);
    append_bytes(out, ih, sizeof(ih));
    for (u32 y = 0; y < v.h; ++y)
      for (u32 x = 0; x < v.w; ++x) {
        u8 px[4];
        write_texel(21, px, nullptr, texel(x, v.h - 1 - y));
        append_bytes(out, px, 4);
      }
    return k_ok;
  }
  if (file_format == 2) {  // TGA, uncompressed truecolour
    if (v.w > 0xffff || v.h > 0xffff) return k_d3derr_invalidcall;
    u8 hdr[18] = {};
    hdr[2] = 2;
    wr16(hdr + 12, (u16)v.w);
    wr16(hdr + 14, (u16)v.h);
    hdr[16] = 32;
    hdr[17] = 0x28;  // top-left origin, 8 alpha bits
    append_bytes(out, hdr, sizeof(hdr));
    for (u32 y = 0; y < v.h; ++y)
      for (u32 x = 0; x < v.w; ++x) {
        u8 px[4];
        write_texel(21, px, nullptr, texel(x, y));
        append_bytes(out, px, 4);
      }
    return k_ok;
  }
  if (file_format == 3) {  // PNG, 8-bit RGBA, stored deflate blocks
    std::vector<u8> raw;
    raw.reserve((size_t)v.h * (1 + (size_t)v.w * 4));
    for (u32 y = 0; y < v.h; ++y) {
      raw.push_back(0);  // filter: none
      for (u32 x = 0; x < v.w; ++x) {
        const float* c = texel(x, y);
        for (int i = 0; i < 4; ++i) raw.push_back((u8)quant(c[i], 255));
      }
    }
    std::vector<u8> idat = {0x78, 0x01};  // zlib, no compression
    size_t at = 0;
    do {
      const size_t n = raw.size() - at > 65535 ? 65535 : raw.size() - at;
      idat.push_back(at + n >= raw.size() ? 1 : 0);
      u8 b[4];
      wr16(b, (u16)n);
      wr16(b + 2, (u16)~(u16)n);
      append_bytes(&idat, b, 4);
      append_bytes(&idat, raw.data() + at, n);
      at += n;
    } while (at < raw.size());
    u32 a = 1, bb = 0;  // Adler-32
    for (u8 c : raw) {
      a = (a + c) % 65521;
      bb = (bb + a) % 65521;
    }
    const u32 adler = (bb << 16) | a;
    for (int i = 3; i >= 0; --i) idat.push_back((u8)(adler >> (8 * i)));
    auto chunk = [&](const char* type, const u8* p, size_t n) {
      for (int i = 3; i >= 0; --i) out->push_back((u8)((u32)n >> (8 * i)));
      const size_t crc_at = out->size();
      append_bytes(out, type, 4);
      append_bytes(out, p, n);
      const u32 crc = crc32_of(out->data() + crc_at, 4 + n);
      for (int i = 3; i >= 0; --i) out->push_back((u8)(crc >> (8 * i)));
    };
    append_bytes(out, "\x89PNG\r\n\x1a\n", 8);
    u8 ihdr[13] = {};
    for (int i = 0; i < 4; ++i) {
      ihdr[i] = (u8)(v.w >> (8 * (3 - i)));
      ihdr[4 + i] = (u8)(v.h >> (8 * (3 - i)));
    }
    ihdr[8] = 8;  // bit depth
    ihdr[9] = 6;  // RGBA
    chunk("IHDR", ihdr, sizeof(ihdr));
    chunk("IDAT", idat.data(), idat.size());
    chunk("IEND", nullptr, 0);
    return k_ok;
  }
  if (file_format == 5) {  // PPM
    char hdr[64];
    const int n = snprintf(hdr, sizeof(hdr), "P6\n%u %u\n255\n", v.w, v.h);
    append_bytes(out, hdr, (size_t)n);
    for (u32 y = 0; y < v.h; ++y)
      for (u32 x = 0; x < v.w; ++x) {
        const float* c = texel(x, y);
        const u8 px[3] = {(u8)quant(c[0], 255), (u8)quant(c[1], 255),
                          (u8)quant(c[2], 255)};
        append_bytes(out, px, 3);
      }
    return k_ok;
  }
  if (file_format == 8) {  // PFM, little-endian, bottom-up
    char hdr[64];
    const int n = snprintf(hdr, sizeof(hdr), "PF\n%u %u\n-1.0\n", v.w, v.h);
    append_bytes(out, hdr, (size_t)n);
    for (u32 y = 0; y < v.h; ++y)
      for (u32 x = 0; x < v.w; ++x)
        append_bytes(out, texel(x, v.h - 1 - y), 12);
    return k_ok;
  }
  // HDR (Radiance RGBE; RLE scanlines in the width range readers
  // expect them, flat outside it)
  char hdr[128];
  const int n = snprintf(hdr, sizeof(hdr),
                         "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y %u +X %u\n",
                         v.h, v.w);
  append_bytes(out, hdr, (size_t)n);
  for (u32 y = 0; y < v.h; ++y) {
    std::vector<u8> line((size_t)v.w * 4, 0);
    for (u32 x = 0; x < v.w; ++x) {
      const float* c = texel(x, y);
      float m = c[0] > c[1] ? c[0] : c[1];
      if (c[2] > m) m = c[2];
      u8* px = line.data() + (size_t)x * 4;
      if (m > 1e-32f) {
        int e = 0;
        const float f = frexpf(m, &e) * 256.0f / m;
        for (int i = 0; i < 3; ++i)
          px[i] = (u8)clampf(c[i] * f, 0.0f, 255.0f);
        px[3] = (u8)(e + 128);
      }
    }
    if (v.w < 8 || v.w > 32767) {
      append_bytes(out, line.data(), line.size());
      continue;
    }
    const u8 marker[4] = {2, 2, (u8)(v.w >> 8), (u8)v.w};
    append_bytes(out, marker, 4);
    for (int ch = 0; ch < 4; ++ch) {
      u32 x = 0;
      while (x < v.w) {
        u32 run = 1;
        while (x + run < v.w && run < 127 &&
               line[(size_t)(x + run) * 4 + ch] == line[(size_t)x * 4 + ch])
          ++run;
        if (run >= 4) {
          out->push_back((u8)(128 + run));
          out->push_back(line[(size_t)x * 4 + ch]);
          x += run;
        } else {
          const u32 start = x;
          while (x < v.w && x - start < 128) {
            u32 r = 1;
            while (x + r < v.w && r < 4 &&
                   line[(size_t)(x + r) * 4 + ch] == line[(size_t)x * 4 + ch])
              ++r;
            if (r >= 4 && x > start) break;
            x += r >= 4 ? r : 1;
            if (r >= 4) break;
          }
          if (x - start > 128) x = start + 128;
          out->push_back((u8)(x - start));
          for (u32 i = start; i < x; ++i)
            out->push_back(line[(size_t)i * 4 + ch]);
        }
      }
    }
  }
  return k_ok;
}

int buffer_from_bytes(const std::vector<u8>& bytes, void** out) {
  void* buf = nullptr;
  const int hr = dx_CreateBuffer((u32)bytes.size(), &buf);
  if (hr != k_ok || !buf) return hr != k_ok ? hr : k_e_outofmemory;
  void* p = slot<void* (TRT_GUEST_ABI*)(void*)>(buf, 3)(buf);
  if (!bytes.empty()) memcpy(p, bytes.data(), bytes.size());
  *out = buf;
  return k_ok;
}

// ---------------------------------------------------------------------------
// Load cores
// ---------------------------------------------------------------------------
int load_surface_from_view(void* dst_surface, const u8* dst_palette,
                           const rect_i* dst_rect, const pix_view& src,
                           u32 filter, u32 color_key) {
  surface_desc desc{};
  if (!is_surface(dst_surface)) return k_d3derr_invalidcall;
  int hr = slot<int (TRT_GUEST_ABI*)(void*, surface_desc*)>(dst_surface, 12)(
      dst_surface, &desc);
  if (hr != k_ok) return hr;
  if (desc.ms_type != 0) return k_ok;  // Wine: multisampled dst, do nothing
  rect_i rect;
  hr = resolve_dst_rect(dst_rect, desc.width, desc.height, &rect);
  if (hr != k_ok) return hr;
  if (rect.l == rect.r || rect.t == rect.b) return k_ok;  // empty dst rect
  surface_lock lk;
  hr = lock_surface(dst_surface, true, &lk);
  if (hr != k_ok) return hr;
  pix_view dst = lk.view();
  dst.ox = (u32)rect.l;
  dst.oy = (u32)rect.t;
  dst.w = (u32)(rect.r - rect.l);
  dst.h = (u32)(rect.b - rect.t);
  dst.palette = dst_palette;
  hr = blit_pixels(src, dst, filter, color_key);
  const int uhr = unlock_surface(&lk, hr == k_ok);
  return hr != k_ok ? hr : uhr;
}

int load_surface_from_file_memory(void* dst_surface, const u8* dst_palette,
                                  const rect_i* dst_rect, const u8* data,
                                  u32 bytes, const rect_i* src_rect,
                                  u32 filter, u32 color_key,
                                  image_info* src_info) {
  if (!dst_surface || !data || !bytes) return k_d3derr_invalidcall;
  int hr = handle_load_filter(&filter);
  if (hr != k_ok) return hr;
  decoded_image img;
  hr = decode_image(data, bytes, &img);
  if (hr != k_ok) return hr == k_e_notimpl ? hr : k_d3dxerr_invaliddata;
  rect_i rect = {0, 0, (i32)img.w, (i32)img.h};
  if (src_rect) {
    rect = *src_rect;
    if (rect.l < 0 || rect.t < 0 || rect.l >= rect.r || rect.t >= rect.b ||
        rect.r > (i32)img.w || rect.b > (i32)img.h)
      return k_d3derr_invalidcall;
  }
  pix_view src = sub_view(img, img.sub(0, 0));
  src.d = 1;
  src.ox = (u32)rect.l;
  src.oy = (u32)rect.t;
  src.w = (u32)(rect.r - rect.l);
  src.h = (u32)(rect.b - rect.t);
  hr = load_surface_from_view(dst_surface, dst_palette, dst_rect, src, filter,
                              color_key);
  if (hr == k_ok && src_info) fill_image_info(img, src_info);
  return hr == k_ok ? k_ok : (hr == k_e_notimpl ? hr : k_d3dxerr_invaliddata);
}

int load_volume_from_view(void* dst_volume, const u8* dst_palette,
                          const box_u* dst_box, const pix_view& src,
                          u32 filter, u32 color_key) {
  volume_lock lk;
  int hr = lock_volume(dst_volume, true, &lk);
  if (hr != k_ok) return hr;
  box_u box;
  hr = resolve_dst_box(dst_box, lk.desc, &box);
  if (hr != k_ok) {
    unlock_volume(&lk);
    return hr;
  }
  pix_view dst = lk.view();
  dst.ox = box.l;
  dst.oy = box.t;
  dst.oz = box.f;
  dst.w = box.r - box.l;
  dst.h = box.b - box.t;
  dst.d = box.back - box.f;
  dst.palette = dst_palette;
  hr = blit_pixels(src, dst, filter, color_key);
  unlock_volume(&lk);
  return hr;
}

int load_volume_from_file_memory(void* dst_volume, const u8* dst_palette,
                                 const box_u* dst_box, const u8* data,
                                 u32 bytes, const box_u* src_box, u32 filter,
                                 u32 color_key, image_info* src_info) {
  if (!dst_volume || !data || !bytes) return k_d3derr_invalidcall;
  int hr = handle_load_filter(&filter);
  if (hr != k_ok) return hr;
  decoded_image img;
  hr = decode_image(data, bytes, &img);
  if (hr != k_ok) return hr == k_e_notimpl ? hr : k_d3dxerr_invaliddata;
  box_u box = {0, 0, img.w, img.h, 0, img.depth};
  if (src_box) {
    if (src_box->r > img.w || src_box->b > img.h || src_box->back > img.depth)
      return k_d3derr_invalidcall;
    if (src_box->l >= src_box->r || src_box->t >= src_box->b ||
        src_box->f >= src_box->back)
      return k_e_fail;
    box = *src_box;
  }
  pix_view src = sub_view(img, img.sub(0, 0));
  src.ox = box.l;
  src.oy = box.t;
  src.oz = box.f;
  src.w = box.r - box.l;
  src.h = box.b - box.t;
  src.d = box.back - box.f;
  hr = load_volume_from_view(dst_volume, dst_palette, dst_box, src, filter,
                             color_key);
  if (hr == k_ok && src_info) fill_image_info(img, src_info);
  return hr;
}

// Wine texture.c get_alpha_replacement_format.
u32 alpha_replacement_format(u32 fmt) {
  switch (fmt) {
    case 22: return 21;
    case 24: return 25;
    case 30: return 26;
    case 33: return 32;
    case 50: return 51;
    default: return fmt;
  }
}
u32 resolve_size(u32 requested, u32 from_image) {
  if (!requested || requested == k_default_nonpow2 || requested == k_from_file)
    return from_image;
  if (requested == k_default) return make_pow2(from_image);
  return requested;
}
u32 resolve_mips(u32 requested, u32 image_mips, u32 w, u32 h, u32 d) {
  const u32 full = full_mip_count(w, h, d);
  if (requested == k_from_file) return image_mips < full ? image_mips : full;
  if (!requested || requested == k_default || requested == k_default_nonpow2)
    return full;
  return requested < full ? requested : full;
}

// Shared cube/volume creation: decode, apply the Ex defaults exactly
// as Wine does, create through the device vtable, load the file's mip
// levels (highest first, see the file header) and generate any levels
// past them from the source with the mip filter.
struct create_params {
  u32 w, h, d, mips, usage, fmt, pool, filter, mip_filter, color_key;
  image_info* info;
  u8* palette;
};

int create_cube_from_memory(void* dev, const u8* data, u32 bytes,
                            create_params p, void** out) {
  if (!dev || !data || !bytes || !out) return k_d3derr_invalidcall;
  *out = nullptr;
  int hr = handle_load_filter(&p.filter);
  if (hr != k_ok) return hr;
  u32 skip = 0;
  p.mip_filter = mip_filter_value(p.mip_filter, &skip);
  decoded_image img;
  hr = decode_image(data, bytes, &img);
  if (hr != k_ok) return hr;
  if (skip >= img.mips) skip = img.mips - 1;
  const u32 edge = resolve_size(p.w, mip_dim(img.w, skip));
  const bool fmt_specified = p.fmt != 0 && p.fmt != k_default;
  if (p.fmt == k_from_file || p.fmt == 0 || p.fmt == k_default)
    p.fmt = img.info_fmt;
  if (p.color_key && !fmt_specified) p.fmt = alpha_replacement_format(p.fmt);
  if (!format_known(p.fmt)) return k_e_notimpl;
  const u32 levels = resolve_mips(p.mips, img.mips - skip, edge, edge, 1);
  void* tex = nullptr;
  hr = slot<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, u32, void**,
                                 void**)>(dev, 25)(
      dev, edge, levels, p.usage, p.fmt, p.pool, &tex, nullptr);
  if (hr != k_ok || !tex) return hr != k_ok ? hr : k_e_fail;
  if (p.palette && !img.palette.empty())
    memcpy(p.palette, img.palette.data(), img.palette.size());
  const u32 loaded = img.mips - skip < levels ? img.mips - skip : levels;
  for (u32 li = levels; li-- > 0;) {
    surface_desc desc{};
    if (slot<int (TRT_GUEST_ABI*)(void*, u32, surface_desc*)>(tex, 17)(
            tex, li, &desc) != k_ok)
      continue;
    for (u32 f = 0; f < 6; ++f) {
      locked_rect lr{};
      hr = slot<int (TRT_GUEST_ABI*)(void*, u32, u32, locked_rect*,
                                     const void*, u32)>(tex, 19)(
          tex, f, li, &lr, nullptr, 0);
      if (hr != k_ok || !lr.bits) {
        com_release(tex);
        return hr != k_ok ? hr : k_e_fail;
      }
      pix_view dst;
      dst.data = (u8*)lr.bits;
      dst.fmt = desc.format;
      dst.row_pitch = lr.pitch;
      dst.slice_pitch = (i64)lr.pitch * desc.height;
      dst.w = desc.width;
      dst.h = desc.height;
      dst.palette = p.palette;
      if (img.cube && !img.face_present[f]) {
        // A face the file does not carry stays transparent black.
        memset(lr.bits, 0, (size_t)(lr.pitch > 0 ? lr.pitch : 0) *
                                (is_dxt(desc.format) ? (desc.height + 3) / 4
                                                     : desc.height));
        hr = k_ok;
      } else {
        const u32 src_face = img.cube ? f : 0;
        const bool from_file_level = li < loaded;
        pix_view src = sub_view(
            img, img.sub(src_face, skip + (from_file_level ? li : 0)));
        src.d = 1;
        hr = blit_pixels(src, dst,
                         from_file_level ? p.filter : p.mip_filter,
                         p.color_key);
      }
      slot<int (TRT_GUEST_ABI*)(void*, u32, u32)>(tex, 20)(tex, f, li);
      if (hr != k_ok) {
        com_release(tex);
        return hr;
      }
    }
  }
  if (p.info) fill_image_info(img, p.info);
  *out = tex;
  return k_ok;
}

int create_volume_from_memory(void* dev, const u8* data, u32 bytes,
                              create_params p, void** out) {
  if (!dev || !data || !bytes || !out) return k_d3derr_invalidcall;
  *out = nullptr;
  int hr = handle_load_filter(&p.filter);
  if (hr != k_ok) return hr;
  u32 skip = 0;
  p.mip_filter = mip_filter_value(p.mip_filter, &skip);
  decoded_image img;
  hr = decode_image(data, bytes, &img);
  if (hr != k_ok) return hr;
  if (skip >= img.mips) skip = img.mips - 1;
  const u32 w = resolve_size(p.w, mip_dim(img.w, skip));
  const u32 h = resolve_size(p.h, mip_dim(img.h, skip));
  const u32 d = resolve_size(p.d, mip_dim(img.depth, skip));
  const bool fmt_specified = p.fmt != 0 && p.fmt != k_default;
  if (p.fmt == k_from_file || p.fmt == 0 || p.fmt == k_default)
    p.fmt = img.info_fmt;
  if (p.color_key && !fmt_specified) p.fmt = alpha_replacement_format(p.fmt);
  if (!format_known(p.fmt)) return k_e_notimpl;
  const u32 levels = resolve_mips(p.mips, img.mips - skip, w, h, d);
  void* tex = nullptr;
  hr = slot<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, u32, u32, u32,
                                 void**, void**)>(dev, 24)(
      dev, w, h, d, levels, p.usage, p.fmt, p.pool, &tex, nullptr);
  if (hr != k_ok || !tex) return hr != k_ok ? hr : k_e_fail;
  if (p.palette && !img.palette.empty())
    memcpy(p.palette, img.palette.data(), img.palette.size());
  const u32 loaded = img.mips - skip < levels ? img.mips - skip : levels;
  for (u32 li = levels; li-- > 0;) {
    volume_desc desc{};
    if (slot<int (TRT_GUEST_ABI*)(void*, u32, volume_desc*)>(tex, 17)(
            tex, li, &desc) != k_ok)
      continue;
    locked_box lb{};
    hr = slot<int (TRT_GUEST_ABI*)(void*, u32, locked_box*, const void*, u32)>(
        tex, 19)(tex, li, &lb, nullptr, 0);
    if (hr != k_ok || !lb.bits) {
      com_release(tex);
      return hr != k_ok ? hr : k_e_fail;
    }
    pix_view dst;
    dst.data = (u8*)lb.bits;
    dst.fmt = desc.format;
    dst.row_pitch = lb.row_pitch;
    dst.slice_pitch = lb.slice_pitch;
    dst.w = desc.width;
    dst.h = desc.height;
    dst.d = desc.depth;
    dst.palette = p.palette;
    const bool from_file_level = li < loaded;
    pix_view src = sub_view(img, img.sub(0, skip + (from_file_level ? li : 0)));
    hr = blit_pixels(src, dst, from_file_level ? p.filter : p.mip_filter,
                     p.color_key);
    slot<int (TRT_GUEST_ABI*)(void*, u32)>(tex, 20)(tex, li);
    if (hr != k_ok) {
      com_release(tex);
      return hr;
    }
  }
  if (p.info) fill_image_info(img, p.info);
  *out = tex;
  return k_ok;
}

// ---------------------------------------------------------------------------
// Texture shaders: the TX_1 preshader VM (Wine preshader.c).  A texture
// shader is preshader bytecode -- CLIT double constants, FXLC
// instructions, an optional CTAB -- evaluated once per texel with the
// texel coordinate and size in the input registers, the colour coming
// back in output constant 0.
// ---------------------------------------------------------------------------
enum pres_table {
  k_tab_immed = 0,
  k_tab_const,
  k_tab_input,
  k_tab_oconst,
  k_tab_obconst,
  k_tab_oiconst,
  k_tab_temp,
  k_tab_count,
};
struct pres_reg {
  u32 table = k_tab_count;
  u32 offset = 0;  // component index
};
struct pres_operand {
  pres_reg reg;
  pres_reg index_reg;
};
struct pres_ins {
  u32 opcode = 0;
  bool scalar = false;
  u32 components = 0;
  std::vector<pres_operand> inputs;
  pres_operand output;
};
struct tx_constant {
  std::vector<char> name;
  u32 regset = 2, reg_index = 0, reg_count = 1;
  u32 cls = 0, type = 3, rows = 1, cols = 1, elements = 0, members = 0;
  u32 default_at = 0;  // byte offset into the CTAB, 0 = none
};
struct texture_shader {
  const void* vtbl = nullptr;
  u32 ref = 1;
  std::vector<u32> code;
  std::vector<pres_ins> ins;
  std::vector<double> tables[k_tab_count];
  std::vector<tx_constant> consts;
  std::vector<u8> ctab;
  u32 ctab_creator = 0, ctab_version = 0;
};
extern const void* g_texture_shader_vtbl[26];

void pres_ensure(texture_shader* ts, u32 table, u32 components) {
  if (table < k_tab_count && ts->tables[table].size() < components)
    ts->tables[table].resize(components, 0.0);
}
double pres_get(texture_shader* ts, u32 table, u32 offset) {
  if (table >= k_tab_count || offset >= ts->tables[table].size()) return 0.0;
  return ts->tables[table][offset];
}
void pres_set(texture_shader* ts, u32 table, u32 offset, double v) {
  if (table >= k_tab_count) return;
  pres_ensure(ts, table, offset + 1);
  // Wine's register store: immediates are doubles, everything else
  // float (int/bool tables rounded), so round on the way in.
  if (table == k_tab_oiconst)
    v = (double)(i64)(v >= 0.0 ? v + 0.5 : v - 0.5);
  else if (table == k_tab_obconst)
    v = v != 0.0 ? 1.0 : 0.0;
  else if (table != k_tab_immed)
    v = (float)v;
  ts->tables[table][offset] = v;
}

const u32* find_comment(const u32* ptr, u32 count, u32 fourcc, u32* size) {
  while (count > 2 && (*ptr & 0xffffu) == 0xfffeu) {
    const u32 section = *ptr >> 16;
    if (!section || section + 1 > count) break;
    if (*(ptr + 1) == fourcc) {
      *size = section;
      return ptr + 2;
    }
    count -= section + 1;
    ptr += section + 1;
  }
  return nullptr;
}
bool parse_pres_reg(const u32** ptr, const u32* end, pres_reg* reg) {
  static const u32 k_tables[8] = {k_tab_count, k_tab_immed, k_tab_const,
                                  k_tab_input, k_tab_oconst, k_tab_obconst,
                                  k_tab_oiconst, k_tab_temp};
  if (end - *ptr < 2 || **ptr >= 8 || k_tables[**ptr] == k_tab_count)
    return false;
  reg->table = k_tables[(*ptr)[0]];
  reg->offset = (*ptr)[1];
  *ptr += 2;
  return true;
}
bool parse_pres_arg(const u32** ptr, const u32* end, pres_operand* opr) {
  if (end - *ptr < 3) return false;
  if (**ptr) {
    if (**ptr != 1) return false;
    ++*ptr;
    if (!parse_pres_reg(ptr, end, &opr->index_reg)) return false;
  } else {
    opr->index_reg.table = k_tab_count;
    ++*ptr;
  }
  if (!parse_pres_reg(ptr, end, &opr->reg)) return false;
  if (opr->reg.table == k_tab_obconst) opr->reg.offset /= 4;
  return true;
}
// Wine pres_op_info: opcode -> input count (dotswiz takes 6 or 8).
bool pres_input_count_ok(u32 opcode, u32 inputs) {
  switch (opcode) {
    case 0x000: return inputs == 0;
    case 0x100: case 0x101: case 0x103: case 0x104: case 0x105:
    case 0x106: case 0x107: case 0x108: case 0x109: case 0x10a:
    case 0x10b: case 0x10c:
      return inputs == 1;
    case 0x200: case 0x201: case 0x202: case 0x203: case 0x204:
    case 0x205: case 0x206: case 0x208: case 0x500:
      return inputs == 2;
    case 0x300: return inputs == 3;
    case 0x70e: return inputs == 6 || inputs == 8;
    default: return false;
  }
}

u32 tx_table_for_regset(u32 regset) {
  // Wine pres_regset2table: BOOL/INT4/FLOAT4/SAMPLER
  return regset == 0 ? k_tab_obconst
         : regset == 1 ? k_tab_oiconst
         : regset == 2 ? k_tab_const
                       : k_tab_count;
}
void tx_put_packed(texture_shader* ts, const tx_constant& c,
                   const std::vector<double>& vals) {
  const u32 table = tx_table_for_regset(c.regset);
  if (table == k_tab_count) return;
  const u32 base = table == k_tab_obconst ? c.reg_index : c.reg_index * 4;
  const u32 cap = table == k_tab_obconst ? c.reg_count : c.reg_count * 4;
  for (u32 i = 0; i < vals.size() && i < cap; ++i)
    pres_set(ts, table, base + i, vals[i]);
}
void tx_put_rows(texture_shader* ts, const tx_constant& c,
                 const std::vector<double>& vals, u32 matrices, u32 rows,
                 u32 cols, bool transpose) {
  const u32 table = tx_table_for_regset(c.regset);
  if (table == k_tab_count || table == k_tab_obconst) {
    tx_put_packed(ts, c, vals);
    return;
  }
  u32 reg = c.reg_index;
  for (u32 m = 0; m < matrices; ++m) {
    for (u32 r = 0; r < rows && reg < c.reg_index + c.reg_count; ++r, ++reg) {
      for (u32 col = 0; col < cols && col < 4; ++col) {
        const u32 sr = transpose ? col : r;
        const u32 sc = transpose ? r : col;
        const size_t at = ((size_t)m * rows + sr) * cols + sc;
        if (at < vals.size()) pres_set(ts, table, reg * 4 + col, vals[at]);
      }
    }
  }
}
void tx_set_defaults(texture_shader* ts) {
  for (const tx_constant& c : ts->consts) {
    if (!c.default_at) continue;
    const u32 rows = c.rows ? c.rows : 1;
    const u32 cols = c.cols ? c.cols : 1;
    const u32 elements = c.elements ? c.elements : 1;
    const u32 count = rows * cols * elements;
    if ((u64)c.default_at + (u64)count * 4 > ts->ctab.size()) continue;
    std::vector<double> vals(count);
    for (u32 i = 0; i < count; ++i) {
      const u8* p = ts->ctab.data() + c.default_at + i * 4;
      if (c.type == 3) {  // D3DXPT_FLOAT
        float f;
        memcpy(&f, p, 4);
        vals[i] = f;
      } else {
        vals[i] = (i32)rd32(p);
      }
    }
    if (rows > 1 || (elements > 1 && cols > 1))
      tx_put_rows(ts, c, vals, elements, rows, cols, c.cls == 3);
    else
      tx_put_packed(ts, c, vals);
  }
}

int parse_texture_shader(texture_shader* ts) {
  const u32* code = ts->code.data();
  const u32 count = (u32)ts->code.size();
  u32 section = 0;
  if (const u32* p = find_comment(code + 1, count - 1, 0x54494c43u /*CLIT*/,
                                  &section)) {
    const u32 const_count = *p++;
    if (const_count > (section - 1) / 2 || p + const_count * 2 > code + count)
      return k_d3dxerr_invaliddata;
    ts->tables[k_tab_immed].assign(const_count, 0.0);
    for (u32 i = 0; i < const_count; ++i)
      memcpy(&ts->tables[k_tab_immed][i], p + i * 2, 8);
  }
  if (const u32* p = find_comment(code + 1, count - 1, 0x434c5846u /*FXLC*/,
                                  &section)) {
    const u32 ins_count = *p++;
    const u32* end = code + count;
    for (u32 i = 0; i < ins_count; ++i) {
      if (end - p < 2) return k_d3dxerr_invaliddata;
      pres_ins ins;
      const u32 raw = *p++;
      ins.opcode = (raw & 0x7ff00000u) >> 20;
      ins.components = raw & 0xffffu;
      ins.scalar = (raw & 0x80000000u) != 0;
      const u32 inputs = *p++;
      if (ins.components < 1 || ins.components > 4 ||
          !pres_input_count_ok(ins.opcode, inputs))
        return k_d3dxerr_invaliddata;
      ins.inputs.assign(inputs, pres_operand{});
      for (u32 k = 0; k < inputs; ++k)
        if (!parse_pres_arg(&p, end, &ins.inputs[k]))
          return k_d3dxerr_invaliddata;
      if (!parse_pres_arg(&p, end, &ins.output) ||
          ins.output.index_reg.table != k_tab_count)
        return k_d3dxerr_invaliddata;
      ts->ins.push_back(std::move(ins));
    }
  }
  if (const u32* p = find_comment(code + 1, count - 1, 0x42415443u /*CTAB*/,
                                  &section)) {
    const u32 bytes = (section - 1) * 4;
    if (bytes >= 28 && (const u8*)p + bytes <= (const u8*)(code + count)) {
      ts->ctab.assign((const u8*)p, (const u8*)p + bytes);
      const u8* c = ts->ctab.data();
      ts->ctab_creator = rd32(c + 4);
      ts->ctab_version = rd32(c + 8);
      const u32 constants = rd32(c + 12);
      const u32 info_at = rd32(c + 16);
      for (u32 i = 0; i < constants; ++i) {
        const u64 at = (u64)info_at + (u64)i * 20;
        if (at + 20 > bytes) break;
        const u8* e = c + at;
        tx_constant tc;
        const u32 name_at = rd32(e);
        if (name_at < bytes) {
          const char* s = (const char*)c + name_at;
          const size_t max_len = bytes - name_at;
          size_t len = 0;
          while (len < max_len && s[len]) ++len;
          tc.name.assign(s, s + len + 1);
        } else {
          tc.name = {0};
        }
        tc.regset = rd16(e + 4);
        tc.reg_index = rd16(e + 6);
        tc.reg_count = rd16(e + 8) ? rd16(e + 8) : 1;
        tc.default_at = rd32(e + 16);
        const u32 type_at = rd32(e + 12);
        if ((u64)type_at + 16 <= bytes) {
          tc.type = rd16(c + type_at);
          tc.cls = rd16(c + type_at + 2);
          tc.rows = rd16(c + type_at + 4);
          tc.cols = rd16(c + type_at + 6);
          tc.elements = rd16(c + type_at + 8);
          tc.members = rd16(c + type_at + 10);
        }
        ts->consts.push_back(std::move(tc));
      }
    }
  }
  pres_ensure(ts, k_tab_input, 8);  // TX_1: coordinate + texel size
  pres_ensure(ts, k_tab_oconst, 4);
  tx_set_defaults(ts);
  return k_ok;
}

double pres_op(u32 opcode, const double* a, u32 n) {
  switch (opcode) {
    case 0x100: return a[0];
    case 0x101: return -a[0];
    case 0x103: return 1.0 / a[0];
    case 0x104: return a[0] - floor(a[0]);
    case 0x105: return pow(2.0, a[0]);
    case 0x106: return a[0] == 0.0 ? 0.0 : log2(fabs(a[0]));
    case 0x107: return a[0] == 0.0 ? HUGE_VAL : 1.0 / sqrt(fabs(a[0]));
    case 0x108: return sin(a[0]);
    case 0x109: return cos(a[0]);
    case 0x10a: return asin(a[0]);
    case 0x10b: return acos(a[0]);
    case 0x10c: return atan(a[0]);
    case 0x200: return a[0] < a[1] ? a[0] : a[1];
    case 0x201: return a[0] > a[1] ? a[0] : a[1];
    case 0x202: return a[0] < a[1] ? 1.0 : 0.0;
    case 0x203: return a[0] >= a[1] ? 1.0 : 0.0;
    case 0x204: return a[0] + a[1];
    case 0x205: return a[0] * a[1];
    case 0x206: return atan2(a[0], a[1]);
    case 0x208: return 0.0;  // Wine: native div always returns 0
    case 0x300: return a[0] >= 0.0 ? a[1] : a[2];
    case 0x500: case 0x70e: {
      double sum = 0.0;
      for (u32 i = 0; i < n; ++i) sum += a[i] * a[i + n];
      return sum;
    }
    default: return 0.0;
  }
}
double pres_arg(texture_shader* ts, const pres_operand& opr, u32 comp) {
  i64 base = 0;
  if (opr.index_reg.table != k_tab_count) {
    const double v = pres_get(ts, opr.index_reg.table, opr.index_reg.offset);
    base = (i64)(v >= 0.0 ? v + 0.5 : v - 0.5);
    base *= opr.reg.table == k_tab_obconst ? 1 : 4;
  }
  const i64 offset = base + opr.reg.offset + comp;
  if (offset < 0) return 0.0;
  return pres_get(ts, opr.reg.table, (u32)offset);
}
void execute_preshader(texture_shader* ts) {
  for (const pres_ins& ins : ts->ins) {
    if (ins.opcode == 0) continue;
    double args[8] = {};
    if (ins.opcode == 0x500) {  // dot: all components at once
      const u32 n = ins.components;
      if (2 * n > 8) continue;
      for (u32 k = 0; k < 2; ++k)
        for (u32 j = 0; j < n; ++j)
          args[k * n + j] =
              pres_arg(ts, ins.inputs[k], ins.scalar && !k ? 0 : j);
      pres_set(ts, ins.output.reg.table, ins.output.reg.offset,
               pres_op(ins.opcode, args, n));
      continue;
    }
    for (u32 j = 0; j < ins.components; ++j) {
      for (u32 k = 0; k < ins.inputs.size() && k < 8; ++k)
        args[k] = pres_arg(ts, ins.inputs[k], ins.scalar && !k ? 0 : j);
      const u32 n = ins.opcode == 0x70e
                        ? (u32)ins.inputs.size() / 2
                        : ins.components;
      pres_set(ts, ins.output.reg.table, ins.output.reg.offset + j,
               pres_op(ins.opcode, args, n));
    }
  }
}
void tx_evaluate(texture_shader* ts, const float coord[3],
                 const float size[3], float out[4]) {
  pres_ensure(ts, k_tab_input, 8);
  for (int i = 0; i < 3; ++i) {
    ts->tables[k_tab_input][i] = coord[i];
    ts->tables[k_tab_input][4 + i] = size[i];
  }
  ts->tables[k_tab_input][3] = 0.0;
  ts->tables[k_tab_input][7] = 0.0;
  execute_preshader(ts);
  for (int i = 0; i < 4; ++i) out[i] = (float)pres_get(ts, k_tab_oconst, i);
}

// ID3DXTextureShader.  Wine stubs everything past GetFunction; the
// constant surface here is real, backed by the CTAB and the VM's own
// register tables.  A D3DXHANDLE is the 1-based constant index, or a
// name string, as D3DX also accepts.
const tx_constant* tx_resolve(texture_shader* ts, const void* handle) {
  if (!handle) return nullptr;
  const uintptr_t v = (uintptr_t)handle;
  if (v <= ts->consts.size()) return &ts->consts[v - 1];
  if (v < 65536u) return nullptr;
  for (const tx_constant& c : ts->consts)
    if (!c.name.empty() && strcmp(c.name.data(), (const char*)handle) == 0)
      return &c;
  return nullptr;
}
std::vector<double> tx_doubles(const float* p, u32 n) {
  std::vector<double> out(n);
  for (u32 i = 0; i < n; ++i) out[i] = p[i];
  return out;
}

int TRT_GUEST_ABI txs_qi(void* self, const void*, void** ppv) {
  if (!ppv) return k_e_invalidarg;
  auto* ts = (texture_shader*)self;
  ++ts->ref;
  *ppv = self;
  return k_ok;
}
u32 TRT_GUEST_ABI txs_addref(void* self) {
  return ++((texture_shader*)self)->ref;
}
u32 TRT_GUEST_ABI txs_release(void* self) {
  auto* ts = (texture_shader*)self;
  if (ts->ref) --ts->ref;
  const u32 ref = ts->ref;
  if (!ref) delete ts;
  return ref;
}
int TRT_GUEST_ABI txs_get_function(void* self, void** out) {
  if (!out) return k_d3derr_invalidcall;
  auto* ts = (texture_shader*)self;
  std::vector<u8> bytes(ts->code.size() * 4);
  memcpy(bytes.data(), ts->code.data(), bytes.size());
  return buffer_from_bytes(bytes, out);
}
int TRT_GUEST_ABI txs_get_constant_buffer(void* self, void** out) {
  if (!out) return k_d3derr_invalidcall;
  auto* ts = (texture_shader*)self;
  std::vector<float> vals(ts->tables[k_tab_const].size());
  for (size_t i = 0; i < vals.size(); ++i)
    vals[i] = (float)ts->tables[k_tab_const][i];
  std::vector<u8> bytes(vals.size() * 4);
  if (!bytes.empty()) memcpy(bytes.data(), vals.data(), bytes.size());
  return buffer_from_bytes(bytes, out);
}
int TRT_GUEST_ABI txs_get_desc(void* self, void* desc) {
  if (!desc) return k_d3derr_invalidcall;
  auto* ts = (texture_shader*)self;
  // D3DXCONSTANTTABLE_DESC { LPCSTR Creator; DWORD Version; UINT Constants; }
  const char* creator =
      ts->ctab_creator < ts->ctab.size()
          ? (const char*)ts->ctab.data() + ts->ctab_creator
          : "";
  *(const char**)desc = creator;
  ((u32*)desc)[2] = ts->ctab_version;
  ((u32*)desc)[3] = (u32)ts->consts.size();
  return k_ok;
}
int TRT_GUEST_ABI txs_get_constant_desc(void* self, const void* handle,
                                        void* desc, u32* count) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, handle);
  if (!c) return k_d3derr_invalidcall;
  if (count) {
    if (*count < 1) {
      *count = 1;
      return k_ok;
    }
    *count = 1;
  }
  if (!desc) return k_d3derr_invalidcall;
  // D3DXCONSTANT_DESC: Name, RegisterSet/Index/Count, Class, Type,
  // Rows, Columns, Elements, StructMembers, Bytes, DefaultValue.
  memset(desc, 0, 56);
  *(const char**)desc = c->name.empty() ? "" : c->name.data();
  u32* f = (u32*)desc;
  f[2] = c->regset;
  f[3] = c->reg_index;
  f[4] = c->reg_count;
  f[5] = c->cls;
  f[6] = c->type;
  f[7] = c->rows;
  f[8] = c->cols;
  f[9] = c->elements;
  f[10] = c->members;
  f[11] = (c->rows ? c->rows : 1) * (c->cols ? c->cols : 1) *
          (c->elements ? c->elements : 1) * 4;
  *(void**)((u8*)desc + 48) =
      c->default_at ? (void*)(ts->ctab.data() + c->default_at) : nullptr;
  return k_ok;
}
void* TRT_GUEST_ABI txs_get_constant(void* self, const void* parent,
                                     u32 index) {
  auto* ts = (texture_shader*)self;
  if (parent || index >= ts->consts.size()) return nullptr;
  return (void*)(uintptr_t)(index + 1);
}
void* TRT_GUEST_ABI txs_get_constant_by_name(void* self, const void* parent,
                                             const char* name) {
  auto* ts = (texture_shader*)self;
  if (parent || !name) return nullptr;
  for (size_t i = 0; i < ts->consts.size(); ++i)
    if (!ts->consts[i].name.empty() &&
        strcmp(ts->consts[i].name.data(), name) == 0)
      return (void*)(uintptr_t)(i + 1);
  return nullptr;
}
void* TRT_GUEST_ABI txs_get_constant_element(void*, const void*, u32) {
  return nullptr;  // elements/members are set through the parent
}
int TRT_GUEST_ABI txs_set_defaults(void* self) {
  tx_set_defaults((texture_shader*)self);
  return k_ok;
}
int TRT_GUEST_ABI txs_set_value(void* self, const void* handle,
                                const void* data, u32 bytes) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, handle);
  if (!c || !data) return k_d3derr_invalidcall;
  const u32 n = bytes / 4;
  std::vector<double> vals(n);
  for (u32 i = 0; i < n; ++i) {
    if (c->type == 3) {
      float f;
      memcpy(&f, (const u8*)data + i * 4, 4);
      vals[i] = f;
    } else {
      vals[i] = (i32)rd32((const u8*)data + i * 4);
    }
  }
  const u32 rows = c->rows ? c->rows : 1, cols = c->cols ? c->cols : 1;
  if (rows > 1)
    tx_put_rows(ts, *c, vals, c->elements ? c->elements : 1, rows, cols,
                c->cls == 3);
  else
    tx_put_packed(ts, *c, vals);
  return k_ok;
}
int TRT_GUEST_ABI txs_set_bool(void* self, const void* h, i32 v) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c) return k_d3derr_invalidcall;
  tx_put_packed(ts, *c, {v ? 1.0 : 0.0});
  return k_ok;
}
int TRT_GUEST_ABI txs_set_bool_array(void* self, const void* h, const i32* v,
                                     u32 count) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c || !v) return k_d3derr_invalidcall;
  std::vector<double> vals(count);
  for (u32 i = 0; i < count; ++i) vals[i] = v[i] ? 1.0 : 0.0;
  tx_put_packed(ts, *c, vals);
  return k_ok;
}
int TRT_GUEST_ABI txs_set_int(void* self, const void* h, i32 v) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c) return k_d3derr_invalidcall;
  tx_put_packed(ts, *c, {(double)v});
  return k_ok;
}
int TRT_GUEST_ABI txs_set_int_array(void* self, const void* h, const i32* v,
                                    u32 count) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c || !v) return k_d3derr_invalidcall;
  std::vector<double> vals(count);
  for (u32 i = 0; i < count; ++i) vals[i] = v[i];
  tx_put_packed(ts, *c, vals);
  return k_ok;
}
int TRT_GUEST_ABI txs_set_float(void* self, const void* h, float v) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c) return k_d3derr_invalidcall;
  tx_put_packed(ts, *c, {(double)v});
  return k_ok;
}
int TRT_GUEST_ABI txs_set_float_array(void* self, const void* h,
                                      const float* v, u32 count) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c || !v) return k_d3derr_invalidcall;
  tx_put_packed(ts, *c, tx_doubles(v, count));
  return k_ok;
}
int TRT_GUEST_ABI txs_set_vector(void* self, const void* h, const float* v) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c || !v) return k_d3derr_invalidcall;
  tx_put_packed(ts, *c, tx_doubles(v, 4));
  return k_ok;
}
int TRT_GUEST_ABI txs_set_vector_array(void* self, const void* h,
                                       const float* v, u32 count) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c || !v) return k_d3derr_invalidcall;
  tx_put_rows(ts, *c, tx_doubles(v, count * 4), 1, count, 4, false);
  return k_ok;
}
int tx_set_matrices(void* self, const void* h, const float* v, u32 count,
                    bool transpose) {
  auto* ts = (texture_shader*)self;
  const tx_constant* c = tx_resolve(ts, h);
  if (!c || !v) return k_d3derr_invalidcall;
  tx_put_rows(ts, *c, tx_doubles(v, count * 16), count, 4, 4,
              transpose != (c->cls == 3));
  return k_ok;
}
int TRT_GUEST_ABI txs_set_matrix(void* self, const void* h, const float* v) {
  return tx_set_matrices(self, h, v, 1, false);
}
int TRT_GUEST_ABI txs_set_matrix_array(void* self, const void* h,
                                       const float* v, u32 count) {
  return tx_set_matrices(self, h, v, count, false);
}
int TRT_GUEST_ABI txs_set_matrix_transpose(void* self, const void* h,
                                           const float* v) {
  return tx_set_matrices(self, h, v, 1, true);
}
int TRT_GUEST_ABI txs_set_matrix_transpose_array(void* self, const void* h,
                                                 const float* v, u32 count) {
  return tx_set_matrices(self, h, v, count, true);
}
int tx_set_matrix_pointers(void* self, const void* h, const float* const* v,
                           u32 count, bool transpose) {
  if (!v) return k_d3derr_invalidcall;
  std::vector<float> flat((size_t)count * 16, 0.0f);
  for (u32 i = 0; i < count; ++i)
    if (v[i]) memcpy(&flat[(size_t)i * 16], v[i], 64);
  return tx_set_matrices(self, h, flat.data(), count, transpose);
}
int TRT_GUEST_ABI txs_set_matrix_pointer_array(void* self, const void* h,
                                               const float* const* v,
                                               u32 count) {
  return tx_set_matrix_pointers(self, h, v, count, false);
}
int TRT_GUEST_ABI txs_set_matrix_transpose_pointer_array(
    void* self, const void* h, const float* const* v, u32 count) {
  return tx_set_matrix_pointers(self, h, v, count, true);
}

const void* g_texture_shader_vtbl[26] = {
    (const void*)&txs_qi,
    (const void*)&txs_addref,
    (const void*)&txs_release,
    (const void*)&txs_get_function,
    (const void*)&txs_get_constant_buffer,
    (const void*)&txs_get_desc,
    (const void*)&txs_get_constant_desc,
    (const void*)&txs_get_constant,
    (const void*)&txs_get_constant_by_name,
    (const void*)&txs_get_constant_element,
    (const void*)&txs_set_defaults,
    (const void*)&txs_set_value,
    (const void*)&txs_set_bool,
    (const void*)&txs_set_bool_array,
    (const void*)&txs_set_int,
    (const void*)&txs_set_int_array,
    (const void*)&txs_set_float,
    (const void*)&txs_set_float_array,
    (const void*)&txs_set_vector,
    (const void*)&txs_set_vector_array,
    (const void*)&txs_set_matrix,
    (const void*)&txs_set_matrix_array,
    (const void*)&txs_set_matrix_pointer_array,
    (const void*)&txs_set_matrix_transpose,
    (const void*)&txs_set_matrix_transpose_array,
    (const void*)&txs_set_matrix_transpose_pointer_array,
};

// Wine shader.c texture_shader_fill_2d/3d, handed to the existing
// D3DXFillTexture family so coordinates, mips, faces and bare-handle
// 2D textures behave exactly as the callback fills do.
void TRT_GUEST_ABI tx_fill_2d(float* out, const float* coord,
                              const float* size, void* data) {
  const float c[3] = {coord[0], coord[1], 0.0f};
  const float s[3] = {size[0], size[1], 0.0f};
  tx_evaluate((texture_shader*)data, c, s, out);
}
void TRT_GUEST_ABI tx_fill_3d(float* out, const float* coord,
                              const float* size, void* data) {
  tx_evaluate((texture_shader*)data, coord, size, out);
}
texture_shader* as_texture_shader(void* obj) {
  return is_kind(obj, g_texture_shader_vtbl) ? (texture_shader*)obj : nullptr;
}

}  // namespace

extern "C" {

// ===========================================================================
// FVF / declaration helpers (Wine mesh.c)
// ===========================================================================
namespace {
struct vert_elem {  // D3DVERTEXELEMENT9
  u16 stream;
  u16 offset;
  u8 type;
  u8 method;
  u8 usage;
  u8 usage_index;
};
constexpr u32 k_decltype_size[17] = {4, 8, 12, 16, 4, 4, 4, 8, 4,
                                     4, 8, 4, 8,  4, 4, 4, 8};
}  // namespace

u32 TRT_GUEST_ABI dx_GetDeclLength(const void* decl) {
  if (!decl) return 0;
  const vert_elem* e = (const vert_elem*)decl;
  u32 n = 0;
  while (e[n].stream != 0xff && n < 1024) ++n;
  return n;
}

u32 TRT_GUEST_ABI dx_GetDeclVertexSize(const void* decl, u32 stream_idx) {
  if (!decl) return 0;
  const vert_elem* e = (const vert_elem*)decl;
  u32 size = 0;
  for (u32 i = 0; e[i].stream != 0xff && i < 1024; ++i) {
    if (e[i].stream != stream_idx || e[i].type >= 17) continue;
    const u32 end = e[i].offset + k_decltype_size[e[i].type];
    if (end > size) size = end;
  }
  return size;
}

u32 TRT_GUEST_ABI dx_GetFVFVertexSize(u32 fvf) {
  u32 size = 0;
  const u32 textures = (fvf & 0x0f00u) >> 8;
  if (fvf & 0x010u) size += 12;  // NORMAL
  if (fvf & 0x040u) size += 4;   // DIFFUSE
  if (fvf & 0x080u) size += 4;   // SPECULAR
  if (fvf & 0x020u) size += 4;   // PSIZE
  switch (fvf & 0x400fu) {       // D3DFVF_POSITION_MASK
    case 0x002: size += 12; break;    // XYZ
    case 0x004: size += 16; break;    // XYZRHW
    case 0x006: size += 16; break;    // XYZB1
    case 0x008: size += 20; break;    // XYZB2
    case 0x00a: size += 24; break;    // XYZB3
    case 0x00c: size += 28; break;    // XYZB4
    case 0x00e: size += 32; break;    // XYZB5
    case 0x4002: size += 16; break;   // XYZW
    default: break;
  }
  for (u32 i = 0; i < textures; ++i)
    size += ((((fvf >> (16 + 2 * i)) + 1) & 0x03u) + 1) * 4;
  return size;
}

int TRT_GUEST_ABI dx_FVFFromDeclarator(const void* declaration, u32* fvf) {
  if (!declaration || !fvf) return k_d3derr_invalidcall;
  const vert_elem* d = (const vert_elem*)declaration;
  // D3DDECLTYPE FLOAT1=0..FLOAT4=3 D3DCOLOR=4 UBYTE4=5;
  // D3DDECLUSAGE POSITION=0 BLENDWEIGHT=1 BLENDINDICES=2 NORMAL=3
  // PSIZE=4 TEXCOORD=5 POSITIONT=9 COLOR=10.
  *fvf = 0;
  u32 i = 0;
  auto is = [&](u32 n, u8 type, u8 usage) {
    return d[n].stream != 0xff && d[n].type == type && d[n].usage == usage;
  };
  if (is(0, 2, 0)) {
    if (is(1, 3, 1) && d[1].usage_index == 0 && is(2, 0, 2) &&
        d[2].usage_index == 0) {
      return k_d3derr_invalidcall;
    } else if ((is(1, 5, 2) || is(1, 4, 2)) && d[1].usage_index == 0) {
      *fvf |= 0x006u | (d[1].type == 5 ? 0x1000u : 0x8000u);
      i = 2;
    } else if (d[1].stream != 0xff && d[1].type <= 3 && d[1].usage == 1 &&
               d[1].usage_index == 0) {
      static const u32 k_with_indices[4] = {0x008, 0x00a, 0x00c, 0x00e};
      static const u32 k_weights_only[4] = {0x006, 0x008, 0x00a, 0x00c};
      if ((is(2, 5, 2) || is(2, 4, 2)) && d[2].usage_index == 0) {
        *fvf |= (d[2].type == 5 ? 0x1000u : 0x8000u) |
                k_with_indices[d[1].type];
        i = 3;
      } else {
        *fvf |= k_weights_only[d[1].type];
        i = 2;
      }
    } else {
      *fvf |= 0x002u;  // XYZ
      i = 1;
    }
  } else if (is(0, 3, 9) && d[0].usage_index == 0) {
    *fvf |= 0x004u;  // XYZRHW
    i = 1;
  }
  if (is(i, 2, 3)) {
    *fvf |= 0x010u;
    ++i;
  }
  if (is(i, 0, 4) && d[i].usage_index == 0) {
    *fvf |= 0x020u;
    ++i;
  }
  if (is(i, 4, 10) && d[i].usage_index == 0) {
    *fvf |= 0x040u;
    ++i;
  }
  if (is(i, 4, 10) && d[i].usage_index == 1) {
    *fvf |= 0x080u;
    ++i;
  }
  u32 texture = 0;
  for (; texture < 8; ++i, ++texture) {
    if (d[i].stream == 0xff) break;
    if (d[i].usage != 5 || d[i].usage_index != texture || d[i].type > 3)
      return k_d3derr_invalidcall;
    // D3DFVF_TEXCOORDSIZE1..4: 3, 0, 1, 2 in the 2-bit field
    static const u32 k_field[4] = {3, 0, 1, 2};
    *fvf |= k_field[d[i].type] << (16 + 2 * texture);
  }
  *fvf |= texture << 8;
  u32 offset = 0;
  for (u32 n = 0; d[n].stream != 0xff; ++n) {
    if (d[n].type >= 17 || d[n].offset != offset)
      return k_d3derr_invalidcall;
    offset += k_decltype_size[d[n].type];
  }
  return k_ok;
}

// ===========================================================================
// D3DXComputeNormalMap (a stub in Wine; real here)
// ===========================================================================
int TRT_GUEST_ABI dx_ComputeNormalMap(void* texture, void* src_texture,
                                      const void* src_palette, u32 flags,
                                      u32 channel, float amplitude) {
  if (!is_kind(texture, g_tex9_vtbl) || !is_kind(src_texture, g_tex9_vtbl))
    return k_d3derr_invalidcall;
  if (!(channel & 0x1fu)) return k_d3derr_invalidcall;
  const u32 dst_levels =
      slot<u32 (TRT_GUEST_ABI*)(void*)>(texture, 13)(texture);
  const u32 src_levels =
      slot<u32 (TRT_GUEST_ABI*)(void*)>(src_texture, 13)(src_texture);
  // Highest first, so the bridge's shared CPU copy ends on level 0.
  for (u32 li = dst_levels; li-- > 0;) {
    surface_desc ddesc{}, sdesc{};
    const u32 slevel = li < src_levels ? li : src_levels - 1;
    if (slot<int (TRT_GUEST_ABI*)(void*, u32, surface_desc*)>(texture, 17)(
            texture, li, &ddesc) != k_ok ||
        slot<int (TRT_GUEST_ABI*)(void*, u32, surface_desc*)>(src_texture, 17)(
            src_texture, slevel, &sdesc) != k_ok)
      return k_d3derr_invalidcall;
    if (is_dxt(ddesc.format) || !format_known(ddesc.format) ||
        !format_known(sdesc.format))
      return k_e_notimpl;
    locked_rect slr{}, dlr{};
    int hr = slot<int (TRT_GUEST_ABI*)(void*, u32, locked_rect*, const void*,
                                       u32)>(src_texture, 19)(
        src_texture, slevel, &slr, nullptr, 0x10u);
    if (hr != k_ok || !slr.bits) return hr != k_ok ? hr : k_e_fail;
    // Copy the heights out first: source and destination may share the
    // bridge's CPU copy when they are the same texture.
    pix_view src;
    src.data = (u8*)slr.bits;
    src.fmt = sdesc.format;
    src.row_pitch = slr.pitch;
    src.slice_pitch = (i64)slr.pitch * sdesc.height;
    src.w = sdesc.width;
    src.h = sdesc.height;
    src.palette = (const u8*)src_palette;
    std::vector<float> heights((size_t)src.w * src.h);
    std::vector<float> alphas((size_t)src.w * src.h);
    for (u32 y = 0; y < src.h; ++y) {
      for (u32 x = 0; x < src.w; ++x) {
        float c[4];
        view_read(src, x, y, 0, c);
        float v = 0.0f;
        u32 n = 0;
        if (channel & 0x01u) { v += c[0]; ++n; }   // RED
        if (channel & 0x02u) { v += c[2]; ++n; }   // BLUE
        if (channel & 0x04u) { v += c[1]; ++n; }   // GREEN
        if (channel & 0x08u) { v += c[3]; ++n; }   // ALPHA
        if (channel & 0x10u) { v += luminance(c); ++n; }
        heights[(size_t)y * src.w + x] = n ? v / (float)n : 0.0f;
        alphas[(size_t)y * src.w + x] = c[3];
      }
    }
    slot<int (TRT_GUEST_ABI*)(void*, u32)>(src_texture, 20)(src_texture,
                                                            slevel);
    hr = slot<int (TRT_GUEST_ABI*)(void*, u32, locked_rect*, const void*, u32)>(
        texture, 19)(texture, li, &dlr, nullptr, 0);
    if (hr != k_ok || !dlr.bits) return hr != k_ok ? hr : k_e_fail;
    pix_view dst;
    dst.data = (u8*)dlr.bits;
    dst.fmt = ddesc.format;
    dst.row_pitch = dlr.pitch;
    dst.slice_pitch = (i64)dlr.pitch * ddesc.height;
    dst.w = ddesc.width;
    dst.h = ddesc.height;
    auto height_at = [&](i32 x, i32 y) {
      // D3DX_NORMALMAP_MIRROR_U/V, wrapping otherwise.
      auto wrap = [](i32 v, u32 n, bool mirror) {
        if (mirror) return map_index(v, n, true);
        i32 m = v % (i32)n;
        return m < 0 ? m + (i32)n : m;
      };
      const i32 mx = wrap(x, src.w, (flags & 0x00010000u) != 0);
      const i32 my = wrap(y, src.h, (flags & 0x00020000u) != 0);
      return heights[(size_t)my * src.w + mx];
    };
    const float sign = (flags & 0x00080000u) ? -1.0f : 1.0f;  // INVERTSIGN
    const bool signed_dst = ddesc.format == 60 || ddesc.format == 61 ||
                            ddesc.format == 62 || ddesc.format == 63 ||
                            ddesc.format == 64 || ddesc.format == 67 ||
                            ddesc.format == 110 || ddesc.format == 117;
    for (u32 y = 0; y < dst.h; ++y) {
      for (u32 x = 0; x < dst.w; ++x) {
        const i32 sx = (i32)((u64)x * src.w / dst.w);
        const i32 sy = (i32)((u64)y * src.h / dst.h);
        // Central differences of the height field; texture v runs
        // down, so a height rising down the image tilts the normal
        // toward -y in tangent space with green up.
        const float dx = (height_at(sx + 1, sy) - height_at(sx - 1, sy)) *
                         0.5f * amplitude;
        const float dy = (height_at(sx, sy + 1) - height_at(sx, sy - 1)) *
                         0.5f * amplitude;
        float nx = -dx * sign, ny = dy * sign, nz = 1.0f;
        const float len = sqrtf(nx * nx + ny * ny + nz * nz);
        nx /= len;
        ny /= len;
        nz /= len;
        float alpha = alphas[(size_t)sy * src.w + sx];
        if (flags & 0x00100000u) {  // COMPUTE_OCCLUSION
          // Horizon occlusion from the 8 neighbours: higher ground
          // around a texel occludes it.
          const float h0 = height_at(sx, sy);
          float occ = 0.0f;
          for (i32 j = -1; j <= 1; ++j)
            for (i32 i = -1; i <= 1; ++i) {
              if (!i && !j) continue;
              const float rise = (height_at(sx + i, sy + j) - h0) * amplitude;
              if (rise > 0.0f) occ += rise / sqrtf(1.0f + rise * rise);
            }
          alpha = clampf(1.0f - occ / 8.0f, 0.0f, 1.0f);
        }
        float c[4];
        if (signed_dst) {
          c[0] = nx; c[1] = ny; c[2] = nz; c[3] = alpha;
        } else {
          c[0] = nx * 0.5f + 0.5f;
          c[1] = ny * 0.5f + 0.5f;
          c[2] = nz * 0.5f + 0.5f;
          c[3] = alpha;
        }
        view_write(dst, x, y, 0, c);
      }
    }
    slot<int (TRT_GUEST_ABI*)(void*, u32)>(texture, 20)(texture, li);
  }
  return k_ok;
}

// ===========================================================================
// Cube / volume texture creation (Wine texture.c).  The plain forms are
// the Ex core with D3DX_DEFAULT everywhere, pool MANAGED, as in Wine.
// ===========================================================================
namespace {
create_params default_params() {
  return {k_default, k_default, k_default, k_default, 0,
          0,         1,         k_default, k_default, 0,
          nullptr,   nullptr};
}
int cube_from_file_a(void* dev, const char* path, create_params p, void** out) {
  if (!path || !out) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(path, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = create_cube_from_memory(dev, data, bytes, p, out);
  free(data);
  return hr;
}
int cube_from_file_w(void* dev, const u16* path, create_params p, void** out) {
  if (!path || !out) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(path, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = create_cube_from_memory(dev, data, bytes, p, out);
  free(data);
  return hr;
}
int volume_from_file_a(void* dev, const char* path, create_params p,
                       void** out) {
  if (!path || !out) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(path, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = create_volume_from_memory(dev, data, bytes, p, out);
  free(data);
  return hr;
}
int volume_from_file_w(void* dev, const u16* path, create_params p,
                       void** out) {
  if (!path || !out) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(path, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = create_volume_from_memory(dev, data, bytes, p, out);
  free(data);
  return hr;
}
}  // namespace

int TRT_GUEST_ABI dx_CreateCubeTextureFromFileInMemory(void* dev,
                                                       const void* data,
                                                       u32 bytes, void** out) {
  return create_cube_from_memory(dev, (const u8*)data, bytes,
                                 default_params(), out);
}
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileA(void* dev, const char* path,
                                                void** out) {
  return cube_from_file_a(dev, path, default_params(), out);
}
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileW(void* dev, const u16* path,
                                                void** out) {
  return cube_from_file_w(dev, path, default_params(), out);
}
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileExA(
    void* dev, const char* path, u32 size, u32 mip_levels, u32 usage,
    u32 format, u32 pool, u32 filter, u32 mip_filter, u32 color_key,
    void* src_info, void* palette, void** out) {
  create_params p{size,   size,   1,      mip_levels, usage,
                  format, pool,   filter, mip_filter, color_key,
                  (image_info*)src_info, (u8*)palette};
  return cube_from_file_a(dev, path, p, out);
}
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileExW(
    void* dev, const u16* path, u32 size, u32 mip_levels, u32 usage,
    u32 format, u32 pool, u32 filter, u32 mip_filter, u32 color_key,
    void* src_info, void* palette, void** out) {
  create_params p{size,   size,   1,      mip_levels, usage,
                  format, pool,   filter, mip_filter, color_key,
                  (image_info*)src_info, (u8*)palette};
  return cube_from_file_w(dev, path, p, out);
}

int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileInMemory(void* dev,
                                                         const void* data,
                                                         u32 bytes,
                                                         void** out) {
  return create_volume_from_memory(dev, (const u8*)data, bytes,
                                   default_params(), out);
}
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileA(void* dev, const char* path,
                                                  void** out) {
  return volume_from_file_a(dev, path, default_params(), out);
}
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileW(void* dev, const u16* path,
                                                  void** out) {
  return volume_from_file_w(dev, path, default_params(), out);
}
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileExA(
    void* dev, const char* path, u32 width, u32 height, u32 depth,
    u32 mip_levels, u32 usage, u32 format, u32 pool, u32 filter,
    u32 mip_filter, u32 color_key, void* src_info, void* palette, void** out) {
  create_params p{width,  height, depth,  mip_levels, usage,
                  format, pool,   filter, mip_filter, color_key,
                  (image_info*)src_info, (u8*)palette};
  return volume_from_file_a(dev, path, p, out);
}
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileExW(
    void* dev, const u16* path, u32 width, u32 height, u32 depth,
    u32 mip_levels, u32 usage, u32 format, u32 pool, u32 filter,
    u32 mip_filter, u32 color_key, void* src_info, void* palette, void** out) {
  create_params p{width,  height, depth,  mip_levels, usage,
                  format, pool,   filter, mip_filter, color_key,
                  (image_info*)src_info, (u8*)palette};
  return volume_from_file_w(dev, path, p, out);
}

// ===========================================================================
// Texture shaders + TX fill (Wine shader.c; FillVolumeTextureTX is a
// stub in Wine and real here)
// ===========================================================================
int TRT_GUEST_ABI dx_CreateTextureShader(const u32* function, void** out) {
  if (!function || !out) return k_d3derr_invalidcall;
  *out = nullptr;
  if (*function != 0x54580100u) return k_d3dxerr_invaliddata;  // TX_1
  const u32 size = dx_GetShaderSize(function);
  if (!size || size % 4) return k_d3dxerr_invaliddata;
  auto* ts = new texture_shader();
  ts->vtbl = g_texture_shader_vtbl;
  ts->code.assign(function, function + size / 4);
  const int hr = parse_texture_shader(ts);
  if (hr != k_ok) {
    delete ts;
    return hr;
  }
  *out = ts;
  return k_ok;
}
int TRT_GUEST_ABI dx_FillTextureTX(void* texture, void* shader) {
  texture_shader* ts = as_texture_shader(shader);
  if (!texture || !ts) return k_d3derr_invalidcall;
  return dx_FillTexture(texture, &tx_fill_2d, ts);
}
int TRT_GUEST_ABI dx_FillCubeTextureTX(void* cube, void* shader) {
  texture_shader* ts = as_texture_shader(shader);
  if (!cube || !ts) return k_d3derr_invalidcall;
  return dx_FillCubeTexture(cube, &tx_fill_3d, ts);
}
int TRT_GUEST_ABI dx_FillVolumeTextureTX(void* texture, void* shader) {
  texture_shader* ts = as_texture_shader(shader);
  if (!texture || !ts) return k_d3derr_invalidcall;
  return dx_FillVolumeTexture(texture, &tx_fill_3d, ts);
}

// ===========================================================================
// Load surface (Wine surface.c)
// ===========================================================================
int TRT_GUEST_ABI dx_LoadSurfaceFromMemory(void* dst_surface,
                                           const void* dst_palette,
                                           const void* dst_rect,
                                           const void* src_memory,
                                           u32 src_format, u32 src_pitch,
                                           const void* src_palette,
                                           const void* src_rect, u32 filter,
                                           u32 color_key) {
  if (!dst_surface || !src_memory || !src_rect) return k_d3derr_invalidcall;
  int hr = handle_load_filter(&filter);
  if (hr != k_ok) return hr;
  const rect_i& r = *(const rect_i*)src_rect;
  if (src_format == 0 || r.l >= r.r || r.t >= r.b) return k_e_fail;
  if (!format_known(src_format)) return k_e_notimpl;
  // Negative origins are allowed; only the size matters there.
  pix_view src;
  src.data = (u8*)src_memory;
  src.fmt = src_format;
  src.row_pitch = src_pitch;
  src.slice_pitch = (i64)src_pitch * r.b;
  src.ox = r.l < 0 ? 0 : (u32)r.l;
  src.oy = r.t < 0 ? 0 : (u32)r.t;
  src.w = (u32)(r.r - r.l);
  src.h = (u32)(r.b - r.t);
  src.palette = (const u8*)src_palette;
  return load_surface_from_view(dst_surface, (const u8*)dst_palette,
                                (const rect_i*)dst_rect, src, filter,
                                color_key);
}
int TRT_GUEST_ABI dx_LoadSurfaceFromFileInMemory(void* dst_surface,
                                                 const void* dst_palette,
                                                 const void* dst_rect,
                                                 const void* src_data,
                                                 u32 src_data_size,
                                                 const void* src_rect,
                                                 u32 filter, u32 color_key,
                                                 void* src_info) {
  return load_surface_from_file_memory(
      dst_surface, (const u8*)dst_palette, (const rect_i*)dst_rect,
      (const u8*)src_data, src_data_size, (const rect_i*)src_rect, filter,
      color_key, (image_info*)src_info);
}
int TRT_GUEST_ABI dx_LoadSurfaceFromFileA(void* dst_surface,
                                          const void* dst_palette,
                                          const void* dst_rect,
                                          const char* src_file,
                                          const void* src_rect, u32 filter,
                                          u32 color_key, void* src_info) {
  if (!src_file || !dst_surface) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(src_file, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = dx_LoadSurfaceFromFileInMemory(
      dst_surface, dst_palette, dst_rect, data, bytes, src_rect, filter,
      color_key, src_info);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadSurfaceFromFileW(void* dst_surface,
                                          const void* dst_palette,
                                          const void* dst_rect,
                                          const u16* src_file,
                                          const void* src_rect, u32 filter,
                                          u32 color_key, void* src_info) {
  if (!src_file || !dst_surface) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(src_file, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = dx_LoadSurfaceFromFileInMemory(
      dst_surface, dst_palette, dst_rect, data, bytes, src_rect, filter,
      color_key, src_info);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadSurfaceFromResourceA(void* dst_surface,
                                              const void* dst_palette,
                                              const void* dst_rect,
                                              void* src_module,
                                              const char* resource,
                                              const void* src_rect, u32 filter,
                                              u32 color_key, void* src_info) {
  if (!dst_surface) return k_d3derr_invalidcall;
  u8* data = nullptr;
  u32 bytes = 0;
  int hr = resource_to_memory(src_module, resource, false, &data, &bytes);
  if (hr != k_ok) return hr;
  hr = dx_LoadSurfaceFromFileInMemory(dst_surface, dst_palette, dst_rect, data,
                                      bytes, src_rect, filter, color_key,
                                      src_info);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadSurfaceFromResourceW(void* dst_surface,
                                              const void* dst_palette,
                                              const void* dst_rect,
                                              void* src_module,
                                              const u16* resource,
                                              const void* src_rect, u32 filter,
                                              u32 color_key, void* src_info) {
  if (!dst_surface) return k_d3derr_invalidcall;
  u8* data = nullptr;
  u32 bytes = 0;
  int hr = resource_to_memory(src_module, resource, true, &data, &bytes);
  if (hr != k_ok) return hr;
  hr = dx_LoadSurfaceFromFileInMemory(dst_surface, dst_palette, dst_rect, data,
                                      bytes, src_rect, filter, color_key,
                                      src_info);
  free(data);
  return hr;
}

// ===========================================================================
// Load volume (Wine volume.c)
// ===========================================================================
int TRT_GUEST_ABI dx_LoadVolumeFromMemory(void* dst_volume,
                                          const void* dst_palette,
                                          const void* dst_box,
                                          const void* src_memory,
                                          u32 src_format, u32 src_row_pitch,
                                          u32 src_slice_pitch,
                                          const void* src_palette,
                                          const void* src_box, u32 filter,
                                          u32 color_key) {
  if (!dst_volume || !src_memory || !src_box) return k_d3derr_invalidcall;
  const box_u& b = *(const box_u*)src_box;
  if (src_format == 0 || b.l >= b.r || b.t >= b.b || b.f >= b.back)
    return k_e_fail;
  int hr = handle_load_filter(&filter);
  if (hr != k_ok) return hr;
  if (!format_known(src_format)) return k_e_notimpl;
  pix_view src;
  src.data = (u8*)src_memory;
  src.fmt = src_format;
  src.row_pitch = src_row_pitch;
  src.slice_pitch = src_slice_pitch;
  src.ox = b.l;
  src.oy = b.t;
  src.oz = b.f;
  src.w = b.r - b.l;
  src.h = b.b - b.t;
  src.d = b.back - b.f;
  src.palette = (const u8*)src_palette;
  return load_volume_from_view(dst_volume, (const u8*)dst_palette,
                               (const box_u*)dst_box, src, filter, color_key);
}
int TRT_GUEST_ABI dx_LoadVolumeFromFileInMemory(void* dst_volume,
                                                const void* dst_palette,
                                                const void* dst_box,
                                                const void* src_data,
                                                u32 src_data_size,
                                                const void* src_box,
                                                u32 filter, u32 color_key,
                                                void* src_info) {
  return load_volume_from_file_memory(
      dst_volume, (const u8*)dst_palette, (const box_u*)dst_box,
      (const u8*)src_data, src_data_size, (const box_u*)src_box, filter,
      color_key, (image_info*)src_info);
}
int TRT_GUEST_ABI dx_LoadVolumeFromFileA(void* dst_volume,
                                         const void* dst_palette,
                                         const void* dst_box,
                                         const char* filename,
                                         const void* src_box, u32 filter,
                                         u32 color_key, void* src_info) {
  if (!dst_volume || !filename) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(filename, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = dx_LoadVolumeFromFileInMemory(
      dst_volume, dst_palette, dst_box, data, bytes, src_box, filter,
      color_key, src_info);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadVolumeFromFileW(void* dst_volume,
                                         const void* dst_palette,
                                         const void* dst_box,
                                         const u16* filename,
                                         const void* src_box, u32 filter,
                                         u32 color_key, void* src_info) {
  if (!dst_volume || !filename) return k_d3derr_invalidcall;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(filename, &bytes);
  if (!data) return k_d3dxerr_invaliddata;
  const int hr = dx_LoadVolumeFromFileInMemory(
      dst_volume, dst_palette, dst_box, data, bytes, src_box, filter,
      color_key, src_info);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadVolumeFromVolume(void* dst_volume,
                                          const void* dst_palette,
                                          const void* dst_box, void* src_volume,
                                          const void* src_palette,
                                          const void* src_box, u32 filter,
                                          u32 color_key) {
  if (!dst_volume || !src_volume) return k_d3derr_invalidcall;
  int hr = handle_load_filter(&filter);
  if (hr != k_ok) return hr;
  volume_lock lk;
  hr = lock_volume(src_volume, false, &lk);
  if (hr != k_ok) return hr;
  box_u box = {0, 0, lk.desc.width, lk.desc.height, 0, lk.desc.depth};
  if (src_box) box = *(const box_u*)src_box;
  if (box.l >= box.r || box.t >= box.b || box.f >= box.back ||
      box.r > lk.desc.width || box.b > lk.desc.height ||
      box.back > lk.desc.depth) {
    unlock_volume(&lk);
    return k_d3derr_invalidcall;
  }
  pix_view src = lk.view();
  src.ox = box.l;
  src.oy = box.t;
  src.oz = box.f;
  src.w = box.r - box.l;
  src.h = box.b - box.t;
  src.d = box.back - box.f;
  src.palette = (const u8*)src_palette;
  // Copy through a snapshot when both sides are the same volume, so a
  // shifted box does not smear.
  std::vector<u8> snapshot;
  if (dst_volume == src_volume) {
    const size_t n = (size_t)(lk.lb.slice_pitch > 0 ? lk.lb.slice_pitch : 0) *
                     lk.desc.depth;
    snapshot.assign((u8*)lk.lb.bits, (u8*)lk.lb.bits + n);
    src.data = snapshot.data();
  }
  hr = load_volume_from_view(dst_volume, (const u8*)dst_palette,
                             (const box_u*)dst_box, src, filter, color_key);
  unlock_volume(&lk);
  return hr;
}

// ===========================================================================
// Save surface / volume (Wine surface.c/volume.c)
// ===========================================================================
namespace {
int save_surface_bytes(void* src_surface, u32 file_format,
                       const void* src_palette, const void* src_rect,
                       std::vector<u8>* out) {
  if (!is_surface(src_surface) || file_format > 8)
    return k_d3derr_invalidcall;
  surface_lock lk;
  int hr = lock_surface(src_surface, false, &lk);
  if (hr != k_ok) return hr;
  if (!format_known(lk.desc.format)) {
    unlock_surface(&lk, false);
    return k_e_notimpl;
  }
  pix_view v = lk.view();
  v.palette = (const u8*)src_palette;
  if (src_rect) {
    const rect_i& r = *(const rect_i*)src_rect;
    if (r.l < 0 || r.t < 0 || r.l >= r.r || r.t >= r.b ||
        r.r > (i32)lk.desc.width || r.b > (i32)lk.desc.height) {
      unlock_surface(&lk, false);
      return k_d3derr_invalidcall;
    }
    v.ox = (u32)r.l;
    v.oy = (u32)r.t;
    v.w = (u32)(r.r - r.l);
    v.h = (u32)(r.b - r.t);
  }
  hr = encode_image(v, file_format, false, out);
  unlock_surface(&lk, false);
  return hr;
}
int save_volume_bytes(void* src_volume, u32 file_format,
                      const void* src_palette, const void* src_box,
                      std::vector<u8>* out) {
  if (!is_kind(src_volume, g_vol9_vtbl) || file_format > 8)
    return k_d3derr_invalidcall;
  volume_lock lk;
  int hr = lock_volume(src_volume, false, &lk);
  if (hr != k_ok) return hr;
  if (!format_known(lk.desc.format)) {
    unlock_volume(&lk);
    return k_e_notimpl;
  }
  pix_view v = lk.view();
  v.palette = (const u8*)src_palette;
  if (src_box) {
    const box_u& b = *(const box_u*)src_box;
    if (b.l >= b.r || b.r > lk.desc.width || b.t >= b.b ||
        b.b > lk.desc.height || b.f >= b.back || b.back > lk.desc.depth) {
      unlock_volume(&lk);
      return k_d3derr_invalidcall;
    }
    v.ox = b.l;
    v.oy = b.t;
    v.oz = b.f;
    v.w = b.r - b.l;
    v.h = b.b - b.t;
    v.d = b.back - b.f;
  }
  hr = encode_image(v, file_format, true, out);
  unlock_volume(&lk);
  return hr;
}
}  // namespace

int TRT_GUEST_ABI dx_SaveSurfaceToFileW(const u16* dst_filename,
                                        u32 file_format, void* src_surface,
                                        const void* src_palette,
                                        const void* src_rect) {
  if (!dst_filename) return k_d3derr_invalidcall;
  std::vector<u8> bytes;
  const int hr = save_surface_bytes(src_surface, file_format, src_palette,
                                    src_rect, &bytes);
  if (hr != k_ok) return hr;
  return write_guest_file_w(dst_filename, bytes.data(), (u32)bytes.size());
}
int TRT_GUEST_ABI dx_SaveVolumeToFileInMemory(void** dst_buffer,
                                              u32 file_format, void* src_volume,
                                              const void* src_palette,
                                              const void* src_box) {
  if (!dst_buffer) return k_d3derr_invalidcall;
  *dst_buffer = nullptr;
  std::vector<u8> bytes;
  const int hr =
      save_volume_bytes(src_volume, file_format, src_palette, src_box, &bytes);
  if (hr != k_ok) return hr;
  return buffer_from_bytes(bytes, dst_buffer);
}
int TRT_GUEST_ABI dx_SaveVolumeToFileA(const char* dst_filename,
                                       u32 file_format, void* src_volume,
                                       const void* src_palette,
                                       const void* src_box) {
  if (!dst_filename) return k_d3derr_invalidcall;
  std::vector<u8> bytes;
  const int hr =
      save_volume_bytes(src_volume, file_format, src_palette, src_box, &bytes);
  if (hr != k_ok) return hr;
  return write_guest_file(dst_filename, bytes.data(), (u32)bytes.size());
}
int TRT_GUEST_ABI dx_SaveVolumeToFileW(const u16* dst_filename,
                                       u32 file_format, void* src_volume,
                                       const void* src_palette,
                                       const void* src_box) {
  if (!dst_filename) return k_d3derr_invalidcall;
  std::vector<u8> bytes;
  const int hr =
      save_volume_bytes(src_volume, file_format, src_palette, src_box, &bytes);
  if (hr != k_ok) return hr;
  return write_guest_file_w(dst_filename, bytes.data(), (u32)bytes.size());
}

// ===========================================================================
// D3DXSHProjectCubeMap (Wine texture.c, itself based on Microsoft's
// MIT DirectXMath SHProjectCubeMap)
// ===========================================================================
int TRT_GUEST_ABI dx_SHProjectCubeMap(u32 order, void* texture, float* red,
                                      float* green, float* blue) {
  if (!texture || !red || order < 2 || order > 6)
    return k_d3derr_invalidcall;
  if (!is_kind(texture, g_cube9_vtbl)) return k_d3derr_invalidcall;
  const u32 order_square = order * order;
  memset(red, 0, order_square * sizeof(float));
  if (green) memset(green, 0, order_square * sizeof(float));
  if (blue) memset(blue, 0, order_square * sizeof(float));
  surface_desc desc{};
  int hr = slot<int (TRT_GUEST_ABI*)(void*, u32, surface_desc*)>(texture, 17)(
      texture, 0, &desc);
  if (hr != k_ok) return hr;
  if (!format_known(desc.format) || format_is_index(desc.format) ||
      is_dxt(desc.format))
    return k_d3derr_invalidcall;
  std::vector<float> temp(order_square);
  const float B = -1.0f + 1.0f / (float)desc.width;
  const float S = desc.width > 1
                      ? 2.0f * (1.0f - 1.0f / (float)desc.width) /
                            ((float)desc.width - 1.0f)
                      : 0.0f;
  float wt = 0.0f;
  for (u32 face = 0; face < 6; ++face) {
    locked_rect lr{};
    hr = slot<int (TRT_GUEST_ABI*)(void*, u32, u32, locked_rect*, const void*,
                                   u32)>(texture, 19)(
        texture, face, 0, &lr, nullptr, 0x10u);
    if (hr != k_ok || !lr.bits) return hr != k_ok ? hr : k_e_fail;
    pix_view v;
    v.data = (u8*)lr.bits;
    v.fmt = desc.format;
    v.row_pitch = lr.pitch;
    v.slice_pitch = (i64)lr.pitch * desc.height;
    v.w = desc.width;
    v.h = desc.height;
    for (u32 y = 0; y < desc.height; ++y) {
      for (u32 x = 0; x < desc.width; ++x) {
        const float u = (float)x * S + B;
        const float vv = (float)y * S + B;
        const float x3 = ((float)x * 2.0f + 1.0f) / (float)desc.width - 1.0f;
        const float y3 = ((float)y * 2.0f + 1.0f) / (float)desc.width - 1.0f;
        float dir[3];
        switch (face) {
          case 0: dir[0] = 1.0f; dir[1] = -y3; dir[2] = -x3; break;
          case 1: dir[0] = -1.0f; dir[1] = -y3; dir[2] = x3; break;
          case 2: dir[0] = x3; dir[1] = 1.0f; dir[2] = y3; break;
          case 3: dir[0] = x3; dir[1] = -1.0f; dir[2] = -y3; break;
          case 4: dir[0] = x3; dir[1] = -y3; dir[2] = 1.0f; break;
          default: dir[0] = -x3; dir[1] = -y3; dir[2] = -1.0f; break;
        }
        const float diff_solid =
            4.0f / ((1.0f + u * u + vv * vv) * sqrtf(1.0f + u * u + vv * vv));
        wt += diff_solid;
        const float len =
            sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
        for (float& c : dir) c /= len;
        dx_SHEvalDirection(temp.data(), order, dir);
        float colour[4];
        view_read(v, x, y, 0, colour);
        for (u32 i = 0; i < order_square; ++i) {
          red[i] += temp[i] * colour[0] * diff_solid;
          if (green) green[i] += temp[i] * colour[1] * diff_solid;
          if (blue) blue[i] += temp[i] * colour[2] * diff_solid;
        }
      }
    }
    slot<int (TRT_GUEST_ABI*)(void*, u32, u32)>(texture, 20)(texture, face, 0);
  }
  const float proj_normal = (4.0f * 3.14159265358979323846f) / wt;
  dx_SHScale(red, order, red, proj_normal);
  if (green) dx_SHScale(green, order, green, proj_normal);
  if (blue) dx_SHScale(blue, order, blue, proj_normal);
  return k_ok;
}

}  // extern "C"
