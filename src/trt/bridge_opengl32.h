// tiramisu/src/trt/bridge_opengl32.h
// OpenGL 1.x-4.x & WGL -> HLSL/D3D11 translation bridge.
// Translates fixed-function GL, immediate mode, VAOs/VBOs/EBOs/UBOs/FBOs,
// GLSL 110..460 shaders (via glsl_to_hlsl), compute dispatch, and WGL context
// lifecycle onto host D3D11 hooks (src/host/gl_backend.hpp).
#ifndef TIRAMISU_BRIDGE_OPENGL32_H
#define TIRAMISU_BRIDGE_OPENGL32_H

#include "trt.h"
#include "texture_formats.h"
#include "sampler_state.h"

#ifdef __cplusplus
extern "C" {
#endif

// Primitive modes sent to host draw hook (already converted to D3D-safe modes)
enum trt_gl_prim_mode : u32 {
  TRT_GL_PRIM_POINTS = 0,
  TRT_GL_PRIM_LINES = 1,
  TRT_GL_PRIM_LINE_STRIP = 3,
  TRT_GL_PRIM_TRIANGLES = 4,
  TRT_GL_PRIM_TRIANGLE_STRIP = 5,
};

enum trt_gl_tex_fmt : u32 {
  TRT_GL_TEX_RGBA8 = 0,
  TRT_GL_TEX_BGRA8 = 1,
  TRT_GL_TEX_SRGBA8 = 2,
  TRT_GL_TEX_RGBA16F = 3,
  TRT_GL_TEX_RGBA32F = 4,
  TRT_GL_TEX_R32F = 5,
  TRT_GL_TEX_D24S8 = 6,
  TRT_GL_TEX_BC1 = 7,
  TRT_GL_TEX_BC2 = 8,
  TRT_GL_TEX_BC3 = 9,
  TRT_GL_TEX_R8 = 10,
  // RGTC/BPTC + sRGB S3TC. Values double as tex_fmt_caps bit
  // positions in trt_gl_hooks (bit = 1u << fmt), so append only.
  TRT_GL_TEX_BC1_SRGB = 11,
  TRT_GL_TEX_BC2_SRGB = 12,
  TRT_GL_TEX_BC3_SRGB = 13,
  TRT_GL_TEX_BC4 = 14,
  TRT_GL_TEX_BC4_SNORM = 15,
  TRT_GL_TEX_BC5 = 16,
  TRT_GL_TEX_BC5_SNORM = 17,
  TRT_GL_TEX_BC6H_UF16 = 18,
  TRT_GL_TEX_BC6H_SF16 = 19,
  TRT_GL_TEX_BC7 = 20,
  TRT_GL_TEX_BC7_SRGB = 21,
};

#define TRT_GL_TEX_INVALID 0xFFFFFFFFu

// TRT tex fmt -> DXGI_FORMAT value for BC formats; 0 otherwise.
static inline u32 trt_gl_tex_fmt_dxgi(u32 fmt) {
  switch (fmt) {
    case TRT_GL_TEX_BC1: return TRT_DXGI_BC1_UNORM;
    case TRT_GL_TEX_BC2: return TRT_DXGI_BC2_UNORM;
    case TRT_GL_TEX_BC3: return TRT_DXGI_BC3_UNORM;
    case TRT_GL_TEX_BC1_SRGB: return TRT_DXGI_BC1_UNORM_SRGB;
    case TRT_GL_TEX_BC2_SRGB: return TRT_DXGI_BC2_UNORM_SRGB;
    case TRT_GL_TEX_BC3_SRGB: return TRT_DXGI_BC3_UNORM_SRGB;
    case TRT_GL_TEX_BC4: return TRT_DXGI_BC4_UNORM;
    case TRT_GL_TEX_BC4_SNORM: return TRT_DXGI_BC4_SNORM;
    case TRT_GL_TEX_BC5: return TRT_DXGI_BC5_UNORM;
    case TRT_GL_TEX_BC5_SNORM: return TRT_DXGI_BC5_SNORM;
    case TRT_GL_TEX_BC6H_UF16: return TRT_DXGI_BC6H_UF16;
    case TRT_GL_TEX_BC6H_SF16: return TRT_DXGI_BC6H_SF16;
    case TRT_GL_TEX_BC7: return TRT_DXGI_BC7_UNORM;
    case TRT_GL_TEX_BC7_SRGB: return TRT_DXGI_BC7_UNORM_SRGB;
    default: return 0u;
  }
}

// DXGI BC format -> TRT tex fmt; TRT_GL_TEX_INVALID when unmapped.
static inline u32 trt_gl_dxgi_to_tex_fmt(u32 dxgi) {
  switch (dxgi) {
    case TRT_DXGI_BC1_UNORM: return TRT_GL_TEX_BC1;
    case TRT_DXGI_BC2_UNORM: return TRT_GL_TEX_BC2;
    case TRT_DXGI_BC3_UNORM: return TRT_GL_TEX_BC3;
    case TRT_DXGI_BC1_UNORM_SRGB: return TRT_GL_TEX_BC1_SRGB;
    case TRT_DXGI_BC2_UNORM_SRGB: return TRT_GL_TEX_BC2_SRGB;
    case TRT_DXGI_BC3_UNORM_SRGB: return TRT_GL_TEX_BC3_SRGB;
    case TRT_DXGI_BC4_UNORM: return TRT_GL_TEX_BC4;
    case TRT_DXGI_BC4_SNORM: return TRT_GL_TEX_BC4_SNORM;
    case TRT_DXGI_BC5_UNORM: return TRT_GL_TEX_BC5;
    case TRT_DXGI_BC5_SNORM: return TRT_GL_TEX_BC5_SNORM;
    case TRT_DXGI_BC6H_UF16: return TRT_GL_TEX_BC6H_UF16;
    case TRT_DXGI_BC6H_SF16: return TRT_GL_TEX_BC6H_SF16;
    case TRT_DXGI_BC7_UNORM: return TRT_GL_TEX_BC7;
    case TRT_DXGI_BC7_UNORM_SRGB: return TRT_GL_TEX_BC7_SRGB;
    default: return TRT_GL_TEX_INVALID;
  }
}

// Bytes per 4x4 block; 0 when the format is not block-compressed.
static inline u32 trt_gl_tex_fmt_block_bytes(u32 fmt) {
  return trt_texfmt_dxgi_block_bytes(trt_gl_tex_fmt_dxgi(fmt));
}

enum trt_gl_tex_target : u32 {
  TRT_GL_TARGET_2D = 0,
  TRT_GL_TARGET_CUBE = 1,
  TRT_GL_TARGET_3D = 2,
  TRT_GL_TARGET_2D_ARRAY = 3,
};

enum trt_gl_buf_kind : u32 {
  TRT_GL_BUF_VERTEX = 0,
  TRT_GL_BUF_INDEX = 1,
  TRT_GL_BUF_UNIFORM = 2,
  TRT_GL_BUF_STORAGE = 3,
};

struct trt_gl_tex_desc {
  u32 target;
  u32 fmt;
  u32 w;
  u32 h;
  u32 depth;
  u32 mip_count;
  // Texture-object sampler state at upload time (informational; the
  // per-draw trt_gl_sampler_slot is authoritative because sampler
  // objects and later TexParameter calls override it).
  trt_sampler_desc sampler;
  // Sub-rectangle upload (glCompressedTexSubImage2D and friends):
  // when upload_w/upload_h are non-zero the data covers only this
  // rect of the mip level, at (upload_x, upload_y). Zero = whole level.
  u32 upload_x;
  u32 upload_y;
  u32 upload_w;
  u32 upload_h;
  // Multisample count for glTexImage2DMultisample. 0 or 1 = single-sampled;
  // >1 asks the host to create the resource with SampleDesc.Count = samples.
  u32 samples;
};

struct trt_gl_attrib_binding {
  u32 location;
  u32 vbo_gl;      // 0xFFFFFFFFu = use inline_vb attached to draw cmd
  u32 components;  // 1..4
  u32 gl_type;     // GL_FLOAT (0x1406), GL_UNSIGNED_BYTE (0x1401), etc.
  u8 normalized;
  u8 is_int;
  u8 divisor;
  u8 enabled;
  u32 stride;
  u32 offset;
};

struct trt_gl_render_state {
  u8 blend_en;
  u8 depth_test;
  u8 depth_write;
  u8 cull_en;
  u8 scissor_en;
  u8 stencil_en;
  u8 wireframe;
  u8 front_ccw;
  u8 color_mask;   // bit0=R, bit1=G, bit2=B, bit3=A
  u8 srgb_en;
  u8 pad[2];
  u32 blend_src_rgb;
  u32 blend_dst_rgb;
  u32 blend_src_a;
  u32 blend_dst_a;
  u32 blend_eq_rgb;
  u32 blend_eq_a;
  float blend_const[4];
  u32 depth_func;
  u32 cull_face;
  u32 stencil_func;
  int stencil_ref;
  u32 stencil_mask;
  u32 stencil_wmask;
  u32 stencil_sfail;
  u32 stencil_dpfail;
  u32 stencil_dppass;
  int vp[4];
  int sc[4];
  float depth_min;
  float depth_max;
};

struct trt_gl_sampler_slot {
  u32 gl_tex;
  // Full effective sampler state for this unit (sampler object if one
  // is bound, else the texture object's parameters), converted and
  // normalized by the bridge. flags may carry SRGB_SKIP_DECODE, which
  // the host honours by binding the texture's UNORM SRV.
  trt_sampler_desc sampler;
};

struct trt_gl_ubo_slot {
  u32 gl_buf;
  u32 offset;
  u32 size;
};

struct trt_gl_draw_cmd {
  u32 gl_prog;
  u32 prim_mode;   // trt_gl_prim_mode (D3D-safe)
  u8 indexed;
  u8 use_inline_idx;
  u8 pad[2];
  u32 idx_type;    // GL_UNSIGNED_SHORT (0x1403) or GL_UNSIGNED_INT (0x1405)
  u32 ibo_gl;
  u64 ibo_offset;
  const void* inline_idx;
  u32 inline_idx_bytes;
  u32 count;
  u32 first;
  u32 instance_count;
  int base_vertex;
  const void* inline_vb;
  u32 inline_vb_bytes;
  const trt_gl_attrib_binding* attribs;
  u32 attrib_count;
  u32 active_fbo;
  u32 draw_buf_count;
  u32 draw_bufs[8];
  const void* vs_cb0;
  u32 vs_cb0_bytes;
  const void* ps_cb0;
  u32 ps_cb0_bytes;
  trt_gl_sampler_slot vs_tex[16];
  u32 vs_tex_count;
  trt_gl_sampler_slot ps_tex[16];
  u32 ps_tex_count;
  trt_gl_ubo_slot ubos[14];
  u32 ubo_count;
  trt_gl_render_state rs;
};

// GL boxes start at bottom left. Compute the D3D top edge from the full
// texture, never from the smaller readback staging texture.
static inline bool trt_gl_box_top(u32 width, u32 height, int x, int y, int w, int h, u32* top) {
  if (x < 0 || y < 0 || w <= 0 || h <= 0 ||
      (u64)x + (u32)w > width || (u64)y + (u32)h > height) return false;
  *top = height - (u32)y - (u32)h;
  return true;
}

struct trt_gl_hooks {
  void* user;
  void (*clear)(u32 mask /*bit0=color, bit1=depth, bit2=stencil*/,
                const float rgba[4], float depth, int stencil, void* user);
  void (*viewport)(int x, int y, int w, int h, void* user);
  void (*swap_buffers)(u64 hwnd, void* user);
  u32 (*compile_program)(u32 gl_prog, const char* vs_hlsl, u32 vs_len,
                         const char* ps_hlsl, u32 ps_len, const char* cs_hlsl,
                         u32 cs_len, void* user);
  void (*delete_program)(u32 gl_prog, void* user);
  u32 (*sync_buffer)(u32 gl_buf, u32 kind, const void* data, u32 bytes,
                     u32 version, void* user);
  void (*delete_buffer)(u32 gl_buf, void* user);
  u32 (*sync_texture)(u32 gl_tex, const trt_gl_tex_desc* desc, const void* data,
                      u32 bytes, u32 mip, u32 layer, u32 version, void* user);
  void (*gen_mipmaps)(u32 gl_tex, void* user);
  void (*delete_texture)(u32 gl_tex, void* user);
  u32 (*sync_fbo)(u32 gl_fbo, const u32* color_tex, const u32* color_mip,
                  const u32* color_layer, u32 color_count, u32 depth_tex,
                  u32 stencil_tex, void* user);
  void (*delete_fbo)(u32 gl_fbo, void* user);
  bool (*read_pixels)(u32 fbo, int x, int y, int w, int h, void* out_rgba8,
                      void* user);
  bool (*write_pixels)(u32 fbo, int x, int y, int w, int h, const void* rgba8, void* user);
  void (*draw)(const trt_gl_draw_cmd* cmd, void* user);
  void (*dispatch_compute)(u32 gl_prog, u32 gx, u32 gy, u32 gz,
                           const void* cs_cb0, u32 cs_cb0_bytes,
                           const trt_gl_sampler_slot* texs, u32 tex_count,
                           const trt_gl_ubo_slot* ubos, u32 ubo_count,
                           const u32* image_uavs, u32 image_count, void* user);
  // Host texture-format support, bit (1u << fmt) per trt_gl_tex_fmt.
  // The bridge gates RGTC/BPTC/sRGB-S3TC advertisement and upload on
  // these bits: a format the host device cannot sample is reported
  // unsupported (no extension, GL_INVALID_ENUM) instead of uploading
  // into a texture creation that will fail. BC1/BC2/BC3 UNORM are
  // the baseline every D3D11 device here supports and are not gated.
  // Zero (offline tests, old hosts) = no BC4-BC7 support claimed.
  u32 tex_fmt_caps;
};

int trt_bridge_register_opengl32(void);
void* trt_gl_find_proc(const char* name);
void trt_gl_set_hooks(const trt_gl_hooks* hooks);
int trt_gl_render_hooks_present(void);
int trt_wgl_swap_buffers(void* hdc);

#ifdef __cplusplus
}
#endif

#endif
