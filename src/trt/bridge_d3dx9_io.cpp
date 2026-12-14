// bridge_d3dx9_io.cpp -- D3DX9 file/resource IO + shader queries + checks.
//
// Ported from Wine 12.0-rc1 (commit 42c95e6, https://github.com/wine-mirror/wine)
//   dlls/d3dx9_36/shader.c  (FindShaderComment, GetShaderSamplers,
//                            get_shader_semantics, GetShaderSize)
//   dlls/d3dx9_36/texture.c (FromFile/FromResource wrappers, GetImageInfo)
//   dlls/d3dx9_36/util.c    (D3DXGetDriverLevel)
//   dlls/d3dx9_36/core.c    (ID3DXBuffer layout)
// Tiramisu adaptation: file/resource reads go through the bridge's VFS and
// .rsrc surface; shader compile/assemble/preprocess delegate to the
// shader implementations in bridge_d3dx9.cpp; textures delegate to
// dx_CreateTextureFromFileInMemory / the device COM vtable.
//
// The A (ANSI) forms take char* paths/names; the W forms take u16*.
// HLSL source itself is always ANSI text, so the W shader forms read the
// file through the UTF-16 VFS path and hand the bytes to the ANSI core.
//
// SPDX-License-Identifier: LGPL-2.1-or-later (Wine portions)

#include "trt.h"
#include "bridge_res.h"
#include "bridge_d3d9.h"

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

extern "C" {

// ---- functions defined in bridge_d3dx9.cpp (extern "C" block) ----
int TRT_GUEST_ABI dx_AssembleShader(const char* src, u32 len, const void*,
                                    const void*, u32, void** code_out,
                                    void** errors_out);
int TRT_GUEST_ABI dx_PreprocessShader(const char* src, u32 len, const void*,
                                      const void*, void** code_out,
                                      void** errors_out);
int TRT_GUEST_ABI dx_CompileShader(const char* src, u32 len, const void* defs,
                                   const void* inc, const char* entry,
                                   const char* profile, u32 flags,
                                   void** pp_shader, void** pp_err,
                                   void** pp_ctab);
int TRT_GUEST_ABI dx_CreateTextureFromFileInMemory(void* dev, const void* data,
                                                   u32 bytes, void** out_tex);
int TRT_GUEST_ABI dx_CreateTextureFromFileInMemoryEx(
    void* dev, const void* data, u32 bytes, u32, u32, u32, u32, u32, u32, u32,
    u32, u32, void*, void*, void** out_tex);
extern const void* g_dxbuf_vtbl[5];
extern const void* g_tex9_vtbl[22];

// ---- file reads (bridge_d3dx.cpp) ----
u8* read_guest_file_utf8(const char* path, u32* size);
u8* read_guest_file_utf16(const u16* path, u32* size);

}  // extern "C"

namespace {

constexpr int E_NOTIMPL_DX = (int)0x80004001u;
constexpr int D3DERR_INVALIDCALL = (int)0x8876086cu;
constexpr int D3DXERR_INVALIDDATA = (int)0x88760b59u;
constexpr u32 kRtRcData = 10;

// D3DFORMAT (d3d9types.h, the values games pass)
constexpr u32 D3DFMT_UNKNOWN = 0;
constexpr u32 D3DFMT_A8R8G8B8 = 21;
constexpr u32 D3DFMT_X8R8G8B8 = 22;
constexpr u32 D3DFMT_DXT1 = 0x31545844u;  // 'DXT1'
constexpr u32 D3DFMT_DXT3 = 0x33545844u;  // 'DXT3'
constexpr u32 D3DFMT_DXT5 = 0x35545844u;  // 'DXT5'

// D3DXIMAGE_FILEFORMAT
constexpr u32 D3DXIFF_BMP = 0;
constexpr u32 D3DXIFF_TGA = 2;
constexpr u32 D3DXIFF_PNG = 3;
constexpr u32 D3DXIFF_DDS = 4;

// D3DRESOURCETYPE
constexpr u32 D3DRTYPE_TEXTURE = 3;

// D3DXIMAGE_INFO (d3dx9tex.h): 7 u32s, 28 bytes.
struct dx_image_info {
  u32 width, height, depth, mip_levels, format, resource_type, file_format;
};

// ---- resource -> memory (Wine shader.c load_resource_into_memory) ----
int res_to_mem(void* module, const void* name, int is_wide, u8** out_data,
               u32* out_len) {
  *out_data = nullptr;
  *out_len = 0;
  void* hsrc = nullptr;
  if (is_wide) {
    hsrc = trt_FindResourceW(module, (const u16*)name,
                             (const u16*)(uintptr_t)kRtRcData);
  } else {
    hsrc = trt_FindResourceA(module, (const char*)name,
                             (const char*)(uintptr_t)kRtRcData);
  }
  if (!hsrc) return D3DXERR_INVALIDDATA;
  const u32 len = trt_SizeofResource(module, hsrc);
  if (!len) return D3DXERR_INVALIDDATA;
  void* hglob = trt_LoadResource(module, hsrc);
  if (!hglob) return D3DXERR_INVALIDDATA;
  const void* locked = trt_LockResource(hglob);
  if (!locked) return D3DXERR_INVALIDDATA;
  u8* copy = (u8*)malloc(len);
  if (!copy) return (int)0x8007000eu;
  memcpy(copy, locked, len);
  *out_data = copy;
  *out_len = len;
  return 0;
}

// ---- image header parsing (D3DXGetImageInfo) ----
// Returns 0 on a recognised container, else a named failure.
int img_info_from_mem(const u8* d, u32 bytes, dx_image_info* info) {
  memset(info, 0, sizeof(*info));
  info->resource_type = D3DRTYPE_TEXTURE;
  info->depth = 1;
  info->mip_levels = 1;
  if (bytes >= 24 && memcmp(d, "\x89PNG", 4) == 0) {
    // PNG: IHDR at offset 16 (big-endian w/h), 8-bit RGBA -> A8R8G8B8.
    u32 w = ((u32)d[16] << 24) | ((u32)d[17] << 16) | ((u32)d[18] << 8) | d[19];
    u32 h = ((u32)d[20] << 24) | ((u32)d[21] << 16) | ((u32)d[22] << 8) | d[23];
    if (!w || !h) return D3DXERR_INVALIDDATA;
    info->width = w;
    info->height = h;
    info->format = D3DFMT_A8R8G8B8;
    info->file_format = D3DXIFF_PNG;
    return 0;
  }
  if (bytes >= 128 && memcmp(d, "DDS ", 4) == 0) {
    // DDS header: height@12, width@16, mipmaps@28, FourCC@84, RGB bitcount@92.
    u32 h, w, mips, fourcc, rgb_bits;
    memcpy(&h, d + 12, 4);
    memcpy(&w, d + 16, 4);
    memcpy(&mips, d + 28, 4);
    memcpy(&fourcc, d + 84, 4);
    memcpy(&rgb_bits, d + 92, 4);
    if (!w || !h) return D3DXERR_INVALIDDATA;
    info->width = w;
    info->height = h;
    info->mip_levels = mips ? mips : 1;
    info->file_format = D3DXIFF_DDS;
    if (fourcc == D3DFMT_DXT1 || fourcc == D3DFMT_DXT3 || fourcc == D3DFMT_DXT5)
      info->format = fourcc;
    else if (rgb_bits == 32)
      info->format = D3DFMT_A8R8G8B8;
    else
      info->format = D3DFMT_X8R8G8B8;
    return 0;
  }
  if (bytes >= 54 && d[0] == 'B' && d[1] == 'M') {
    u32 w;
    i32 h32;
    u16 bpp;
    memcpy(&w, d + 18, 4);
    memcpy(&h32, d + 22, 4);
    memcpy(&bpp, d + 28, 2);
    if (!w || !h32 || (bpp != 24 && bpp != 32)) return D3DXERR_INVALIDDATA;
    info->width = w;
    info->height = (u32)(h32 < 0 ? -h32 : h32);
    info->format = (bpp == 32) ? D3DFMT_A8R8G8B8 : D3DFMT_X8R8G8B8;
    info->file_format = D3DXIFF_BMP;
    return 0;
  }
  if (bytes >= 18 && d[1] == 2 && (d[16] == 24 || d[16] == 32)) {
    u32 w = (u32)d[12] | ((u32)d[13] << 8);
    u32 h = (u32)d[14] | ((u32)d[15] << 8);
    if (!w || !h) return D3DXERR_INVALIDDATA;
    info->width = w;
    info->height = h;
    info->format = (d[16] == 32) ? D3DFMT_A8R8G8B8 : D3DFMT_X8R8G8B8;
    info->file_format = D3DXIFF_TGA;
    return 0;
  }
  return D3DXERR_INVALIDDATA;
}

// ---- D3DSIO token constants (d3dx9shader.h / d3d9types.h) ----
constexpr u32 D3DSIO_END = 0x0000ffffu;
constexpr u32 D3DSIO_COMMENT = 0x0000fffeu;
constexpr u32 D3DSIO_DCL = 0x0000001fu;
constexpr u32 D3DSIO_DEF = 0x00000050u;
constexpr u32 D3DSIO_DEFB = 0x00000051u;
constexpr u32 D3DSIO_DEFI = 0x00000052u;
constexpr u32 D3DSI_OPCODE_MASK = 0x0000ffffu;
constexpr u32 D3DSI_COMMENTSIZE_MASK = 0x7fff0000u;
constexpr u32 D3DSI_COMMENTSIZE_SHIFT = 16;
constexpr u32 D3DSI_INSTLENGTH_MASK = 0x0f000000u;
constexpr u32 D3DSI_INSTLENGTH_SHIFT = 24;
// D3DSP register-type masks
constexpr u32 D3DSP_REGTYPE_MASK = 0x00000700u;
constexpr u32 D3DSP_REGTYPE_SHIFT = 8;
constexpr u32 D3DSP_REGTYPE_MASK2 = 0x00001800u;
constexpr u32 D3DSP_REGTYPE_SHIFT2 = 8;
constexpr u32 D3DSP_REGNUM_MASK = 0x000007ffu;
constexpr u32 D3DSP_DCL_USAGE_MASK = 0x0000000fu;
constexpr u32 D3DSP_DCL_USAGE_SHIFT = 0;
constexpr u32 D3DSP_DCL_USAGEINDEX_MASK = 0x000f0000u;
constexpr u32 D3DSP_DCL_USAGEINDEX_SHIFT = 16;
// D3DSPR register types
constexpr u32 D3DSPR_TEMP = 0;
constexpr u32 D3DSPR_INPUT = 1;
constexpr u32 D3DSPR_TEXTURE = 3;
constexpr u32 D3DSPR_RASTOUT = 4;
constexpr u32 D3DSPR_ATTROUT = 5;
constexpr u32 D3DSPR_OUTPUT = 6;
constexpr u32 D3DSPR_DEPTHOUT = 9;
// D3DDECLUSAGE
constexpr u32 D3DDECLUSAGE_POSITION = 0;
constexpr u32 D3DDECLUSAGE_PSIZE = 4;
constexpr u32 D3DDECLUSAGE_TEXCOORD = 5;
constexpr u32 D3DDECLUSAGE_COLOR = 10;
constexpr u32 D3DDECLUSAGE_FOG = 11;
constexpr u32 D3DDECLUSAGE_DEPTH = 12;

// D3DXSHADER_CONSTANTTABLE / CONSTANTINFO / TYPEINFO (d3dx9shader.h)
struct dx_ctab_header {
  u32 size;
  u32 creator;
  u32 version;
  u32 constants;
  u32 constant_info;
  u32 flags;
  u32 target;
};
struct dx_ctab_constinfo {
  u32 name;
  u16 register_set;
  u16 register_index;
  u16 register_count;
  u16 reserved;
  u32 type_info;
  u32 default_value;
};
struct dx_ctab_typeinfo {
  // d3dx9shader.h D3DXSHADER_TYPEINFO: Class first, then Type.
  u16 class_;  // D3DXPARAMETER_CLASS
  u16 type;  // D3DXPARAMETER_TYPE
  u16 rows;
  u16 columns;
  u16 elements;
  u16 struct_members;
  u32 struct_member_info;
};
// D3DXPARAMETER_TYPE sampler values
constexpr u16 D3DXPT_SAMPLER = 10;
constexpr u16 D3DXPT_SAMPLER1D = 11;
constexpr u16 D3DXPT_SAMPLER2D = 12;
constexpr u16 D3DXPT_SAMPLER3D = 13;
constexpr u16 D3DXPT_SAMPLERCUBE = 14;

// D3DXSEMANTIC (d3dx9shader.h): {UINT Usage; UINT UsageIndex;}
struct dx_semantic {
  u32 usage;
  u32 usage_index;
};

u32 get_instr_length(const u32* byte_code, u32 major, u32 /*minor*/) {
  const u32 opcode = *byte_code & 0xffffu;
  u32 len = 0;
  if (opcode == D3DSIO_COMMENT)
    return (*byte_code & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
  if (major > 1)
    return (*byte_code & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
  switch (opcode) {
    case D3DSIO_END:
      return 0;
    case D3DSIO_DEF:
    case D3DSIO_DEFI:
      return 5;
    case D3DSIO_DEFB:
      return 2;
    default:
      ++byte_code;
      while (*byte_code & 0x80000000u) {
        ++byte_code;
        ++len;
      }
  }
  return len;
}

}  // namespace

extern "C" {

// ============================================================================
// Shader FromFile / FromResource
// ============================================================================

int TRT_GUEST_ABI dx_AssembleShaderFromFileA(const char* path, const void* defs,
                                            const void* inc, u32 flags,
                                            void** shader, void** errors) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  if (!path) return D3DERR_INVALIDCALL;
  u32 len = 0;
  u8* data = read_guest_file_utf8(path, &len);
  if (!data) return (int)0x80070002;  // ERROR_FILE_NOT_FOUND
  const int rc = dx_AssembleShader((const char*)data, len, defs, inc, flags,
                                   shader, errors);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_AssembleShaderFromFileW(const u16* path, const void* defs,
                                            const void* inc, u32 flags,
                                            void** shader, void** errors) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  if (!path) return D3DERR_INVALIDCALL;
  u32 len = 0;
  u8* data = read_guest_file_utf16(path, &len);
  if (!data) return (int)0x80070002;
  const int rc = dx_AssembleShader((const char*)data, len, defs, inc, flags,
                                   shader, errors);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_AssembleShaderFromResourceA(void* module,
                                                const char* resource,
                                                const void* defs,
                                                const void* inc, u32 flags,
                                                void** shader, void** errors) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 0, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_AssembleShader((const char*)data, len, defs, inc, flags,
                                   shader, errors);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_AssembleShaderFromResourceW(void* module,
                                                const u16* resource,
                                                const void* defs,
                                                const void* inc, u32 flags,
                                                void** shader, void** errors) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 1, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_AssembleShader((const char*)data, len, defs, inc, flags,
                                   shader, errors);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_CompileShaderFromFileA(const char* path, const void* defs,
                                           const void* inc, const char* entry,
                                           const char* profile, u32 flags,
                                           void** shader, void** errors,
                                           void** ctab) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  if (ctab) *ctab = nullptr;
  if (!path) return D3DERR_INVALIDCALL;
  u32 len = 0;
  u8* data = read_guest_file_utf8(path, &len);
  if (!data) return (int)0x80070002;
  const int rc = dx_CompileShader((const char*)data, len, defs, inc, entry,
                                  profile, flags, shader, errors, ctab);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_CompileShaderFromFileW(const u16* path, const void* defs,
                                           const void* inc, const char* entry,
                                           const char* profile, u32 flags,
                                           void** shader, void** errors,
                                           void** ctab) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  if (ctab) *ctab = nullptr;
  if (!path) return D3DERR_INVALIDCALL;
  u32 len = 0;
  u8* data = read_guest_file_utf16(path, &len);
  if (!data) return (int)0x80070002;
  const int rc = dx_CompileShader((const char*)data, len, defs, inc, entry,
                                  profile, flags, shader, errors, ctab);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_CompileShaderFromResourceA(void* module,
                                               const char* resource,
                                               const void* defs,
                                               const void* inc,
                                               const char* entry,
                                               const char* profile, u32 flags,
                                               void** shader, void** errors,
                                               void** ctab) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  if (ctab) *ctab = nullptr;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 0, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_CompileShader((const char*)data, len, defs, inc, entry,
                                  profile, flags, shader, errors, ctab);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_CompileShaderFromResourceW(void* module,
                                               const u16* resource,
                                               const void* defs,
                                               const void* inc,
                                               const char* entry,
                                               const char* profile, u32 flags,
                                               void** shader, void** errors,
                                               void** ctab) {
  if (shader) *shader = nullptr;
  if (errors) *errors = nullptr;
  if (ctab) *ctab = nullptr;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 1, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_CompileShader((const char*)data, len, defs, inc, entry,
                                  profile, flags, shader, errors, ctab);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_PreprocessShaderFromFileA(const char* path,
                                              const void* defs,
                                              const void* inc, void** shader,
                                              void** errors) {
  if (!path) return D3DERR_INVALIDCALL;
  u32 len = 0;
  u8* data = read_guest_file_utf8(path, &len);
  if (!data) return (int)0x80070002;
  const int rc = dx_PreprocessShader((const char*)data, len, defs, inc, shader,
                                     errors);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_PreprocessShaderFromFileW(const u16* path,
                                              const void* defs,
                                              const void* inc, void** shader,
                                              void** errors) {
  if (!path) return D3DERR_INVALIDCALL;
  u32 len = 0;
  u8* data = read_guest_file_utf16(path, &len);
  if (!data) return (int)0x80070002;
  const int rc = dx_PreprocessShader((const char*)data, len, defs, inc, shader,
                                     errors);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_PreprocessShaderFromResourceA(void* module,
                                                  const char* resource,
                                                  const void* defs,
                                                  const void* inc,
                                                  void** shader,
                                                  void** errors) {
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 0, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_PreprocessShader((const char*)data, len, defs, inc, shader,
                                     errors);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_PreprocessShaderFromResourceW(void* module,
                                                  const u16* resource,
                                                  const void* defs,
                                                  const void* inc,
                                                  void** shader,
                                                  void** errors) {
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 1, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_PreprocessShader((const char*)data, len, defs, inc, shader,
                                     errors);
  free(data);
  return hr;
}

// ============================================================================
// Texture FromFile / FromResource (2D)
// ============================================================================

int TRT_GUEST_ABI dx_CreateTextureFromFileA(void* dev, const char* path,
                                           void** out_tex) {
  if (!path || !out_tex) return E_NOTIMPL_DX;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(path, &bytes);
  if (!data) return (int)0x80070002;
  const int rc = dx_CreateTextureFromFileInMemory(dev, data, bytes, out_tex);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_CreateTextureFromResourceA(void* dev, void* module,
                                               const char* resource,
                                               void** out_tex) {
  if (!out_tex) return E_NOTIMPL_DX;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 0, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_CreateTextureFromFileInMemory(dev, data, len, out_tex);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_CreateTextureFromResourceW(void* dev, void* module,
                                               const u16* resource,
                                               void** out_tex) {
  if (!out_tex) return E_NOTIMPL_DX;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 1, &data, &len);
  if (rc != 0) return rc;
  const int hr = dx_CreateTextureFromFileInMemory(dev, data, len, out_tex);
  free(data);
  return hr;
}

// The Ex size/format/filter/color-key requests remain advisory, matching
// the pre-existing FromFileInMemoryEx path: the image is decoded and
// uploaded at native size.  Source image info is still reported when the
// caller asks for it and the container header is recognised.
int TRT_GUEST_ABI dx_CreateTextureFromResourceExA(
    void* dev, void* module, const char* resource, u32, u32, u32, u32, u32,
    u32, u32, u32, u32, dx_image_info* src_info, void*, void** out_tex) {
  if (!out_tex) return E_NOTIMPL_DX;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 0, &data, &len);
  if (rc != 0) return rc;
  if (src_info) (void)img_info_from_mem(data, len, src_info);
  const int hr = dx_CreateTextureFromFileInMemory(dev, data, len, out_tex);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_CreateTextureFromResourceExW(
    void* dev, void* module, const u16* resource, u32, u32, u32, u32, u32,
    u32, u32, u32, u32, dx_image_info* src_info, void*, void** out_tex) {
  if (!out_tex) return E_NOTIMPL_DX;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 1, &data, &len);
  if (rc != 0) return rc;
  if (src_info) (void)img_info_from_mem(data, len, src_info);
  const int hr = dx_CreateTextureFromFileInMemory(dev, data, len, out_tex);
  free(data);
  return hr;
}

// ============================================================================
// D3DXCreateCubeTexture / D3DXCreateVolumeTexture (via the device vtable)
// Device vtable (bridge_d3d9.cpp): CreateTexture=23, CreateVolumeTexture=24,
// CreateCubeTexture=25. The device COM object is the guest's real device,
// so these return real COM cube/volume textures (g_cube9_vtbl /
// g_voltex9_vtbl), not bare handles.
// ============================================================================

int TRT_GUEST_ABI dx_CreateCubeTexture(void* dev, u32 edge, u32 levels,
                                      u32 usage, u32 fmt, u32 pool,
                                      void** out_tex) {
  if (!dev || !out_tex) return D3DERR_INVALIDCALL;
  *out_tex = nullptr;
  void** vt = *(void***)dev;
  if (!vt) return D3DERR_INVALIDCALL;
  auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32,
                                                  u32, void**, void**)>(vt[25]);
  if (!fn) return E_NOTIMPL_DX;
  return fn(dev, edge, levels, usage, fmt, pool, out_tex, nullptr);
}

int TRT_GUEST_ABI dx_CreateVolumeTexture(void* dev, u32 w, u32 h, u32 depth,
                                        u32 levels, u32 usage, u32 fmt,
                                        u32 pool, void** out_tex) {
  if (!dev || !out_tex) return D3DERR_INVALIDCALL;
  *out_tex = nullptr;
  void** vt = *(void***)dev;
  if (!vt) return D3DERR_INVALIDCALL;
  auto fn = reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32,
                                                  u32, u32, u32, void**,
                                                  void**)>(vt[24]);
  if (!fn) return E_NOTIMPL_DX;
  return fn(dev, w, h, depth, levels, usage, fmt, pool, out_tex, nullptr);
}

// ============================================================================
// D3DXGetImageInfo*
// ============================================================================

int TRT_GUEST_ABI dx_GetImageInfoFromFileInMemory(const void* data, u32 bytes,
                                                 dx_image_info* info) {
  if (!data || !bytes || !info) return D3DERR_INVALIDCALL;
  return img_info_from_mem((const u8*)data, bytes, info);
}

int TRT_GUEST_ABI dx_GetImageInfoFromFileA(const char* path,
                                          dx_image_info* info) {
  if (!path || !info) return D3DERR_INVALIDCALL;
  u32 bytes = 0;
  u8* data = read_guest_file_utf8(path, &bytes);
  if (!data) return (int)0x80070002;
  const int rc = img_info_from_mem(data, bytes, info);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_GetImageInfoFromFileW(const u16* path,
                                          dx_image_info* info) {
  if (!path || !info) return D3DERR_INVALIDCALL;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(path, &bytes);
  if (!data) return (int)0x80070002;
  const int rc = img_info_from_mem(data, bytes, info);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_GetImageInfoFromResourceA(void* module,
                                              const char* resource,
                                              dx_image_info* info) {
  if (!info) return D3DERR_INVALIDCALL;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 0, &data, &len);
  if (rc != 0) return rc;
  const int hr = img_info_from_mem(data, len, info);
  free(data);
  return hr;
}

int TRT_GUEST_ABI dx_GetImageInfoFromResourceW(void* module,
                                              const u16* resource,
                                              dx_image_info* info) {
  if (!info) return D3DERR_INVALIDCALL;
  u8* data = nullptr;
  u32 len = 0;
  const int rc = res_to_mem(module, resource, 1, &data, &len);
  if (rc != 0) return rc;
  const int hr = img_info_from_mem(data, len, info);
  free(data);
  return hr;
}

// ============================================================================
// D3DXCheck*TextureRequirements
// Wine's versions query device caps; this host is D3D11-backed with a 8192
// max texture edge and full A8R8G8B8 support, so the clamp is: dimensions
// into [1, 8192], UNKNOWN format -> A8R8G8B8, 0 mip levels -> 1.
// ============================================================================

int TRT_GUEST_ABI dx_CheckTextureRequirements(void* /*dev*/, u32* w, u32* h,
                                             u32* levels, u32 /*usage*/,
                                             u32* fmt, u32 /*pool*/) {
  if (!w || !h) return D3DERR_INVALIDCALL;
  if (*w == 0) *w = 1;
  if (*h == 0) *h = 1;
  if (*w > 8192) *w = 8192;
  if (*h > 8192) *h = 8192;
  if (levels && *levels == 0) *levels = 1;
  if (fmt && *fmt == D3DFMT_UNKNOWN) *fmt = D3DFMT_A8R8G8B8;
  return 0;
}

int TRT_GUEST_ABI dx_CheckCubeTextureRequirements(void* dev, u32* edge,
                                                 u32* levels, u32 usage,
                                                 u32* fmt, u32 pool) {
  u32 h = edge ? *edge : 0;
  const int rc = dx_CheckTextureRequirements(dev, edge, &h, levels, usage,
                                            fmt, pool);
  if (edge && h && *edge != h) *edge = (*edge < h) ? *edge : h;
  return rc;
}

int TRT_GUEST_ABI dx_CheckVolumeTextureRequirements(void* /*dev*/, u32* w,
                                                   u32* h, u32* depth,
                                                   u32* levels, u32 /*usage*/,
                                                   u32* fmt, u32 /*pool*/) {
  if (!w || !h || !depth) return D3DERR_INVALIDCALL;
  if (*w == 0) *w = 1;
  if (*h == 0) *h = 1;
  if (*depth == 0) *depth = 1;
  if (*w > 8192) *w = 8192;
  if (*h > 8192) *h = 8192;
  if (*depth > 512) *depth = 512;
  if (levels && *levels == 0) *levels = 1;
  if (fmt && *fmt == D3DFMT_UNKNOWN) *fmt = D3DFMT_A8R8G8B8;
  return 0;
}

// ============================================================================
// Shader queries (Wine dlls/d3dx9_36/shader.c)
// ============================================================================

u32 TRT_GUEST_ABI dx_GetShaderSize(const u32* byte_code) {
  const u32* ptr = byte_code;
  if (!ptr) return 0;
  while (*++ptr != D3DSIO_END) {
    if ((*ptr & D3DSI_OPCODE_MASK) == D3DSIO_COMMENT) {
      ptr += ((*ptr & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT);
    }
  }
  ++ptr;
  return (u32)(ptr - byte_code) * sizeof(*ptr);
}

int TRT_GUEST_ABI dx_FindShaderComment(const u32* byte_code, u32 fourcc,
                                      const void** data, u32* size) {
  const u32* ptr = byte_code;
  u32 version;
  if (data) *data = nullptr;
  if (size) *size = 0;
  if (!byte_code) return D3DERR_INVALIDCALL;
  version = *ptr >> 16;
  if (version != 0x4658 && version != 0x5458 && version != 0x7ffe &&
      version != 0x7fff && version != 0xfffe && version != 0xffff)
    return D3DXERR_INVALIDDATA;
  while (*++ptr != D3DSIO_END) {
    if ((*ptr & D3DSI_OPCODE_MASK) == D3DSIO_COMMENT) {
      const u32 comment_size =
          (*ptr & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
      if (*(ptr + 1) == fourcc) {
        const u32 ctab_size = (comment_size - 1) * sizeof(u32);
        const void* ctab_data = ptr + 2;
        if (size) *size = ctab_size;
        if (data) *data = ctab_data;
        return 0;
      }
      ptr += comment_size;
    }
  }
  return 1;  // S_FALSE
}

int TRT_GUEST_ABI dx_GetShaderSamplers(const u32* byte_code,
                                      const char** samplers, u32* count) {
  u32 sampler_count = 0;
  u32 size = 0;
  const char* data = nullptr;
  if (count) *count = 0;
  if (dx_FindShaderComment(byte_code, 0x42415443u /* 'CTAB' */,
                           (const void**)&data, &size) != 0)
    return 0;
  if (size < sizeof(dx_ctab_header)) return 0;
  const auto* ctab_header = (const dx_ctab_header*)data;
  if (ctab_header->size != sizeof(dx_ctab_header)) return 0;
  const auto* constant_info =
      (const dx_ctab_constinfo*)(data + ctab_header->constant_info);
  for (u32 i = 0; i < ctab_header->constants; i++) {
    const auto* type =
        (const dx_ctab_typeinfo*)(data + constant_info[i].type_info);
    if (type->type == D3DXPT_SAMPLER || type->type == D3DXPT_SAMPLER1D ||
        type->type == D3DXPT_SAMPLER2D || type->type == D3DXPT_SAMPLER3D ||
        type->type == D3DXPT_SAMPLERCUBE) {
      if (samplers) samplers[sampler_count] = data + constant_info[i].name;
      ++sampler_count;
    }
  }
  if (count) *count = sampler_count;
  return 0;
}

int TRT_GUEST_ABI dx_GetShaderSemantics(const u32* byte_code,
                                        dx_semantic* semantics, u32* count,
                                        int output) {
  static const u32 regtype_usage[] = {D3DDECLUSAGE_COLOR, D3DDECLUSAGE_COLOR, 0,
                                      D3DDECLUSAGE_TEXCOORD, 0,
                                      D3DDECLUSAGE_COLOR, D3DDECLUSAGE_TEXCOORD,
                                      0, 0, D3DDECLUSAGE_DEPTH};
  static const u32 rast_usage[] = {D3DDECLUSAGE_POSITION, D3DDECLUSAGE_FOG,
                                   D3DDECLUSAGE_PSIZE};
  u32 reg_type, usage, index, version_token;
  u32 major, minor, i = 0, j;
  int is_ps, has_dcl, depth = 0;
  u8 colors = 0, rastout = 0;
  u16 texcoords = 0;
  if (!byte_code) return D3DERR_INVALIDCALL;
  version_token = *byte_code;
  if ((version_token & 0xffff0000u) != 0xfffe0000u &&
      (version_token & 0xffff0000u) != 0xffff0000u)
    return D3DXERR_INVALIDDATA;
  major = (version_token >> 8) & 0xffu;
  minor = version_token & 0xffu;
  is_ps = (version_token >> 16) == 0xffff;
  ++byte_code;
  has_dcl = (!is_ps && (!output || major == 3)) || (is_ps && !output && major >= 2);
  while (*byte_code != D3DSIO_END) {
    if (has_dcl && (*byte_code & 0xffffu) == D3DSIO_DCL) {
      const u32 usage_token = byte_code[1];
      const u32 reg = byte_code[2];
      reg_type = ((reg & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
                 ((reg & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
      if (is_ps && !output && major == 2) {
        index = reg & D3DSP_REGNUM_MASK;
        if (reg_type >= sizeof(regtype_usage) / sizeof(regtype_usage[0]))
          reg_type = 0;
        usage = regtype_usage[reg_type];
        if (semantics) {
          semantics[i].usage = usage;
          semantics[i].usage_index = index;
        }
        ++i;
      } else if ((!output && reg_type == D3DSPR_INPUT) ||
                 (output && reg_type == D3DSPR_OUTPUT)) {
        if (semantics) {
          semantics[i].usage =
              (usage_token & D3DSP_DCL_USAGE_MASK) >> D3DSP_DCL_USAGE_SHIFT;
          semantics[i].usage_index =
              (usage_token & D3DSP_DCL_USAGEINDEX_MASK) >>
              D3DSP_DCL_USAGEINDEX_SHIFT;
        }
        ++i;
      }
      byte_code += 3;
    } else if (!has_dcl) {
      const u32 len = get_instr_length(byte_code, major, minor) + 1;
      switch (*byte_code & 0xffffu) {
        case D3DSIO_COMMENT:
        case D3DSIO_DEF:
        case D3DSIO_DEFB:
        case D3DSIO_DEFI:
          byte_code += len;
          break;
        default:
          ++byte_code;
          while (*byte_code & 0x80000000u) {
            reg_type = ((*byte_code & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
                       ((*byte_code & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
            index = *byte_code & D3DSP_REGNUM_MASK;
            if ((reg_type == D3DSPR_TEMP && is_ps && major == 1) ||
                (reg_type == D3DSPR_INPUT && is_ps) ||
                (reg_type == D3DSPR_TEXTURE && is_ps && !output) ||
                reg_type == D3DSPR_RASTOUT || reg_type == D3DSPR_ATTROUT ||
                reg_type == D3DSPR_OUTPUT || reg_type == D3DSPR_DEPTHOUT) {
              if (reg_type == D3DSPR_RASTOUT)
                rastout |= (u8)(1u << index);
              else if (reg_type == D3DSPR_DEPTHOUT)
                depth = 1;
              else if (reg_type == D3DSPR_TEXTURE || reg_type == D3DSPR_OUTPUT)
                texcoords |= (u16)(1u << index);
              else
                colors |= (u8)(1u << index);
            }
            ++byte_code;
          }
      }
    } else {
      byte_code += get_instr_length(byte_code, major, minor) + 1;
    }
  }
  if (!has_dcl) {
    i = j = 0;
    while (texcoords) {
      if (texcoords & 1) {
        if (semantics) {
          semantics[i].usage = D3DDECLUSAGE_TEXCOORD;
          semantics[i].usage_index = j;
        }
        ++i;
      }
      texcoords >>= 1;
      ++j;
    }
    j = 0;
    while (colors) {
      if (colors & 1) {
        if (semantics) {
          semantics[i].usage = D3DDECLUSAGE_COLOR;
          semantics[i].usage_index = j;
        }
        ++i;
      }
      colors >>= 1;
      ++j;
    }
    j = 0;
    while (rastout) {
      if (rastout & 1) {
        if (j >= sizeof(rast_usage) / sizeof(rast_usage[0]))
          usage = 0;
        else
          usage = rast_usage[j];
        if (semantics) {
          semantics[i].usage = usage;
          semantics[i].usage_index = 0;
        }
        ++i;
      }
      rastout >>= 1;
      ++j;
    }
    if (depth) {
      if (semantics) {
        semantics[i].usage = D3DDECLUSAGE_DEPTH;
        semantics[i].usage_index = 0;
      }
      ++i;
    }
  }
  if (count) *count = i;
  return 0;
}

int TRT_GUEST_ABI dx_GetShaderInputSemantics(const u32* byte_code,
                                            dx_semantic* semantics,
                                            u32* count) {
  return dx_GetShaderSemantics(byte_code, semantics, count, 0);
}

int TRT_GUEST_ABI dx_GetShaderOutputSemantics(const u32* byte_code,
                                             dx_semantic* semantics,
                                             u32* count) {
  return dx_GetShaderSemantics(byte_code, semantics, count, 1);
}

// The host backend is D3D11 with d3dcompiler_47, which compiles SM 3.0
// (the highest D3D9 shader model). Wine queries device caps for this;
// there is no caps query on this host, so the honest platform answer is
// the max model the compiler accepts.
const char* TRT_GUEST_ABI dx_GetPixelShaderProfile(void* device) {
  return device ? "ps_3_0" : nullptr;
}

const char* TRT_GUEST_ABI dx_GetVertexShaderProfile(void* device) {
  return device ? "vs_3_0" : nullptr;
}

// Wine dlls/d3dx9_36/util.c: "Returns always 900 (DX 9) for us".
u32 TRT_GUEST_ABI dx_GetDriverLevel(void* /*device*/) { return 900; }

}  // extern "C"
