// tiramisu/src/trt/bridge_d3dx9.cpp
// D3DX9 bridge (M6 coverage). See bridge_d3dx9.h.
//
// Calling convention: d3dx9 exports are __stdcall (the game's IAT points
// at stdcall thunks) — but per the ABI rule, anything the guest calls
// through its IAT must be TRT_GUEST_ABI (ms_abi). The import-library
// stubs the guest links against handle stdcall; our exports are what the
// loader binds, so they are TRT_GUEST_ABI.
//
// D3DXMatrix: row-major 4x4 float[16], all math exact (these are the
// functions engines rely on for handedness and projection).
// D3DXMatrixPerspectiveFovLH etc. take (out, ...) and write 16 floats.
#include "bridge_d3dx9.h"
#include "bridge_d3d9.h"
#include "bridge_img.h"
#include "trt.h"
#include "thunk.h"

#include <atomic>
#include <algorithm>
#include <cmath>
#include <sstream>
#include <string_view>
#include <vector>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

// The bridge's 2D-texture vtable (bridge_d3d9.cpp). Declared here, at
// global scope, so SaveTexture can tell a real texture COM object from a
// bare D3DX backend handle.
extern "C" const void* g_tex9_vtbl[22];

namespace {

constexpr int E_NOTIMPL_DX = (int)0x80004001;
constexpr i32 E_INVALIDARG_DX = (i32)0x80070057u;
constexpr i32 E_OUTOFMEMORY_DX = (i32)0x8007000Eu;
constexpr i32 E_FAIL_DX = (i32)0x80004005u;

enum d3dx_image_fileformat : u32 {
  D3DXIFF_BMP_ = 0,
  D3DXIFF_JPG_ = 1,
  D3DXIFF_TGA_ = 2,
  D3DXIFF_PNG_ = 3,
  D3DXIFF_DDS_ = 4,
  D3DXIFF_PPM_ = 5,
  D3DXIFF_DIB_ = 6,
  D3DXIFF_HDR_ = 7,
  D3DXIFF_PFM_ = 8,
};

void write_le16(u8* p, u16 v) {
  p[0] = (u8)(v & 0xFFu);
  p[1] = (u8)((v >> 8) & 0xFFu);
}

void write_le32(u8* p, u32 v) {
  p[0] = (u8)(v & 0xFFu);
  p[1] = (u8)((v >> 8) & 0xFFu);
  p[2] = (u8)((v >> 16) & 0xFFu);
  p[3] = (u8)((v >> 24) & 0xFFu);
}

u32 d3dfmt_bpp(u32 fmt) {
  switch (fmt) {
    case 50: return 1;  // D3DFMT_L8
    case 23:            // D3DFMT_R5G6B5
    case 24:            // D3DFMT_X1R5G5B5
    case 25:            // D3DFMT_A1R5G5B5
    case 26:            // D3DFMT_A4R4G4B4
      return 2;
    case 20: return 3;  // D3DFMT_R8G8B8
    case 21:            // D3DFMT_A8R8G8B8
    case 22:            // D3DFMT_X8R8G8B8
    case 32:            // D3DFMT_A8B8G8R8
    case 33:            // D3DFMT_X8B8G8R8
      return 4;
    default: return 0;
  }
}

void row_to_bgra(u32 fmt, const u8* src, u32 count, u8* dst) {
  if (fmt == 21u) {  // D3DFMT_A8R8G8B8 (already B,G,R,A in memory)
    memcpy(dst, src, (size_t)count * 4u);
    return;
  }
  for (u32 x = 0; x < count; ++x) {
    u8* d = dst + (size_t)x * 4u;
    switch (fmt) {
      case 22u: {  // D3DFMT_X8R8G8B8
        const u8* s = src + (size_t)x * 4u;
        d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 0xFFu;
        break;
      }
      case 20u: {  // D3DFMT_R8G8B8
        const u8* s = src + (size_t)x * 3u;
        d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 0xFFu;
        break;
      }
      case 32u: {  // D3DFMT_A8B8G8R8
        const u8* s = src + (size_t)x * 4u;
        d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3];
        break;
      }
      case 33u: {  // D3DFMT_X8B8G8R8
        const u8* s = src + (size_t)x * 4u;
        d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 0xFFu;
        break;
      }
      case 23u: {  // D3DFMT_R5G6B5
        u16 v;
        memcpy(&v, src + (size_t)x * 2u, 2);
        const u8 r = (u8)((v >> 11) & 0x1Fu);
        const u8 g = (u8)((v >> 5) & 0x3Fu);
        const u8 b = (u8)(v & 0x1Fu);
        d[0] = (u8)((b << 3) | (b >> 2));
        d[1] = (u8)((g << 2) | (g >> 4));
        d[2] = (u8)((r << 3) | (r >> 2));
        d[3] = 0xFFu;
        break;
      }
      case 24u:    // D3DFMT_X1R5G5B5
      case 25u: {  // D3DFMT_A1R5G5B5
        u16 v;
        memcpy(&v, src + (size_t)x * 2u, 2);
        const u8 r = (u8)((v >> 10) & 0x1Fu);
        const u8 g = (u8)((v >> 5) & 0x1Fu);
        const u8 b = (u8)(v & 0x1Fu);
        d[0] = (u8)((b << 3) | (b >> 2));
        d[1] = (u8)((g << 3) | (g >> 2));
        d[2] = (u8)((r << 3) | (r >> 2));
        d[3] = (fmt == 25u && !(v & 0x8000u)) ? 0x00u : 0xFFu;
        break;
      }
      case 26u: {  // D3DFMT_A4R4G4B4
        u16 v;
        memcpy(&v, src + (size_t)x * 2u, 2);
        const u8 a = (u8)((v >> 12) & 0xFu);
        const u8 r = (u8)((v >> 8) & 0xFu);
        const u8 g = (u8)((v >> 4) & 0xFu);
        const u8 b = (u8)(v & 0xFu);
        d[0] = (u8)((b << 4) | b);
        d[1] = (u8)((g << 4) | g);
        d[2] = (u8)((r << 4) | r);
        d[3] = (u8)((a << 4) | a);
        break;
      }
      case 50u: {  // D3DFMT_L8
        const u8 l = src[x];
        d[0] = l; d[1] = l; d[2] = l; d[3] = 0xFFu;
        break;
      }
    }
  }
}

void log_line(const char* s) { trt_core_log(s); }

// D3DXVECTOR4/D3DXMATRIX are float[4]/float[16]
typedef float vec4[4];
typedef float mat4[16];

void mat_identity(mat4 m) {
  for (int i = 0; i < 16; ++i) m[i] = 0.0f;
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}

// Wine d3dx9_36/main.c checks both versions. Each numbered DLL builds
// the same routine with its own D3DX_SDK_VERSION.
template<u32 Version>
int TRT_GUEST_ABI dx_check_version(u32 d3d_sdk, u32 d3dx_sdk) {
  return d3d_sdk == 32 && d3dx_sdk == Version;
}

}  // namespace

extern "C" {

// ---- matrix constructors ----
void TRT_GUEST_ABI dx_MatrixIdentity(mat4 out) { mat_identity(out); }

void TRT_GUEST_ABI dx_MatrixTranslate(mat4 out, float x, float y, float z) {
  mat_identity(out);
  out[12] = x;
  out[13] = y;
  out[14] = z;
}

void TRT_GUEST_ABI dx_MatrixScale(mat4 out, float x, float y, float z) {
  mat_identity(out);
  out[0] = x;
  out[5] = y;
  out[10] = z;
}

void TRT_GUEST_ABI dx_MatrixRotateX(mat4 out, float a) {
  const float c = cosf(a), s = sinf(a);
  mat_identity(out);
  out[5] = c; out[6] = s;
  out[9] = -s; out[10] = c;
}

void TRT_GUEST_ABI dx_MatrixRotateY(mat4 out, float a) {
  const float c = cosf(a), s = sinf(a);
  mat_identity(out);
  out[0] = c; out[2] = -s;
  out[8] = s; out[10] = c;
}

void TRT_GUEST_ABI dx_MatrixRotateZ(mat4 out, float a) {
  const float c = cosf(a), s = sinf(a);
  mat_identity(out);
  out[0] = c; out[1] = s;
  out[4] = -s; out[5] = c;
}

// D3DXMatrixMultiply: out = a * b (row-major, D3D convention)
void TRT_GUEST_ABI dx_MatrixMultiply(mat4 out, const mat4 a, const mat4 b) {
  mat4 r;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) {
      float v = 0.0f;
      for (int k = 0; k < 4; ++k) v += a[i * 4 + k] * b[k * 4 + j];
      r[i * 4 + j] = v;
    }
  memcpy(out, r, sizeof(mat4));
}

// D3DXMatrixPerspectiveFovLH(out, fovY, aspect, zn, zf)
void TRT_GUEST_ABI dx_MatrixPerspectiveFovLH(mat4 out, float fovy,
                                             float aspect, float zn,
                                             float zf) {
  for (int i = 0; i < 16; ++i) out[i] = 0.0f;
  const float y = 1.0f / tanf(fovy * 0.5f);
  const float x = y / aspect;
  out[0] = x;
  out[5] = y;
  out[10] = zf / (zf - zn);
  out[11] = 1.0f;
  out[14] = -zn * zf / (zf - zn);
}

// D3DXMatrixPerspectiveFovRH(out, fovY, aspect, zn, zf)
void TRT_GUEST_ABI dx_MatrixPerspectiveFovRH(mat4 out, float fovy,
                                             float aspect, float zn,
                                             float zf) {
  for (int i = 0; i < 16; ++i) out[i] = 0.0f;
  const float y = 1.0f / tanf(fovy * 0.5f);
  const float x = y / aspect;
  out[0] = x;
  out[5] = y;
  out[10] = zf / (zn - zf);
  out[11] = -1.0f;
  out[14] = zn * zf / (zn - zf);
}

// D3DXMatrixOrthoLH(out, w, h, zn, zf)
void TRT_GUEST_ABI dx_MatrixOrthoLH(mat4 out, float w, float h, float zn,
                                    float zf) {
  for (int i = 0; i < 16; ++i) out[i] = 0.0f;
  out[0] = 2.0f / w;
  out[5] = 2.0f / h;
  out[10] = 1.0f / (zf - zn);
  out[14] = zn / (zn - zf);
  out[15] = 1.0f;
}

// D3DXMatrixOrthoOffCenterLH(out, l, r, b, t, zn, zf)
void TRT_GUEST_ABI dx_MatrixOrthoOffCenterLH(mat4 out, float l, float r,
                                             float b, float t, float zn,
                                             float zf) {
  for (int i = 0; i < 16; ++i) out[i] = 0.0f;
  out[0] = 2.0f / (r - l);
  out[5] = 2.0f / (t - b);
  out[10] = 1.0f / (zf - zn);
  out[12] = (l + r) / (l - r);
  out[13] = (t + b) / (b - t);
  out[14] = zn / (zn - zf);
  out[15] = 1.0f;
}

// D3DXMatrixLookAtLH(out, eye, at, up)
void TRT_GUEST_ABI dx_MatrixLookAtLH(mat4 out, const vec4 eye,
                                     const vec4 at, const vec4 up) {
  float zx = eye[0] - at[0], zy = eye[1] - at[1], zz = eye[2] - at[2];
  float zl = sqrtf(zx * zx + zy * zy + zz * zz);
  if (zl > 0.0f) { zx /= zl; zy /= zl; zz /= zl; }
  float xx = up[1] * zz - up[2] * zy;
  float xy = up[2] * zx - up[0] * zz;
  float xz = up[0] * zy - up[1] * zx;
  float xl = sqrtf(xx * xx + xy * xy + xz * xz);
  if (xl > 0.0f) { xx /= xl; xy /= xl; xz /= xl; }
  const float yx = zy * xz - zz * xy;
  const float yy = zz * xx - zx * xz;
  const float yz = zx * xy - zy * xx;
  mat_identity(out);
  out[0] = xx; out[1] = yx; out[2] = zx;
  out[4] = xy; out[5] = yy; out[6] = zy;
  out[8] = xz; out[9] = yz; out[10] = zz;
  out[12] = -(xx * eye[0] + xy * eye[1] + xz * eye[2]);
  out[13] = -(yx * eye[0] + yy * eye[1] + yz * eye[2]);
  out[14] = -(zx * eye[0] + zy * eye[1] + zz * eye[2]);
}

// D3DXMatrixInverse(out, det_out, m) — full general 4x4 inverse
void TRT_GUEST_ABI dx_MatrixInverse(mat4 out, float* det_out,
                                    const mat4 m) {
  const float a0 = m[0]*m[5] - m[1]*m[4];
  const float a1 = m[0]*m[6] - m[2]*m[4];
  const float a2 = m[0]*m[7] - m[3]*m[4];
  const float a3 = m[1]*m[6] - m[2]*m[5];
  const float a4 = m[1]*m[7] - m[3]*m[5];
  const float a5 = m[2]*m[7] - m[3]*m[6];
  const float b0 = m[8]*m[13] - m[9]*m[12];
  const float b1 = m[8]*m[14] - m[10]*m[12];
  const float b2 = m[8]*m[15] - m[11]*m[12];
  const float b3 = m[9]*m[14] - m[10]*m[13];
  const float b4 = m[9]*m[15] - m[11]*m[13];
  const float b5 = m[10]*m[15] - m[11]*m[14];
  const float det = a0*b5 - a1*b4 + a2*b3 + a3*b2 - a4*b1 + a5*b0;
  if (det_out) *det_out = det;
  if (det == 0.0f) { for (int i = 0; i < 16; ++i) out[i] = 0.0f; return; }
  const float inv = 1.0f / det;
  out[0]  = ( m[5]*b5 - m[6]*b4 + m[7]*b3) * inv;
  out[1]  = (-m[1]*b5 + m[2]*b4 - m[3]*b3) * inv;
  out[2]  = ( m[13]*a5 - m[14]*a4 + m[15]*a3) * inv;
  out[3]  = (-m[9]*a5 + m[10]*a4 - m[11]*a3) * inv;
  out[4]  = (-m[4]*b5 + m[6]*b2 - m[7]*b1) * inv;
  out[5]  = ( m[0]*b5 - m[2]*b2 + m[3]*b1) * inv;
  out[6]  = (-m[12]*a5 + m[14]*a2 - m[15]*a1) * inv;
  out[7]  = ( m[8]*a5 - m[10]*a2 + m[11]*a1) * inv;
  out[8]  = ( m[4]*b4 - m[5]*b2 + m[7]*b0) * inv;
  out[9]  = (-m[0]*b4 + m[1]*b2 - m[3]*b0) * inv;
  out[10] = ( m[12]*a4 - m[13]*a2 + m[15]*a0) * inv;
  out[11] = (-m[8]*a4 + m[9]*a2 - m[11]*a0) * inv;
  out[12] = (-m[4]*b3 + m[5]*b1 - m[6]*b0) * inv;
  out[13] = ( m[0]*b3 - m[1]*b1 + m[2]*b0) * inv;
  out[14] = (-m[12]*a3 + m[13]*a1 - m[14]*a0) * inv;
  out[15] = ( m[8]*a3 - m[9]*a1 + m[10]*a0) * inv;
}

// D3DXMatrixTranspose
void TRT_GUEST_ABI dx_MatrixTranspose(mat4 out, const mat4 m) {
  mat4 r;
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j) r[i * 4 + j] = m[j * 4 + i];
  memcpy(out, r, sizeof(mat4));
}

// D3DXMatrixAffineTransformation(out, scale, rot_center, rot_q, trans)
// quaternion (x,y,z,w); rot_center/translation nullable vec3-as-vec4
void TRT_GUEST_ABI dx_MatrixAffineTransformation(mat4 out, float scale,
                                                 const vec4 rc,
                                                 const vec4 q,
                                                 const vec4 tr) {
  // build rotation from quaternion
  const float qx = q ? q[0] : 0.0f, qy = q ? q[1] : 0.0f;
  const float qz = q ? q[2] : 0.0f, qw = q ? q[3] : 1.0f;
  const float xx = qx*qx, yy = qy*qy, zz = qz*qz;
  mat_identity(out);
  out[0] = scale * (1 - 2*yy - 2*zz);
  out[1] = scale * (2*qx*qy - 2*qz*qw);
  out[2] = scale * (2*qx*qz + 2*qy*qw);
  out[4] = scale * (2*qx*qy + 2*qz*qw);
  out[5] = scale * (1 - 2*xx - 2*zz);
  out[6] = scale * (2*qy*qz - 2*qx*qw);
  out[8] = scale * (2*qx*qz - 2*qy*qw);
  out[9] = scale * (2*qy*qz + 2*qx*qw);
  out[10] = scale * (1 - 2*xx - 2*yy);
  if (rc) {
    // R*(S*c) - c
    const float cx = rc[0], cy = rc[1], cz = rc[2];
    out[12] = out[0]*cx + out[4]*cy + out[8]*cz - cx;
    out[13] = out[1]*cx + out[5]*cy + out[9]*cz - cy;
    out[14] = out[2]*cx + out[6]*cy + out[10]*cz - cz;
  }
  if (tr) {
    out[12] += tr[0];
    out[13] += tr[1];
    out[14] += tr[2];
  }
}

// D3DXVec4Transform(out, v, m)
void TRT_GUEST_ABI dx_Vec4Transform(vec4 out, const vec4 v, const mat4 m) {
  const float x = v[0], y = v[1], z = v[2], w = v[3];
  out[0] = x*m[0] + y*m[4] + z*m[8]  + w*m[12];
  out[1] = x*m[1] + y*m[5] + z*m[9]  + w*m[13];
  out[2] = x*m[2] + y*m[6] + z*m[10] + w*m[14];
  out[3] = x*m[3] + y*m[7] + z*m[11] + w*m[15];
}

void TRT_GUEST_ABI dx_Vec3TransformCoord(vec4 out, const vec4 v, const mat4 m) {
  if (!out || !v || !m) return;
  float x = v[0]*m[0] + v[1]*m[4] + v[2]*m[8]  + m[12];
  float y = v[0]*m[1] + v[1]*m[5] + v[2]*m[9]  + m[13];
  float z = v[0]*m[2] + v[1]*m[6] + v[2]*m[10] + m[14];
  float w = v[0]*m[3] + v[1]*m[7] + v[2]*m[11] + m[15];
  if (w != 0.0f && w != 1.0f) { x /= w; y /= w; z /= w; }
  out[0] = x; out[1] = y; out[2] = z;
}

void TRT_GUEST_ABI dx_Vec4Normalize(vec4 out, const vec4 v) {
  if (!out || !v) return;
  float len = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2] + v[3]*v[3]);
  if (len > 1e-12f) {
    float inv = 1.0f / len;
    out[0] = v[0]*inv; out[1] = v[1]*inv;
    out[2] = v[2]*inv; out[3] = v[3]*inv;
  } else {
    out[0] = out[1] = out[2] = out[3] = 0.0f;
  }
}

void TRT_GUEST_ABI dx_PlaneTransform(vec4 out, const vec4 p, const mat4 m) {
  if (!out || !p || !m) return;
  dx_Vec4Transform(out, p, m);
}

void TRT_GUEST_ABI dx_PlaneNormalize(vec4 out, const vec4 p) {
  if (!out || !p) return;
  float len = sqrtf(p[0]*p[0] + p[1]*p[1] + p[2]*p[2]);
  if (len > 1e-12f) {
    float inv = 1.0f / len;
    out[0] = p[0]*inv; out[1] = p[1]*inv;
    out[2] = p[2]*inv; out[3] = p[3]*inv;
  } else {
    out[0] = out[1] = out[2] = out[3] = 0.0f;
  }
}

void TRT_GUEST_ABI dx_MatrixOrthoOffCenterRH(mat4 out, float l, float r,
                                             float b, float t, float zn,
                                             float zf) {
  if (!out) return;
  memset(out, 0, sizeof(mat4));
  if (r == l || t == b || zf == zn) return;
  out[0] = 2.0f / (r - l);
  out[5] = 2.0f / (t - b);
  out[10] = 1.0f / (zn - zf);
  out[12] = (l + r) / (l - r);
  out[13] = (t + b) / (b - t);
  out[14] = zn / (zn - zf);
  out[15] = 1.0f;
}

void TRT_GUEST_ABI dx_MatrixPerspectiveOffCenterRH(mat4 out, float l, float r,
                                                   float b, float t, float zn,
                                                   float zf) {
  if (!out) return;
  memset(out, 0, sizeof(mat4));
  if (r == l || t == b || zf == zn) return;
  out[0] = (2.0f * zn) / (r - l);
  out[5] = (2.0f * zn) / (t - b);
  out[8] = (l + r) / (r - l);
  out[9] = (t + b) / (t - b);
  out[10] = zf / (zn - zf);
  out[11] = -1.0f;
  out[14] = (zn * zf) / (zn - zf);
}

void TRT_GUEST_ABI dx_MatrixPerspectiveRH(mat4 out, float w, float h,
                                          float zn, float zf) {
  if (!out) return;
  memset(out, 0, sizeof(mat4));
  if (w == 0.0f || h == 0.0f || zf == zn) return;
  out[0] = (2.0f * zn) / w;
  out[5] = (2.0f * zn) / h;
  out[10] = zf / (zn - zf);
  out[11] = -1.0f;
  out[14] = (zn * zf) / (zn - zf);
}

// D3DXVec3Normalize(out, v)
void TRT_GUEST_ABI dx_Vec3Normalize(vec4 out, const vec4 v) {
  const float l = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
  if (l > 0.0f) {
    out[0] = v[0] / l; out[1] = v[1] / l; out[2] = v[2] / l;
  } else {
    out[0] = out[1] = out[2] = 0.0f;
  }
}

// D3DXVec3Cross(out, a, b)
void TRT_GUEST_ABI dx_Vec3Cross(vec4 out, const vec4 a, const vec4 b) {
  out[0] = a[1]*b[2] - a[2]*b[1];
  out[1] = a[2]*b[0] - a[0]*b[2];
  out[2] = a[0]*b[1] - a[1]*b[0];
}

// D3DXVec3Dot
float TRT_GUEST_ABI dx_Vec3Dot(const vec4 a, const vec4 b) {
  return a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
}

// D3DXVec3Length
float TRT_GUEST_ABI dx_Vec3Length(const vec4 v) {
  return sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
}

// D3DXQuaternionRotationMatrix(out, m) — row-major D3D matrix
void TRT_GUEST_ABI dx_QuatRotationMatrix(vec4 out, const mat4 m) {
  const float tr = m[0] + m[5] + m[10];
  if (tr > 0.0f) {
    const float s = sqrtf(tr + 1.0f) * 2.0f;
    out[3] = 0.25f * s;
    out[0] = (m[9] - m[6]) / s;
    out[1] = (m[2] - m[8]) / s;
    out[2] = (m[4] - m[1]) / s;
  } else if (m[0] > m[5] && m[0] > m[10]) {
    const float s = sqrtf(1.0f + m[0] - m[5] - m[10]) * 2.0f;
    out[3] = (m[9] - m[6]) / s;
    out[0] = 0.25f * s;
    out[1] = (m[1] + m[2]) / s;
    out[2] = (m[4] + m[8]) / s;
  } else if (m[5] > m[10]) {
    const float s = sqrtf(1.0f + m[5] - m[0] - m[10]) * 2.0f;
    out[3] = (m[2] - m[8]) / s;
    out[0] = (m[1] + m[2]) / s;
    out[1] = 0.25f * s;
    out[2] = (m[6] + m[9]) / s;
  } else {
    const float s = sqrtf(1.0f + m[10] - m[0] - m[5]) * 2.0f;
    out[3] = (m[4] - m[1]) / s;
    out[0] = (m[4] + m[8]) / s;
    out[1] = (m[6] + m[9]) / s;
    out[2] = 0.25f * s;
  }
}

// D3DXQuaternionSlerp(out, a, b, t)
void TRT_GUEST_ABI dx_QuatSlerp(vec4 out, const vec4 a, const vec4 b,
                                float t) {
  float dot = a[0]*b[0] + a[1]*b[1] + a[2]*b[2] + a[3]*b[3];
  float b0 = b[0], b1 = b[1], b2 = b[2], b3 = b[3];
  if (dot < 0.0f) { dot = -dot; b0 = -b0; b1 = -b1; b2 = -b2; b3 = -b3; }
  float s0, s1;
  if (dot > 0.9995f) {
    s0 = 1.0f - t; s1 = t;
  } else {
    const float theta = acosf(dot);
    const float st = sinf(theta);
    s0 = sinf((1.0f - t) * theta) / st;
    s1 = sinf(t * theta) / st;
  }
  out[0] = a[0]*s0 + b0*s1;
  out[1] = a[1]*s0 + b1*s1;
  out[2] = a[2]*s0 + b2*s1;
  out[3] = a[3]*s0 + b3*s1;
}

// ---- texture/surface: marshalling to the d3d9 hooks ----
// D3DXCreateTextureFromFileInMemory(dev, data, size, &tex): the guest's
// file bytes are a full image (PNG/JPG/TGA/BMP/DDS). Parsing every
// container is out of scope here (M6); BMP and TGA headers are trivial
// and cover most 2D engines, DDS covers most 3D ones. Unparsed
// containers fail visibly.
struct tex_peek { u32 w, h, bpp, stride; const u8* px; };

// bridge_img.cpp: PNG + DDS -> RGBA8, plus the BC DDS header parser
// used for native pass-through below.

// forward: sprite-batch texture-size registry (defined with the sprite)
constexpr u32 k_sprite_max = 1024;
struct tex_size { d3d9_handle handle; u32 w, h; };
static tex_size g_tex_sizes[k_sprite_max];
static u32 g_tex_size_count = 0;

// Record (or refresh, if the backend reused a handle) a bare-handle
// texture's dimensions. Sprite drawing and D3DXFillTexture both need the
// size of textures D3DX created directly, not just uploaded images.
static void dx_record_tex_size(d3d9_handle handle, u32 w, u32 h) {
  for (u32 i = 0; i < g_tex_size_count; ++i) {
    if (g_tex_sizes[i].handle == handle) {
      g_tex_sizes[i].w = w;
      g_tex_sizes[i].h = h;
      return;
    }
  }
  if (g_tex_size_count < k_sprite_max) {
    g_tex_sizes[g_tex_size_count].handle = handle;
    g_tex_sizes[g_tex_size_count].w = w;
    g_tex_sizes[g_tex_size_count].h = h;
    ++g_tex_size_count;
  }
}

// shared upload: RGBA8 rows -> create_tex + lock + unlock
static int tex_upload_rgba(u32 w, u32 h, const u8* rgba, void** out_tex) {
  const d3d9_hooks* hk = trt_d3d9_hooks_get();
  if (!hk || !hk->create_tex) return E_NOTIMPL_DX;
  // D3DFMT_A8R8G8B8 = 21. The host backend maps it to
  // DXGI_FORMAT_B8G8R8A8_UNORM and uploads the locked bytes verbatim, so
  // the texture's memory order is B,G,R,A (little-endian 0xAARRGGBB),
  // not the decoder's R,G,B,A.
  const d3d9_handle th = hk->create_tex(w, h, 1, 0, 21, hk->user);
  if (th == D3D9_HANDLE_NULL) return E_NOTIMPL_DX;
  void* bits = hk->lock(th, 0, 0, w * h * 4, hk->user);
  if (bits) {
    u8* dst = (u8*)bits;
    for (size_t i = 0; i < (size_t)w * h; ++i) {
      dst[i * 4 + 0] = rgba[i * 4 + 2];
      dst[i * 4 + 1] = rgba[i * 4 + 1];
      dst[i * 4 + 2] = rgba[i * 4 + 0];
      dst[i * 4 + 3] = rgba[i * 4 + 3];
    }
    hk->unlock(th, hk->user);
  }
  // record the size for the sprite batch (D3DXCreateSprite's Draw needs
  // the tex dims when the src rect is 0)
  dx_record_tex_size(th, w, h);
  *out_tex = (void*)(uintptr_t)th;
  return 0;
}

// Native BC pass-through for a 2D DDS: create the texture in the
// file's own format (DXT1-5/ATI1/ATI2 fourcc; DX10 BC1-5 mapped to
// the fourcc) and upload every mip level's blocks verbatim. The
// host backend maps ATI1->BC4 / ATI2->BC5 / DXT2->BC2 / DXT4->BC3,
// so normal maps keep their channels instead of CPU-expanding.
// Returns false to fall back to the RGBA8 decode path (not BC, cube
// or volume, SNORM/BC6H/BC7 with no D3DFORMAT, truncated mips, or
// no host hooks).
static bool tex_upload_native_bc(const u8* d, u32 bytes, void** out_tex) {
  trt_dds_bc_info info;
  if (trt_dds_parse_bc(d, bytes, &info) != 0) return false;
  if (info.cube || info.volume || info.array_size != 1) return false;
  const u32 fmt = trt_texfmt_d3d9_block_bytes(info.fourcc)
                      ? info.fourcc
                      : trt_texfmt_dxgi_to_d3d9(info.dxgi_format);
  if (!fmt) return false;
  const d3d9_hooks* hk = trt_d3d9_hooks_get();
  if (!hk || !hk->create_tex || !hk->lock || !hk->unlock) return false;
  // Largest mip count fully present in the file.
  u32 usable = 0;
  u64 chain = 0;
  for (u32 l = 0; l < info.mips; ++l) {
    chain += trt_texfmt_bc_mip_bytes(info.block_bytes, info.w, info.h, l);
    if (info.data_offset + chain <= bytes) usable = l + 1;
    else break;
  }
  if (!usable) return false;
  const d3d9_handle th =
      hk->create_tex(info.w, info.h, usable, 0, fmt, hk->user);
  if (th == D3D9_HANDLE_NULL) return false;
  const u8* src = d + info.data_offset;
  for (u32 l = 0; l < usable; ++l) {
    const u64 mip_bytes =
        trt_texfmt_bc_mip_bytes(info.block_bytes, info.w, info.h, l);
    void* bits = hk->lock(th, l, 0, (u32)mip_bytes, hk->user);
    if (!bits) return false;
    memcpy(bits, src, (size_t)mip_bytes);
    hk->unlock(th, hk->user);
    src += mip_bytes;
  }
  dx_record_tex_size(th, info.w, info.h);
  *out_tex = (void*)(uintptr_t)th;
  return true;
}

int TRT_GUEST_ABI dx_CreateTextureFromFileInMemory(void* dev,
                                                   const void* data,
                                                   u32 bytes,
                                                   void** out_tex) {
  (void)dev;
  if (!data || !bytes || !out_tex) return E_NOTIMPL_DX;
  const u8* d = (const u8*)data;

  // Block-compressed DDS uploads natively (full mip chain, BC4/BC5
  // normal maps intact); everything else decodes to RGBA8.
  if (bytes >= 4 && memcmp(d, "DDS ", 4) == 0 &&
      tex_upload_native_bc(d, bytes, out_tex))
    return 0;

  // PNG + DDS first (the two containers every commercial engine ships)
  trt_img img{};
  if (bytes >= 8 && (memcmp(d, "\x89PNG", 4) == 0 || memcmp(d, "DDS ", 4) == 0)) {
    const int rc = trt_img_parse(d, bytes, &img);
    if (rc == 0) {
      const int up = tex_upload_rgba(img.w, img.h, img.rgba, out_tex);
      free(img.rgba);
      return up;
    }
    return rc;  // named failure from the parser
  }

  tex_peek t{};
  // BMP: 'BM' + 54-byte BITMAPINFOHEADER (most games use 32-bit BMPs)
  // NOTE: read the header fields with memcpy — the guest may hand us data at
  // ANY alignment (a u32 cast at +10/+18/+22 is UB; caught by UBSan).
  if (bytes >= 54 && d[0] == 'B' && d[1] == 'M') {
    u32 off; memcpy(&off, d + 10, 4);
    u32 w; memcpy(&w, d + 18, 4);
    i32 h32; memcpy(&h32, d + 22, 4);
    u16 bpp; memcpy(&bpp, d + 28, 2);
    if (w && h32 != 0 && (bpp == 24 || bpp == 32)) {
      t.w = w;
      t.h = (u32)(h32 < 0 ? -h32 : h32);
      t.bpp = bpp / 8;  // bytes per pixel for the row walk below
      t.stride = ((w * bpp + 31) / 32) * 4;  // BMP rows are 4-byte aligned
      t.px = d + off;
      char line[96];
      snprintf(line, sizeof(line), "d3dx9: BMP texture %ux%u %u-bpp",
               t.w, t.h, bpp);
      log_line(line);
    }
  }
  // TGA: 18-byte header, type 2 (uncompressed truecolor)
  else if (bytes >= 18 && d[1] == 2 && (d[16] == 24 || d[16] == 32)) {
    t.w = (u32)d[12] | ((u32)d[13] << 8);
    t.h = (u32)d[14] | ((u32)d[15] << 8);
    t.bpp = d[16] >= 32 ? 4 : (d[16] == 24 ? 3 : 0);
    t.stride = t.w * t.bpp;
    t.px = d + 18 + d[0];  // + id length
    char line[96];
    snprintf(line, sizeof(line), "d3dx9: TGA texture %ux%u", t.w, t.h);
    log_line(line);
  }
  if (!t.w || !t.h || !t.bpp || !t.px) {
    // not BMP/TGA/PNG/DDS: stb fallback inside trt_img_parse covers JPG,
    // GIF, PSD and exotic variants — try it before failing
    trt_img img{};
    const int rc = trt_img_parse(d, bytes, &img);
    if (rc == 0) {
      const int up = tex_upload_rgba(img.w, img.h, img.rgba, out_tex);
      free(img.rgba);
      return up;
    }
    char line[96];
    snprintf(line, sizeof(line),
             "d3dx9: CreateTextureFromFileInMemory (container unparsed)");
    log_line(line);
    return rc;  // the parser's named failure
  }
  // build an RGBA8 buffer from the BMP/TGA rows and use the shared upload
  u8* rgba = (u8*)malloc((size_t)t.w * t.h * 4);
  for (u32 y = 0; y < t.h; ++y) {
    // BMP bottom-up rows; TGA rows come top-down when the descriptor
    // bit says so — M6 treats both as top-down (t.px already normalized)
    const u8* src = t.px + (size_t)y * t.stride;
    u8* dst = rgba + (size_t)y * t.w * 4;
    // BMP/TGA store B,G,R(,A); the shared upload takes R,G,B,A.
    for (u32 x = 0; x < t.w; ++x) {
      dst[x*4+0] = src[x*t.bpp+2];
      dst[x*4+1] = src[x*t.bpp+1];
      dst[x*4+2] = src[x*t.bpp+0];
      dst[x*4+3] = (t.bpp == 4) ? src[x*4+3] : 0xFF;
    }
  }
  const int up = tex_upload_rgba(t.w, t.h, rgba, out_tex);
  free(rgba);
  return up;
}

// D3DXCreateTexture(dev, w, h, levels, usage, fmt, pool, tex)
int TRT_GUEST_ABI dx_CreateTexture(void* dev, u32 w, u32 h, u32 levels,
                                   u32 usage, u32 fmt, u32 pool,
                                   void** out_tex) {
  (void)dev; (void)usage; (void)pool;
  if (!out_tex) return E_NOTIMPL_DX;
  const d3d9_hooks* hk = trt_d3d9_hooks_get();
  if (!hk || !hk->create_tex) return E_NOTIMPL_DX;
  const d3d9_handle hres =
      hk->create_tex(w, h, levels ? levels : 1, usage, fmt, hk->user);
  if (hres == D3D9_HANDLE_NULL) return E_NOTIMPL_DX;
  dx_record_tex_size(hres, w, h);
  *out_tex = (void*)(uintptr_t)hres;
  return 0;
}

// ID3DXBuffer (Wine's d3dx9core.h, SDK order): QI(0) AR(1) Rel(2)
// GetBufferPointer(3) GetBufferSize(4). Games only read those two.
struct dxbuf {
  const void* vtbl;
  u32 ref;
  u32 bytes;
  // data follows
};

void* TRT_GUEST_ABI dxbuf_QI(void* self, const void*, void** ppv) {
  if (!ppv) return (void*)(uintptr_t)0x80070057;
  *(u32*)((u8*)self + 8) += 1;
  *ppv = self;
  return nullptr;
}
u32 TRT_GUEST_ABI dxbuf_AR(void* self) {
  return ++*(u32*)((u8*)self + 8);
}
u32 TRT_GUEST_ABI dxbuf_Rel(void* self) {
  u32* ref = (u32*)((u8*)self + 8);
  if (*ref) --*ref;
  if (*ref == 0) { free(self); return 0; }
  return *ref;
}
void* TRT_GUEST_ABI dxbuf_GetBufferPointer(void* self) {
  return (u8*)self + 16;  // after vtbl(8) + ref(4) + bytes(4)
}
u32 TRT_GUEST_ABI dxbuf_GetBufferSize(void* self) {
  return *(u32*)((u8*)self + 12);
}

const void* g_dxbuf_vtbl[5] = {
    (const void*)&dxbuf_QI,
    (const void*)&dxbuf_AR,
    (const void*)&dxbuf_Rel,
    (const void*)&dxbuf_GetBufferPointer,
    (const void*)&dxbuf_GetBufferSize,
};

// SM 2.0 token encoder for register-based arithmetic. A source buffer
// must never be handed to CreateShader as if it were executable tokens.
static dxbuf* shader_buffer(const void* data, u32 bytes) {
  if (!data || !bytes) return nullptr;
  auto* b = static_cast<dxbuf*>(malloc(sizeof(dxbuf) + bytes));
  if (!b) return nullptr;
  b->vtbl = g_dxbuf_vtbl;
  b->ref = 1;
  b->bytes = bytes;
  memcpy(b + 1, data, bytes);
  return b;
}

static int shader_error(void** errors, const char* why, int hr) {
  if (errors) *errors = shader_buffer(why, (u32)strlen(why) + 1);
  return hr;
}

static bool sm2_register(std::string word, bool vertex, bool dest, bool def, u32* token) {
  u32 mod = 0;
  if (!dest && word.starts_with('-')) {
    word.erase(0, 1);
    mod = 0x01000000;
  }
  const auto stop = word.find('.');
  u32 mask = dest ? 15 : 0xe4;
  if (stop != std::string::npos) {
    const std::string suffix = word.substr(stop + 1);
    if (def || suffix.empty() || suffix.size() > 4 ||
        (!dest && suffix.size() != 1 && suffix.size() != 4)) return false;
    mask = 0;
    for (size_t i=0; i<suffix.size(); ++i) {
      const auto n = std::string_view("xyzw").find(suffix[i]);
      if (n == std::string_view::npos) return false;
      if (dest) {
        if (mask >= (1u<<n)) return false;
        mask |= 1u<<n;
      } else mask |= suffix.size()==1 ? 0x55u*n : n<<(2*i);
    }
    word.resize(stop);
  }
  u32 type=0, index=0;
  if (word == "opos" && vertex && dest && !def) type=4;
  else {
    if (word.size() < 2 || word.size() > 4) return false;
    size_t off=1;
    if (word[0]=='r' && !def) type=0;
    else if (word[0]=='v' && !dest) type=1;
    else if (word[0]=='c' && (!dest || def)) type=2;
    else if (!vertex && dest && !def && word.starts_with("oc")) { type=8; off=2; }
    else return false;
    if (off == word.size()) return false;
    for (;off<word.size(); ++off) {
      if (word[off]<'0' || word[off]>'9') return false;
      index=index*10+(word[off]-'0');
    }
    if ((type==0 && index>=12) || (type==1 && index>=(vertex?16u:2u)) ||
        (type==2 && index>=(vertex?256u:32u)) || (type==8 && index>=4)) return false;
  }
  *token=0x80000000u|((type&7)<<28)|((type&24)<<8)|mod|(mask<<16)|index;
  return true;
}

static bool sm2_tokens(std::string source, std::vector<u32>& out) {
  if (!source.empty() && source.back()=='\0') source.pop_back();
  if (source.find('\0')!=std::string::npos) return false;
  bool vertex=false;
  unsigned instructions=0;
  std::istringstream lines(source);
  lines.imbue(std::locale::classic());
  for (std::string line; std::getline(lines,line); ) {
    auto comment = std::min(line.find("//"),line.find(';'));
    if (comment!=std::string::npos) line.resize(comment);
    for (char& ch:line) if (ch>='A' && ch<='Z') ch+='a'-'A';
    std::istringstream in(line);
    in.imbue(std::locale::classic());
    std::string op;
    if (!(in>>op)) continue;
    if (out.empty()) {
      vertex=op=="vs_2_0";
      if (!vertex && op!="ps_2_0") return false;
      out.push_back(vertex ? 0xfffe0200u : 0xffff0200u);
      if (!(in>>op)) continue;
    }
    struct instruction { const char* name; u32 opcode, count; };
    static constexpr instruction ops[]={
      {"def",81,5},{"mov",1,2},{"add",2,3},{"sub",3,3},{"mad",4,4},
      {"mul",5,3},{"dp3",8,3},{"dp4",9,3},{"min",10,3},{"max",11,3}};
    const instruction* spec=nullptr;
    for (auto& it:ops) if (op==it.name) spec=&it;
    if (!spec || ++instructions>(vertex?256u:64u)) return false;
    out.push_back(spec->opcode|(spec->count<<24));
    for (u32 i=0;i<spec->count;++i) {
      std::string word;
      if (!std::getline(in,word,',')) return false;
      if (i+1==spec->count && !in.eof()) return false;
      word.erase(0,word.find_first_not_of(" \r\t"));
      word.erase(word.find_last_not_of(" \r\t")+1);
      u32 token=0;
      if (op=="def" && i) {
        float val=0;
        std::istringstream number(word);
        number.imbue(std::locale::classic());
        if (!(number>>val) || !number.eof() || !std::isfinite(val)) return false;
        memcpy(&token,&val,sizeof(token));
      } else if (!sm2_register(word,vertex,!i,op=="def",&token)) return false;
      out.push_back(token);
    }
  }
  if (!instructions) return false;
  out.push_back(0xffffu);
  return true;
}

int TRT_GUEST_ABI dx_AssembleShader(const char* src, u32 len,
                                    const void* defs, const void* inc, u32 flags,
                                    void** code_out, void** errors_out) {
  if (errors_out) *errors_out=nullptr;
  if (!code_out) return (int)0x80070057;
  *code_out=nullptr;
  if (!src || !len) return (int)0x80070057;
  if (defs || inc || flags || len>1024*1024)
    return shader_error(errors_out,"Unsupported assembler options or size.",E_NOTIMPL_DX);
  std::vector<u32> words;
  if (!sm2_tokens(std::string(src,len),words))
    return shader_error(errors_out,"Invalid or unsupported SM 2.0 assembly.",(int)0x88760b59u);
  *code_out=shader_buffer(words.data(), (u32)words.size()*4);
  return *code_out ? 0 : (int)0x8007000eu;
}

// D3DXVec2TransformCoord(out, v, m): row-vector transform with w-divide,
// mirroring dx_Vec3TransformCoord above (D3DXMATRIX is row-major).
void TRT_GUEST_ABI dx_Vec2TransformCoord(vec4 out, const vec4 v, const mat4 m) {
  if (!out || !v || !m) return;
  float x = v[0]*m[0] + v[1]*m[4] + m[12];
  float y = v[0]*m[1] + v[1]*m[5] + m[13];
  float w = v[0]*m[3] + v[1]*m[7] + m[15];
  if (w != 0.0f && w != 1.0f) { x /= w; y /= w; }
  out[0] = x; out[1] = y;
}

// D3DXDebugMute(mute): silence D3DX debug output; returns the previous state.
static int g_d3dx_debug_mute = 0;
int TRT_GUEST_ABI dx_DebugMute(int mute) {
  const int prev = g_d3dx_debug_mute;
  g_d3dx_debug_mute = mute ? 1 : 0;
  return prev;
}

// D3DXPreprocessShader(src, len, defines, include, code, errors): source text — the d3dx9 bridge hands
// HLSL text to the console's real compiler, which applies the
// #define/#include directives itself, so the preprocessed text is the
// source unchanged, wrapped in the same ID3DXBuffer.
int TRT_GUEST_ABI dx_PreprocessShader(const char* src, u32 len,
                                      const void*, const void*,
                                      void** code_out, void** errors_out) {
  if (errors_out) *errors_out = nullptr;
  if (!code_out) return E_NOTIMPL_DX;
  *code_out = nullptr;
  if (!src || !len) return (int)0x80070057;
  *code_out = shader_buffer(src,len);
  if (!*code_out) return (int)0x8007000e;
  char line[80];
  snprintf(line, sizeof(line), "d3dx9: PreprocessShader %u bytes", len);
  log_line(line);
  return 0;
}

// ---- sprite (ID3DXSprite, SDK order per Wine's d3dx9core.h: 14 slots) ----
// QI AR Rel GetDevice GetTransform SetTransform SetWorldViewRH
// SetWorldViewLH Begin Draw Flush End OnLostDevice OnResetDevice

// sprite batch state: quads accumulate as XYZ|TEX1 verts (20 bytes each)
constexpr u32 k_sprite_vcount = k_sprite_max * 6;  // verts
static u8 g_sprite_verts[k_sprite_vcount * 20];
static u32 g_sprite_count = 0;
static void* g_sprite_tex = nullptr;

struct sprite_obj {
  const void* vtbl;
  u32 ref;
};

int TRT_GUEST_ABI dxs_QI(void* self, const void*, void** ppv) {
  if (!ppv) return (int)0x80070057;
  ((sprite_obj*)self)->ref++;
  *ppv = self;
  return 0;
}
u32 TRT_GUEST_ABI dxs_AR(void* self) { return ++((sprite_obj*)self)->ref; }
u32 TRT_GUEST_ABI dxs_Rel(void* self) {
  sprite_obj* o = (sprite_obj*)self;
  if (o->ref) --o->ref;
  if (o->ref == 0) { free(o); return 0; }
  return o->ref;
}
int TRT_GUEST_ABI dxs_Begin(void* /*self*/) {
  // reset the batch; quads accumulate until Flush/End
  g_sprite_count = 0;
  g_sprite_tex = nullptr;
  return 0;
}
int TRT_GUEST_ABI dxs_Draw(void* /*self*/, void* tex, const void* src_rect,
                           const void* center, const void* pos, u32 color) {
  // D3DXSPRITE texture-space quad: src rect (u32[4] = x,y,w,h in texels
  // or 0 = whole texture), position (float[3]), color (ARGB).
  // The batch: each draw appends 2 triangles (6 verts, FVF XYZ|TEX1).
  if (!tex || !pos) return 0;
  if (g_sprite_count >= k_sprite_max) return 0;  // batch full: dropped visibly
  // texture size: the d3d9 hooks don't expose tex dims; D3DX sprites
  // pass the src rect in texels — when it's 0 we need the size. Keep a
  // registration the texture-upload path fills (tex_upload_rgba records
  // the size per handle).
  u32 tw = 0, th = 0;
  const d3d9_handle thandle = (d3d9_handle)(uintptr_t)tex;
  for (u32 i = 0; i < k_sprite_max; ++i)
    if (g_tex_sizes[i].handle == thandle) { tw = g_tex_sizes[i].w; th = g_tex_sizes[i].h; break; }
  if (!tw || !th) return 0;  // unknown texture: dropped (log at Flush)
  u32 sx = 0, sy = 0, sw = tw, sh = th;
  if (src_rect) {
    const u32* r = (const u32*)src_rect;
    // RECT is i32[4]: left, top, right, bottom
    sx = (u32)r[0];
    sy = (u32)r[1];
    sw = (u32)(r[2] - r[0]);
    sh = (u32)(r[3] - r[1]);
  }
  const float* p = (const float*)pos;
  float cx = 0.0f, cy = 0.0f;
  if (center) {
    const float* c = (const float*)center;
    cx = c[0];
    cy = c[1];
  }
  // screen-space quad: texture is drawn 1:1 at pos (rotation via the
  // sprite transform is M-later; the D3DTS_WORLD hook covers most 2D UI)
  const float l = p[0] - cx, t = p[1] - cy;
  const float r = l + (float)sw, b = t + (float)sh;
  const float u0 = (float)sx / (float)tw, v0 = (float)sy / (float)th;
  const float u1 = (float)(sx + sw) / (float)tw, v1 = (float)(sy + sh) / (float)th;
  const float z = 0.5f;
  // FVF XYZ|TEX1: x,y,z,u,v = 5 floats = 20 bytes/vertex
  const u32 base = g_sprite_count * 6;
  struct sv { float x, y, z, u, v; };
  sv* q = (sv*)(g_sprite_verts + base * 5 * 4);
  const sv verts[6] = {
      {l, t, z, u0, v0}, {r, t, z, u1, v0}, {r, b, z, u1, v1},
      {l, t, z, u0, v0}, {r, b, z, u1, v1}, {l, b, z, u0, v1},
  };
  for (u32 i = 0; i < 6; ++i) q[i] = verts[i];
  g_sprite_tex = tex;
  ++g_sprite_count;
  (void)color;  // per-vertex tint: M-later (needs D3DCOLOR modulate)
  return 0;
}
int TRT_GUEST_ABI dxs_Flush(void* self) {
  (void)self;
  if (!g_sprite_count) return 0;
  const d3d9_hooks* hk = trt_d3d9_hooks_get();
  if (hk && hk->set_texture && hk->create_buf && hk->lock && hk->draw) {
    // upload the batch as a dynamic vertex buffer and draw TRIANGLELIST
    const u32 vcount = g_sprite_count * 6;
    const u32 vbytes = vcount * 20;
    const d3d9_handle vb = hk->create_buf(vbytes, 0, hk->user);
    if (vb != D3D9_HANDLE_NULL) {
      void* bits = hk->lock(vb, 0, 0, vbytes, hk->user);
      if (bits) {
        memcpy(bits, g_sprite_verts, vbytes);
        hk->unlock(vb, hk->user);
        hk->set_texture(0, (d3d9_handle)(uintptr_t)g_sprite_tex, hk->user);
        // FVF XYZ|TEX1 is set by the game between Begin/Draw in real
        // d3dx9; the bridge sets it here (host hook)
        if (hk->set_fvf) hk->set_fvf(0x142, hk->user);  // XYZ|TEX1
        hk->draw(4 /*TRIANGLELIST*/, vb, 0, 0, 0, vcount, 0,
                 g_sprite_count * 2, hk->user);
      }
    }
  }
  g_sprite_count = 0;
  return 0;
}
int TRT_GUEST_ABI dxs_End(void* self) {
  // End = Flush + restore device state (nothing to restore on the bridge)
  return dxs_Flush(self);
}
int TRT_GUEST_ABI dxs_OnResetDevice(void*) { return 0; }
int TRT_GUEST_ABI dxs_OnLostDevice(void*) { return 0; }
int TRT_GUEST_ABI dxs_GetDevice(void*, void** out) {
  if (out) *out = nullptr;
  return (int)0x80004005;
}
int TRT_GUEST_ABI dxs_GetTransform(void*, void*) {
  return E_NOTIMPL_DX;
}
int TRT_GUEST_ABI dxs_SetTransform(void*, const void*) { return 0; }
int TRT_GUEST_ABI dxs_SetWorldViewRH(void*, const void*, const void*) {
  return 0;
}
int TRT_GUEST_ABI dxs_SetWorldViewLH(void*, const void*, const void*) {
  return 0;
}

int TRT_GUEST_ABI dx_CreateSprite(void* dev, void** out_sprite) {
  (void)dev;
  if (!out_sprite) return (int)0x80070057;
  static const void* k_sprite_vtbl[14] = {
      (const void*)&dxs_QI,             // 0
      (const void*)&dxs_AR,             // 1
      (const void*)&dxs_Rel,            // 2
      (const void*)&dxs_GetDevice,      // 3
      (const void*)&dxs_GetTransform,   // 4
      (const void*)&dxs_SetTransform,   // 5
      (const void*)&dxs_SetWorldViewRH, // 6
      (const void*)&dxs_SetWorldViewLH, // 7
      (const void*)&dxs_Begin,          // 8
      (const void*)&dxs_Draw,           // 9
      (const void*)&dxs_Flush,          // 10
      (const void*)&dxs_End,            // 11
      (const void*)&dxs_OnLostDevice,   // 12
      (const void*)&dxs_OnResetDevice,  // 13
  };
  sprite_obj* s = (sprite_obj*)malloc(sizeof(sprite_obj));
  s->vtbl = k_sprite_vtbl;
  s->ref = 1;
  *out_sprite = s;
  char line[64];
  snprintf(line, sizeof(line), "d3dx9: CreateSprite");
  log_line(line);
  return 0;
}

// ---- D3DX8 adapters: same layouts for math/texture, but several entry
// points differ from D3DX9 and must not share the d3dx9 signature. ----
// D3DX8 AssembleShader/AssembleVertexShader/AssemblePixelShader:
// (src, len, flags, ppConstants, ppShader, ppErrors) -- 6 args, no
// defines/include (d3dx8shader.h). Constants table is not produced.
int TRT_GUEST_ABI dx8_AssembleShader(const char* src, u32 len, u32 flags,
                                     void** constants_out, void** code_out,
                                     void** errors_out) {
  if (constants_out) *constants_out = nullptr;
  return dx_AssembleShader(src, len, nullptr, nullptr, flags, code_out,
                           errors_out);
}
int TRT_GUEST_ABI dx8_check_version(u32 d3d_sdk, u32 /*d3dx_sdk*/) {
  return d3d_sdk == 32 || d3d_sdk == 8;
}
// ID3DXSprite8 (12 slots): Begin(3) Draw(4) DrawTransform(5)
// SetWorldViewLH(6) SetWorldViewRH(7) End(8) GetDevice(9) OnLost(10)
// OnReset(11). Draw8 carries scaling/rotationCenter/rotation/translation;
// the batcher honours translation+color (scaling/rotation not applied).
int TRT_GUEST_ABI dx8s_Draw(void* self, void* tex, const void* src_rect,
                            const void* /*scaling*/,
                            const void* /*rot_center*/, float /*rotation*/,
                            const void* translation, u32 color) {
  float pos[3] = {0.0f, 0.0f, 0.0f};
  if (translation) {
    pos[0] = ((const float*)translation)[0];
    pos[1] = ((const float*)translation)[1];
  }
  return dxs_Draw(self, tex, src_rect, nullptr, pos, color);
}
int TRT_GUEST_ABI dx8s_DrawTransform(void* self, void* tex,
                                     const void* src_rect,
                                     const void* matrix) {
  float pos[3] = {0.0f, 0.0f, 0.0f};
  if (matrix) {
    pos[0] = ((const float*)matrix)[12];
    pos[1] = ((const float*)matrix)[13];
    pos[2] = ((const float*)matrix)[14];
  }
  return dxs_Draw(self, tex, src_rect, nullptr, pos, 0xffffffffu);
}
int TRT_GUEST_ABI dx8_CreateSprite(void* dev, void** out_sprite) {
  (void)dev;
  if (!out_sprite) return (int)0x80070057;
  static const void* k_sprite8_vtbl[12] = {
      (const void*)&dxs_QI,             // 0
      (const void*)&dxs_AR,             // 1
      (const void*)&dxs_Rel,            // 2
      (const void*)&dxs_Begin,          // 3
      (const void*)&dx8s_Draw,          // 4
      (const void*)&dx8s_DrawTransform, // 5
      (const void*)&dxs_SetWorldViewLH, // 6
      (const void*)&dxs_SetWorldViewRH, // 7
      (const void*)&dxs_End,            // 8
      (const void*)&dxs_GetDevice,      // 9
      (const void*)&dxs_OnLostDevice,   // 10
      (const void*)&dxs_OnResetDevice,  // 11
  };
  sprite_obj* sp = (sprite_obj*)malloc(sizeof(sprite_obj));
  if (!sp) return (int)0x8007000e;
  sp->vtbl = k_sprite8_vtbl;
  sp->ref = 1;
  *out_sprite = sp;
  return 0;
}

u32 TRT_GUEST_ABI dx_GetShaderVersion(const u32* fn) {
  return fn ? *fn : 0u;
}

int TRT_GUEST_ABI dx_CompileShader(const char* src, u32 len, const void* defs,
                                   const void* inc, const char* entry,
                                   const char* profile, u32 flags,
                                   void** pp_shader, void** pp_err,
                                   void** pp_ctab) {
  if (pp_ctab) *pp_ctab = nullptr;
  if (pp_err) *pp_err = nullptr;
  if (!pp_shader) return E_NOTIMPL_DX;
  *pp_shader = nullptr;
  if (!src || !len || !entry || !*entry || !profile || !*profile)
    return shader_error(pp_err,"Invalid shader input or profile.",(int)0x80070057u);
  // Use the compiler installed by the swap chain. Report absence explicitly.
  extern void* trt_d3dx_get_compiler(void);
  using d3dcompile_t = int(TRT_GUEST_ABI*)(const void*, size_t, const void*,
                                           const void*, const void*,
                                           const char*, const char*, u32, u32,
                                           void**, void**);
  d3dcompile_t compile = (d3dcompile_t)trt_d3dx_get_compiler();
  if (compile && src && len && entry && profile) {
    void* blob = nullptr;
    void* err_blob = nullptr;
    const int hr = compile(src, len, nullptr, defs, inc, entry, profile,
                           flags, 0, &blob, &err_blob);
    auto blob_ptr = [](void* b) -> const void* {
      if (!b) return nullptr;
      void** vt = *(void***)b;
      return ((void*(TRT_GUEST_ABI*)(void*))vt[3])(b);
    };
    auto blob_size = [](void* b) -> u32 {
      if (!b) return 0;
      void** vt = *(void***)b;
      return (u32)((size_t(TRT_GUEST_ABI*)(void*))vt[4])(b);
    };
    auto blob_release = [](void* b) {
      if (!b) return;
      void** vt = *(void***)b;
      ((u32(TRT_GUEST_ABI*)(void*))vt[2])(b);
    };
    if (hr >= 0 && blob) {
      const u32 bytes = blob_size(blob);
      const void* raw = blob_ptr(blob);
      u32 version = 0, end = 0;
      if (raw && bytes >= 8 && !(bytes % 4)) {
        memcpy(&version,raw,4);
        memcpy(&end,(const u8*)raw + bytes - 4,4);
      }
      // Never hand source, DXBC containers or mismatched stages to a
      // DX9 token reader. The host compiler owns instruction validation.
      const u32 stage = version >> 16;
      if (end != 0xffffu || (stage != 0xfffe && stage != 0xffff) ||
          ((profile[0]=='v' || profile[0]=='V') && stage!=0xfffe) ||
          ((profile[0]=='p' || profile[0]=='P') && stage!=0xffff)) {
        blob_release(blob);
        blob_release(err_blob);
        return shader_error(pp_err,"Compiler produced invalid bytecode.",(int)0x80004005u);
      }
      dxbuf* b = (dxbuf*)malloc(sizeof(dxbuf) + bytes);
      if (!b) {
        blob_release(blob);
        blob_release(err_blob);
        return (int)0x8007000Eu;
      }
      b->vtbl = g_dxbuf_vtbl;
      b->ref = 1;
      b->bytes = bytes;
      memcpy(b + 1, blob_ptr(blob), bytes);
      *pp_shader = b;
      if (pp_ctab && bytes >= 4) {
        extern int TRT_GUEST_ABI dx_GetShaderConstantTable_real(
            const u32*, void**);
        dx_GetShaderConstantTable_real((const u32*)(b + 1), pp_ctab);
      }
      blob_release(blob);
      blob_release(err_blob);
      char line[128];
      snprintf(line, sizeof(line),
               "d3dx9: CompileShader %s %s -> %u bytes DX9 bytecode", entry,
               profile, bytes);
      log_line(line);
      return 0;
    }
    if (pp_err && err_blob) {
      const u32 bytes = blob_size(err_blob);
      dxbuf* b = (dxbuf*)malloc(sizeof(dxbuf) + bytes);
      if (b) {
        b->vtbl = g_dxbuf_vtbl;
        b->ref = 1;
        b->bytes = bytes;
        memcpy(b + 1, blob_ptr(err_blob), bytes);
        *pp_err = b;
      }
    }
    blob_release(blob);
    blob_release(err_blob);
    char line[128];
    snprintf(line, sizeof(line), "d3dx9: CompileShader %s %s hr=0x%x", entry,
             profile, hr);
    log_line(line);
    if (hr >= 0) {
      if (pp_err && *pp_err) return (int)0x80004005u;
      return shader_error(pp_err,"Compiler returned no bytecode.",(int)0x80004005u);
    }
    return hr;
  }
  return shader_error(pp_err,"No HLSL compiler is bound.",E_NOTIMPL_DX);
}

// ID3DXMatrixStack (18 COM slots matching d3dx9math.h order)
struct dx_mat_stack {
  const void* vtbl;
  u32 ref;
  int top;
  float mats[64][16];
};

static void ms_ident(float* m) {
  memset(m, 0, 16 * sizeof(float));
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}
static void ms_mul(float* out, const float* a, const float* b) {
  float r[16];
  for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 4; ++j)
      r[i * 4 + j] = a[i * 4 + 0] * b[0 * 4 + j] + a[i * 4 + 1] * b[1 * 4 + j] +
                     a[i * 4 + 2] * b[2 * 4 + j] + a[i * 4 + 3] * b[3 * 4 + j];
  memcpy(out, r, sizeof(r));
}
static i32 TRT_GUEST_ABI ms_QI(void* s, const void*, void** ppv) {
  if (!ppv) return (i32)0x80070057u;
  static_cast<dx_mat_stack*>(s)->ref++;
  *ppv = s;
  return 0;
}
static u32 TRT_GUEST_ABI ms_AR(void* s) { return ++static_cast<dx_mat_stack*>(s)->ref; }
static u32 TRT_GUEST_ABI ms_Rel(void* s) {
  auto* ms = static_cast<dx_mat_stack*>(s);
  if (ms->ref && --ms->ref == 0) { free(ms); return 0; }
  return ms->ref;
}
static i32 TRT_GUEST_ABI ms_Pop(void* s) {
  auto* ms = static_cast<dx_mat_stack*>(s);
  if (ms->top > 0) --ms->top;
  return 0;
}
static i32 TRT_GUEST_ABI ms_Push(void* s) {
  auto* ms = static_cast<dx_mat_stack*>(s);
  if (ms->top + 1 >= 64) return (i32)0x8007000Eu;
  memcpy(ms->mats[ms->top + 1], ms->mats[ms->top], 16 * sizeof(float));
  ms->top++;
  return 0;
}
static i32 TRT_GUEST_ABI ms_LoadIdentity(void* s) {
  ms_ident(static_cast<dx_mat_stack*>(s)->mats[static_cast<dx_mat_stack*>(s)->top]);
  return 0;
}
static i32 TRT_GUEST_ABI ms_LoadMatrix(void* s, const float* m) {
  if (!m) return (i32)0x80070057u;
  auto* ms = static_cast<dx_mat_stack*>(s);
  memcpy(ms->mats[ms->top], m, 16 * sizeof(float));
  return 0;
}
static i32 TRT_GUEST_ABI ms_MultMatrix(void* s, const float* m) {
  if (!m) return (i32)0x80070057u;
  auto* ms = static_cast<dx_mat_stack*>(s);
  ms_mul(ms->mats[ms->top], ms->mats[ms->top], m);
  return 0;
}
static i32 TRT_GUEST_ABI ms_MultMatrixLocal(void* s, const float* m) {
  if (!m) return (i32)0x80070057u;
  auto* ms = static_cast<dx_mat_stack*>(s);
  ms_mul(ms->mats[ms->top], m, ms->mats[ms->top]);
  return 0;
}
static void ms_build_rot_axis(float* out, const float* ax, float ang) {
  float x = ax ? ax[0] : 0.f, y = ax ? ax[1] : 0.f, z = ax ? ax[2] : 1.f;
  float len = sqrtf(x * x + y * y + z * z);
  if (len > 1e-12f) { x /= len; y /= len; z /= len; }
  float c = cosf(ang), s = sinf(ang), t = 1.0f - c;
  ms_ident(out);
  out[0] = t*x*x + c;   out[1] = t*x*y + s*z; out[2] = t*x*z - s*y;
  out[4] = t*x*y - s*z; out[5] = t*y*y + c;   out[6] = t*y*z + s*x;
  out[8] = t*x*z + s*y; out[9] = t*y*z - s*x; out[10] = t*z*z + c;
}
static i32 TRT_GUEST_ABI ms_RotateAxis(void* s, const float* ax, float ang) {
  float r[16]; ms_build_rot_axis(r, ax, ang);
  return ms_MultMatrix(s, r);
}
static i32 TRT_GUEST_ABI ms_RotateAxisLocal(void* s, const float* ax, float ang) {
  float r[16]; ms_build_rot_axis(r, ax, ang);
  return ms_MultMatrixLocal(s, r);
}
static void ms_build_ypr(float* out, float yaw, float pitch, float roll) {
  float ry[16], rx[16], rz[16], tmp[16];
  const float ay[3] = {0, 1, 0}, ax[3] = {1, 0, 0}, az[3] = {0, 0, 1};
  ms_build_rot_axis(rz, az, roll);
  ms_build_rot_axis(rx, ax, pitch);
  ms_build_rot_axis(ry, ay, yaw);
  ms_mul(tmp, rz, rx);
  ms_mul(out, tmp, ry);
}
static i32 TRT_GUEST_ABI ms_RotateYPR(void* s, float y, float p, float r) {
  float m[16]; ms_build_ypr(m, y, p, r); return ms_MultMatrix(s, m);
}
static i32 TRT_GUEST_ABI ms_RotateYPRLocal(void* s, float y, float p, float r) {
  float m[16]; ms_build_ypr(m, y, p, r); return ms_MultMatrixLocal(s, m);
}
static i32 TRT_GUEST_ABI ms_Scale(void* s, float x, float y, float z) {
  float m[16]; ms_ident(m); m[0] = x; m[5] = y; m[10] = z;
  return ms_MultMatrix(s, m);
}
static i32 TRT_GUEST_ABI ms_ScaleLocal(void* s, float x, float y, float z) {
  float m[16]; ms_ident(m); m[0] = x; m[5] = y; m[10] = z;
  return ms_MultMatrixLocal(s, m);
}
static i32 TRT_GUEST_ABI ms_Translate(void* s, float x, float y, float z) {
  float m[16]; ms_ident(m); m[12] = x; m[13] = y; m[14] = z;
  return ms_MultMatrix(s, m);
}
static i32 TRT_GUEST_ABI ms_TranslateLocal(void* s, float x, float y, float z) {
  float m[16]; ms_ident(m); m[12] = x; m[13] = y; m[14] = z;
  return ms_MultMatrixLocal(s, m);
}
static float* TRT_GUEST_ABI ms_GetTop(void* s) {
  auto* ms = static_cast<dx_mat_stack*>(s);
  return ms->mats[ms->top];
}

static const void* g_mat_stack_vtbl[18] = {
    (const void*)&ms_QI, (const void*)&ms_AR, (const void*)&ms_Rel,
    (const void*)&ms_Pop, (const void*)&ms_Push, (const void*)&ms_LoadIdentity,
    (const void*)&ms_LoadMatrix, (const void*)&ms_MultMatrix,
    (const void*)&ms_MultMatrixLocal, (const void*)&ms_RotateAxis,
    (const void*)&ms_RotateAxisLocal, (const void*)&ms_RotateYPR,
    (const void*)&ms_RotateYPRLocal, (const void*)&ms_Scale,
    (const void*)&ms_ScaleLocal, (const void*)&ms_Translate,
    (const void*)&ms_TranslateLocal, (const void*)&ms_GetTop,
};

int TRT_GUEST_ABI dx_CreateMatrixStack(u32 /*flags*/, void** pp_stack) {
  if (!pp_stack) return (int)0x80070057u;
  auto* ms = (dx_mat_stack*)calloc(1, sizeof(dx_mat_stack));
  if (!ms) { *pp_stack = nullptr; return (int)0x8007000Eu; }
  ms->vtbl = g_mat_stack_vtbl;
  ms->ref = 1;
  ms->top = 0;
  ms_ident(ms->mats[0]);
  *pp_stack = ms;
  return 0;
}

// ---- Ex / file texture forms (Sonic Adventure DX import set) ----
// Defined in bridge_d3dx.cpp: reads a guest file through the VFS.
u8* read_guest_file_utf16(const u16* path, u32* size);

// The Ex form's size/format/filter requests are advisory here: the base
// path decodes the image and creates the texture at native size, which is
// what D3DX_DEFAULT asks for; explicit-size resampling is a later batch.
int TRT_GUEST_ABI dx_CreateTextureFromFileInMemoryEx(
    void* dev, const void* data, u32 bytes, u32, u32, u32, u32, u32, u32, u32,
    u32, u32, void*, void*, void** out_tex) {
  return dx_CreateTextureFromFileInMemory(dev, data, bytes, out_tex);
}

int TRT_GUEST_ABI dx_CreateTextureFromFileW(void* dev, const u16* path,
                                            void** out_tex) {
  if (!path || !out_tex) return E_NOTIMPL_DX;
  u32 bytes = 0;
  u8* data = read_guest_file_utf16(path, &bytes);
  if (!data) return (int)0x80070002;  // ERROR_FILE_NOT_FOUND
  const int rc = dx_CreateTextureFromFileInMemory(dev, data, bytes, out_tex);
  free(data);
  return rc;
}

int TRT_GUEST_ABI dx_CreateTextureFromFileExW(
    void* dev, const u16* path, u32, u32, u32, u32, u32, u32, u32, u32, u32,
    void*, void*, void** out_tex) {
  return dx_CreateTextureFromFileW(dev, path, out_tex);
}

// Visible-failure stubs: the import resolves, the call reports E_NOTIMPL
// instead of failing the whole module load. Cube/volume textures need
// distinct COM objects the d3d9 hooks do not expose yet; the constant
// table needs a DXBC CTAB parser; ID3DXFont is a full text renderer.
static int TRT_GUEST_ABI dx9_stub_e_notimpl() { return E_NOTIMPL_DX; }

// Real implementations below (after the surface-lock helpers).
static int TRT_GUEST_ABI dx_FilterTexture(void* tex, const void* palette,
                                          u32 src_level, u32 filter);
static int TRT_GUEST_ABI dx_LoadSurfaceFromSurface(
    void* dst, const void* dst_palette, const void* dst_rect, void* src,
    const void* src_palette, const void* src_rect, u32 filter, u32 color_key);
int TRT_GUEST_ABI dx_SaveSurfaceToFileA(const char* file, u32 format,
                                               void* surface,
                                               const void* palette,
                                               const void* rect);
int TRT_GUEST_ABI dx_SaveSurfaceToFileW(const u16* file, u32 format,
                                               void* surface,
                                               const void* palette,
                                               const void* rect);
static int TRT_GUEST_ABI dx_SaveTextureToFileA(const char* file, u32 format,
                                               void* tex,
                                               const void* palette);
static int TRT_GUEST_ABI dx_SaveTextureToFileW(const u16* file, u32 format,
                                               void* tex,
                                               const void* palette);

// ---- D3DX9 gap set (telemetry: d3dx9_29 importers) -----------------------
// The five math functions are the standard D3DX formulas; DeclaratorFromFVF
// is the documented FVF -> vertex-element expansion; DisassembleShader has
// no disassembler behind it and fails with E_FAIL, its own error.
void TRT_GUEST_ABI dx_MatrixLookAtRH(mat4 out, const vec4 eye, const vec4 at,
                                     const vec4 up) {
  float zx = eye[0] - at[0], zy = eye[1] - at[1], zz = eye[2] - at[2];
  const float zl = sqrtf(zx * zx + zy * zy + zz * zz);
  if (zl > 0.0f) { zx /= zl; zy /= zl; zz /= zl; }
  float xx = up[1] * zz - up[2] * zy, xy = up[2] * zx - up[0] * zz,
        xz = up[0] * zy - up[1] * zx;
  const float xl = sqrtf(xx * xx + xy * xy + xz * xz);
  if (xl > 0.0f) { xx /= xl; xy /= xl; xz /= xl; }
  const float yx = zy * xz - zz * xy, yy = zz * xx - zx * xz,
              yz = zx * xy - zy * xx;
  mat_identity(out);
  out[0] = xx; out[1] = yx; out[2] = zx;
  out[4] = xy; out[5] = yy; out[6] = zy;
  out[8] = xz; out[9] = yz; out[10] = zz;
  out[12] = -(xx * eye[0] + xy * eye[1] + xz * eye[2]);
  out[13] = -(yx * eye[0] + yy * eye[1] + yz * eye[2]);
  out[14] = -(zx * eye[0] + zy * eye[1] + zz * eye[2]);
}

void TRT_GUEST_ABI dx_MatrixRotationAxis(mat4 out, const vec4 v, float angle) {
  float x = v[0], y = v[1], z = v[2];
  const float l = sqrtf(x * x + y * y + z * z);
  if (l > 0.0f) { x /= l; y /= l; z /= l; }
  const float c = cosf(angle), s = sinf(angle), t = 1.0f - c;
  mat_identity(out);
  out[0] = t * x * x + c;     out[1] = t * x * y + s * z; out[2] = t * x * z - s * y;
  out[4] = t * x * y - s * z; out[5] = t * y * y + c;     out[6] = t * y * z + s * x;
  out[8] = t * x * z + s * y; out[9] = t * y * z - s * x; out[10] = t * z * z + c;
}

void TRT_GUEST_ABI dx_MatrixTransformation2D(mat4 out, const vec4 sc,
                                             float srot, const vec4 scaling,
                                             const vec4 rc, float rot,
                                             const vec4 trans) {
  const float scx = sc ? sc[0] : 0.0f, scy = sc ? sc[1] : 0.0f;
  const float sx = scaling ? scaling[0] : 1.0f,
              sy = scaling ? scaling[1] : 1.0f;
  const float rcx = rc ? rc[0] : 0.0f, rcy = rc ? rc[1] : 0.0f;
  const float tx = trans ? trans[0] : 0.0f, ty = trans ? trans[1] : 0.0f;
  mat4 acc, tmp;
  dx_MatrixTranslate(acc, -scx, -scy, 0.0f);
  dx_MatrixRotateZ(tmp, srot);
  dx_MatrixMultiply(acc, acc, tmp);
  dx_MatrixScale(tmp, sx, sy, 1.0f);
  dx_MatrixMultiply(acc, acc, tmp);
  dx_MatrixTranslate(tmp, scx, scy, 0.0f);
  dx_MatrixMultiply(acc, acc, tmp);
  dx_MatrixTranslate(tmp, -rcx, -rcy, 0.0f);
  dx_MatrixMultiply(acc, acc, tmp);
  dx_MatrixRotateZ(tmp, rot);
  dx_MatrixMultiply(acc, acc, tmp);
  dx_MatrixTranslate(tmp, rcx, rcy, 0.0f);
  dx_MatrixMultiply(acc, acc, tmp);
  dx_MatrixTranslate(tmp, tx, ty, 0.0f);
  dx_MatrixMultiply(acc, acc, tmp);
  memcpy(out, acc, sizeof(mat4));
}

void TRT_GUEST_ABI dx_PlaneFromPoints(vec4 out, const vec4 v1, const vec4 v2,
                                      const vec4 v3) {
  const float ux = v2[0] - v1[0], uy = v2[1] - v1[1], uz = v2[2] - v1[2];
  const float wx = v3[0] - v1[0], wy = v3[1] - v1[1], wz = v3[2] - v1[2];
  float nx = uy * wz - uz * wy, ny = uz * wx - ux * wz, nz = ux * wy - uy * wx;
  const float l = sqrtf(nx * nx + ny * ny + nz * nz);
  if (l > 0.0f) { nx /= l; ny /= l; nz /= l; }
  out[0] = nx;
  out[1] = ny;
  out[2] = nz;
  out[3] = -(nx * v1[0] + ny * v1[1] + nz * v1[2]);
}

void TRT_GUEST_ABI dx_Vec3TransformNormal(vec4 out, const vec4 v,
                                          const mat4 m) {
  const float x = v[0], y = v[1], z = v[2];
  out[0] = x * m[0] + y * m[4] + z * m[8];
  out[1] = x * m[1] + y * m[5] + z * m[9];
  out[2] = x * m[2] + y * m[6] + z * m[10];
}

i32 TRT_GUEST_ABI dx_DeclaratorFromFVF(u32 fvf, void* decl_out) {
  struct elem {
    u16 stream;
    u16 offset;
    u8 type;
    u8 method;
    u8 usage;
    u8 index;
  };
  elem* d = (elem*)decl_out;
  if (!d) return (i32)0x80070057;  // E_INVALIDARG
  // D3DDECLTYPE: FLOAT1=0 FLOAT2=1 FLOAT3=2 FLOAT4=3 COLOR=4 UBYTE4=5
  // D3DDECLUSAGE: POSITION=0 BLENDWEIGHT=1 BLENDINDICES=2 NORMAL=3 PSIZE=4
  //               TEXCOORD=5 COLOR=10
  u32 n = 0;
  u16 off = 0;
  auto push = [&](u8 usage, u8 index, u8 type, u16 size) {
    d[n].stream = 0;
    d[n].offset = off;
    d[n].type = type;
    d[n].method = 0;
    d[n].usage = usage;
    d[n].index = index;
    ++n;
    off = (u16)(off + size);
  };
  const u32 pos = fvf & 0x400Fu;  // D3DFVF_POSITION_MASK
  if (pos == 0x004u) {            // XYZRHW
    push(0, 0, 3, 16);
  } else if (pos >= 0x002u && pos <= 0x00Eu && (pos & 1u) == 0) {
    push(0, 0, 2, 12);  // XYZ / XYZBn position
    const u32 blends = (pos >= 0x006u) ? (pos - 4) / 2 : 0;
    if (blends >= 1 && blends <= 4)
      push(1, 0, (u8)(blends - 1), (u16)(blends * 4));  // BLENDWEIGHT FLOATn
    if (blends == 5) {
      // XYZB5: four weights ride in a FLOAT4; the fifth beta becomes a
      // BLENDINDICES element whose form the LASTBETA flags select.
      push(1, 0, 3, 16);
      if (fvf & 0x1000u)
        push(2, 0, 5, 4);  // LASTBETA_UBYTE4
      else if (fvf & 0x8000u)
        push(2, 0, 4, 4);  // LASTBETA_D3DCOLOR
      else
        push(2, 0, 0, 4);  // FLOAT1
    }
  }
  if ((fvf & 0x010u) && pos != 0x004u) push(3, 0, 2, 12);  // NORMAL FLOAT3
  if (fvf & 0x020u) push(4, 0, 0, 4);                      // PSIZE FLOAT1
  if (fvf & 0x040u) push(10, 0, 4, 4);                     // DIFFUSE COLOR
  if (fvf & 0x080u) push(10, 1, 4, 4);                     // SPECULAR COLOR
  const u32 texcount = (fvf & 0xF00u) >> 8;
  for (u32 i = 0; i < texcount && i < 8; ++i) {
    const u32 field = (fvf >> (16 + 2 * i)) & 3u;
    // field: 0 -> 2 floats, 1 -> 3, 2 -> 4, 3 -> 1
    const u8 type = (field == 0) ? 1 : (field == 1) ? 2 : (field == 2) ? 3 : 0;
    const u16 size = (u16)(((field == 0) ? 2 : (field == 1) ? 3
                             : (field == 2) ? 4 : 1) * 4);
    push(5, (u8)i, type, size);
  }
  d[n].stream = 0xFF;
  d[n].offset = 0;
  d[n].type = 17;  // D3DDECLTYPE_UNUSED: the END element
  d[n].method = 0;
  d[n].usage = 0;
  d[n].index = 0;
  return 0;  // S_OK
}

i32 TRT_GUEST_ABI dx_DisassembleShader(const void*, i32, const char*,
                                       void** out) {
  if (out) *out = nullptr;
  return (i32)0x80004005;  // E_FAIL: no shader disassembler on the console
}

// D3DXSaveSurfaceToFileInMemory(ppDestBuf, DestFormat, pSrcSurface,
//                               pSrcPalette, pSrcRect)
// pSrcPalette is only meaningful for palettized formats; accepted and ignored
// for the uncompressed pixel formats handled below.
i32 TRT_GUEST_ABI dx_SaveSurfaceToFileInMemory(void** ppDestBuf, u32 DestFormat,
                                               void* pSrcSurface,
                                               const void* pSrcPalette,
                                               const void* pSrcRect) {
  (void)pSrcPalette;
  if (!ppDestBuf) return E_INVALIDARG_DX;
  *ppDestBuf = nullptr;
  if (!pSrcSurface) return E_INVALIDARG_DX;

  if (DestFormat != D3DXIFF_BMP_ && DestFormat != D3DXIFF_TGA_ &&
      DestFormat != D3DXIFF_DDS_ && DestFormat != D3DXIFF_PPM_) {
    static std::atomic<char> logged_fmt{0};
    if (!logged_fmt.exchange(1)) {
      char line[96];
      snprintf(line, sizeof(line),
               "d3dx9: D3DXSaveSurfaceToFileInMemory format %u -> E_NOTIMPL",
               DestFormat);
      log_line(line);
    }
    return E_NOTIMPL_DX;
  }

  // IDirect3DSurface9 vtable (bridge_d3d9.cpp): GetDesc=12, LockRect=13, UnlockRect=14
  void** vt = *(void***)pSrcSurface;
  if (!vt || !vt[12] || !vt[13] || !vt[14]) return E_INVALIDARG_DX;
  auto get_desc = reinterpret_cast<i32(TRT_GUEST_ABI*)(void*, void*)>(vt[12]);
  auto lock_rect =
      reinterpret_cast<i32(TRT_GUEST_ABI*)(void*, void*, const void*, u32)>(
          vt[13]);
  auto unlock_rect = reinterpret_cast<i32(TRT_GUEST_ABI*)(void*)>(vt[14]);

  u32 desc[8] = {};
  const i32 dhr = get_desc(pSrcSurface, desc);
  if (dhr != 0) return dhr;
  const u32 fmt = desc[0];
  const u32 surf_w = desc[6];
  const u32 surf_h = desc[7];
  if (!surf_w || !surf_h || surf_w > 32768u || surf_h > 32768u)
    return E_INVALIDARG_DX;

  const u32 bpp = d3dfmt_bpp(fmt);
  if (!bpp) {
    static std::atomic<char> logged_px{0};
    if (!logged_px.exchange(1)) {
      char line[96];
      snprintf(line, sizeof(line),
               "d3dx9: D3DXSaveSurfaceToFileInMemory D3DFMT %u -> E_NOTIMPL",
               fmt);
      log_line(line);
    }
    return E_NOTIMPL_DX;
  }

  i32 rx0 = 0, ry0 = 0, rx1 = (i32)surf_w, ry1 = (i32)surf_h;
  if (pSrcRect) {
    const i32* r = (const i32*)pSrcRect;
    rx0 = r[0] < 0 ? 0 : r[0];
    ry0 = r[1] < 0 ? 0 : r[1];
    rx1 = r[2] > (i32)surf_w ? (i32)surf_w : r[2];
    ry1 = r[3] > (i32)surf_h ? (i32)surf_h : r[3];
    if (rx0 >= rx1 || ry0 >= ry1) return E_INVALIDARG_DX;
  }
  const u32 w = (u32)(rx1 - rx0);
  const u32 h = (u32)(ry1 - ry0);
  if (DestFormat == D3DXIFF_TGA_ && (w > 0xFFFFu || h > 0xFFFFu))
    return E_NOTIMPL_DX;

  struct d3d9_locked_rect {
    i32 pitch;
    i32 pad;
    void* pBits;
  };
  d3d9_locked_rect lr{};
  const i32 lhr =
      lock_rect(pSrcSurface, &lr, nullptr, 0x10u /*D3DLOCK_READONLY*/);
  if (lhr != 0) return lhr;
  if (!lr.pBits || lr.pitch <= 0 || (u64)lr.pitch < (u64)rx1 * bpp) {
    unlock_rect(pSrcSurface);
    return E_FAIL_DX;
  }

  char ppm_hdr[48];
  u32 hdr_len = 0;
  u64 pixel_bytes = 0;
  if (DestFormat == D3DXIFF_BMP_) {
    hdr_len = 54u;
    pixel_bytes = (u64)w * 4u * h;
  } else if (DestFormat == D3DXIFF_DDS_) {
    hdr_len = 128u;
    pixel_bytes = (u64)w * 4u * h;
  } else if (DestFormat == D3DXIFF_TGA_) {
    hdr_len = 18u;
    pixel_bytes = (u64)w * 4u * h;
  } else {
    const int n = snprintf(ppm_hdr, sizeof(ppm_hdr), "P6\n%u %u\n255\n", w, h);
    if (n <= 0 || (size_t)n >= sizeof(ppm_hdr)) {
      unlock_rect(pSrcSurface);
      return E_FAIL_DX;
    }
    hdr_len = (u32)n;
    pixel_bytes = (u64)w * 3u * h;
  }

  const u64 total_u64 = (u64)hdr_len + pixel_bytes;
  if (total_u64 > 0x7FFFFFFFull) {
    unlock_rect(pSrcSurface);
    return E_OUTOFMEMORY_DX;
  }
  const u32 total = (u32)total_u64;

  dxbuf* b = (dxbuf*)malloc(sizeof(dxbuf) + total);
  if (!b) {
    unlock_rect(pSrcSurface);
    return E_OUTOFMEMORY_DX;
  }
  b->vtbl = g_dxbuf_vtbl;
  b->ref = 1;
  b->bytes = total;
  u8* out = (u8*)(b + 1);
  memset(out, 0, hdr_len);

  if (DestFormat == D3DXIFF_BMP_) {
    // BITMAPFILEHEADER (14 bytes) + BITMAPINFOHEADER (40 bytes), 32-bit BGRA
    out[0] = 'B';
    out[1] = 'M';
    write_le32(out + 2, total);
    write_le32(out + 10, 54u);
    write_le32(out + 14, 40u);
    write_le32(out + 18, w);
    write_le32(out + 22, h);  // positive = bottom-up
    write_le16(out + 26, 1u);
    write_le16(out + 28, 32u);
    write_le32(out + 34, (u32)pixel_bytes);
  } else if (DestFormat == D3DXIFF_DDS_) {
    // "DDS " + 124-byte DDS_HEADER (uncompressed A8R8G8B8)
    memcpy(out, "DDS ", 4);
    write_le32(out + 4, 124u);
    write_le32(out + 8, 0x0000100Fu);  // CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT
    write_le32(out + 12, h);
    write_le32(out + 16, w);
    write_le32(out + 20, w * 4u);
    write_le32(out + 76, 32u);          // ddspf.dwSize
    write_le32(out + 80, 0x00000041u);  // DDPF_RGB | DDPF_ALPHAPIXELS
    write_le32(out + 88, 32u);
    write_le32(out + 92, 0x00FF0000u);
    write_le32(out + 96, 0x0000FF00u);
    write_le32(out + 100, 0x000000FFu);
    write_le32(out + 104, 0xFF000000u);
    write_le32(out + 108, 0x00001000u);  // DDSCAPS_TEXTURE
  } else if (DestFormat == D3DXIFF_TGA_) {
    out[2] = 2u;  // uncompressed true-color
    write_le16(out + 12, (u16)w);
    write_le16(out + 14, (u16)h);
    out[16] = 32u;
    out[17] = 0x28u;  // top-left origin, 8 alpha bits
  } else {
    memcpy(out, ppm_hdr, hdr_len);
  }

  const u8* bits = (const u8*)lr.pBits;
  u8* px_out = out + hdr_len;
  if (DestFormat == D3DXIFF_PPM_) {
    u8* scratch = (u8*)malloc((size_t)w * 4u);
    if (!scratch) {
      free(b);
      unlock_rect(pSrcSurface);
      return E_OUTOFMEMORY_DX;
    }
    for (u32 y = 0; y < h; ++y) {
      const u8* src_row =
          bits + (size_t)(ry0 + (i32)y) * (size_t)lr.pitch + (size_t)rx0 * bpp;
      row_to_bgra(fmt, src_row, w, scratch);
      u8* dst_row = px_out + (size_t)y * w * 3u;
      for (u32 x = 0; x < w; ++x) {
        dst_row[x * 3u + 0u] = scratch[x * 4u + 2u];
        dst_row[x * 3u + 1u] = scratch[x * 4u + 1u];
        dst_row[x * 3u + 2u] = scratch[x * 4u + 0u];
      }
    }
    free(scratch);
  } else {
    const bool bottom_up = (DestFormat == D3DXIFF_BMP_);
    for (u32 y = 0; y < h; ++y) {
      const i32 sy = bottom_up ? (ry1 - 1 - (i32)y) : (ry0 + (i32)y);
      const u8* src_row =
          bits + (size_t)sy * (size_t)lr.pitch + (size_t)rx0 * bpp;
      u8* dst_row = px_out + (size_t)y * w * 4u;
      row_to_bgra(fmt, src_row, w, dst_row);
    }
  }

  unlock_rect(pSrcSurface);
  *ppDestBuf = b;
  return 0;
}

// Monaco (telemetry host_fault 0xc0000005 tiramisu.exe+0x48bd31,
// 0.2.41.0): the ANSI Ex form widens the path and delegates to the W
// form; the size/format/filter requests stay advisory, as in ExW.
int TRT_GUEST_ABI dx_CreateTextureFromFileExA(
    void* dev, const char* path, u32, u32, u32, u32, u32, u32, u32, u32, u32,
    void*, void*, void** out_tex) {
  if (!path || !out_tex) return E_NOTIMPL_DX;
  u16 wide[512];
  size_t i = 0;
  for (; path[i] && i + 1 < sizeof(wide) / sizeof(wide[0]); ++i)
    wide[i] = (u16)(unsigned char)path[i];
  wide[i] = 0;
  return dx_CreateTextureFromFileExW(dev, wide, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                     nullptr, nullptr, out_tex);
}

// D3DXSaveTextureToFileInMemory(ppDestBuf, DestFormat, pSrcTexture,
//                               pSrcPalette, pSrcRect)
// A texture is saved through its level-0 surface: GetSurfaceLevel is
// vtable slot 18 in the bridge's texture vtable (bridge_d3d9.cpp), and
// the surface is released (slot 2) after the save. The surface writer
// above does the real encoding; unsupported formats report E_NOTIMPL.
//
// Two representations reach this function and only one is a COM object:
// a D3DX-created texture is a bare backend handle (a small integer), so
// it is rejected by range before any dereference, and any other object
// type (surface, cube/volume texture) is rejected by the vtable check.
// Either way the failure is an honest E_INVALIDARG, never a host fault.
i32 TRT_GUEST_ABI dx_SaveTextureToFileInMemory(void** ppDestBuf, u32 DestFormat,
                                               void* pSrcTexture,
                                               const void* pSrcPalette,
                                               const void* pSrcRect) {
  if (!ppDestBuf) return E_INVALIDARG_DX;
  *ppDestBuf = nullptr;
  if (!pSrcTexture) return E_INVALIDARG_DX;
  if ((uintptr_t)pSrcTexture < 65536u) return E_INVALIDARG_DX;
  void** vt = *(void***)pSrcTexture;
  if (!vt || (const void**)vt != g_tex9_vtbl) return E_INVALIDARG_DX;
  auto get_level =
      reinterpret_cast<i32(TRT_GUEST_ABI*)(void*, u32, void**)>(vt[18]);
  void* surf = nullptr;
  const i32 level_rc = get_level(pSrcTexture, 0, &surf);
  if (level_rc != 0 || !surf) return level_rc != 0 ? level_rc : E_FAIL_DX;
  const i32 save_rc = dx_SaveSurfaceToFileInMemory(ppDestBuf, DestFormat, surf,
                                                   pSrcPalette, pSrcRect);
  void** svt = *(void***)surf;
  if (svt && svt[2]) {
    auto release = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(svt[2]);
    release(surf);
  }
  return save_rc;
}

// ---- D3DX9 full-port batch: CreateBuffer + Fill family --------------------
// Wine dlls/d3dx9_36/texture.c (D3DXFillTexture / FillCubeTexture /
// FillVolumeTexture) and dlls/d3dx9_36/core.c (D3DXCreateBuffer).
// The fill callbacks run once per texel with the texel-centre coordinate
// and the texel size, exactly as Wine does; the vec4 result is written
// into the locked surface as A8R8G8B8 / X8R8G8B8 (the formats this host
// produces). Other formats report E_NOTIMPL honestly.

using dx_fill2d_fn = void (TRT_GUEST_ABI*)(float* out_vec4,
                                           const float* texcoord2,
                                           const float* texelsize2,
                                           void* data);
using dx_fill3d_fn = void (TRT_GUEST_ABI*)(float* out_vec4,
                                           const float* texcoord3,
                                           const float* texelsize3,
                                           void* data);

namespace {
struct dx_locked_rect {
  int pitch;
  void* bits;
};
struct dx_locked_box {
  int row_pitch;
  int slice_pitch;
  void* bits;
};
struct dx_surface_desc {
  u32 format, type, usage, pool, ms_type, ms_quality, width, height;
};
struct dx_volume_desc {
  u32 format, type, usage, pool, width, height, depth;
};

float dx_clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

u8 dx_f2b(float v) {
  const float c = dx_clamp01(v) * 255.0f + 0.5f;
  return (u8)(c > 255.0f ? 255.0f : c);
}

// Write one vec4 (r,g,b,a) as A8R8G8B8 / X8R8G8B8 bytes (memory order B,G,R,A).
void dx_write_rgba8(u8* dst, const float* v4, u32 fmt) {
  dst[0] = dx_f2b(v4[2]);
  dst[1] = dx_f2b(v4[1]);
  dst[2] = dx_f2b(v4[0]);
  dst[3] = (fmt == 21) ? dx_f2b(v4[3]) : 255;
}

int dx_fill_rect(u8* bits, int pitch, u32 w, u32 h, u32 fmt, dx_fill2d_fn fn,
                 void* data) {
  float coord[2], size[2];
  size[0] = 1.0f / (float)w;
  size[1] = 1.0f / (float)h;
  for (u32 y = 0; y < h; ++y) {
    coord[1] = ((float)y + 0.5f) / (float)h;
    for (u32 x = 0; x < w; ++x) {
      coord[0] = ((float)x + 0.5f) / (float)w;
      float v4[4] = {0, 0, 0, 0};
      fn(v4, coord, size, data);
      dx_write_rgba8(bits + (size_t)y * (size_t)pitch + (size_t)x * 4, v4,
                     fmt);
    }
  }
  return 0;
}

// Lock a COM texture's level-0 surface via GetSurfaceLevel(18) +
// surface LockRect(13); returns the surface (caller Releases it, slot 2).
int dx_lock_tex_level0(void* tex, u32 level, dx_locked_rect* lr,
                       dx_surface_desc* desc, void** surf_out) {
  void** vt = *(void***)tex;
  auto get_desc = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, u32, dx_surface_desc*)>(vt[17]);
  auto get_level = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, u32, void**)>(vt[18]);
  if (get_desc(tex, level, desc) != 0) return E_NOTIMPL_DX;
  if (desc->format != 21 && desc->format != 22) return E_NOTIMPL_DX;
  void* surf = nullptr;
  if (get_level(tex, level, &surf) != 0 || !surf) return E_NOTIMPL_DX;
  void** svt = *(void***)surf;
  auto lock_rect = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, dx_locked_rect*, const void*, u32)>(svt[13]);
  if (lock_rect(surf, lr, nullptr, 0) != 0 || !lr->bits) {
    auto rel = reinterpret_cast<u32 (TRT_GUEST_ABI*)(void*)>(svt[2]);
    rel(surf);
    return E_NOTIMPL_DX;
  }
  *surf_out = surf;
  return 0;
}

void dx_unlock_tex_level0(void* surf) {
  void** svt = *(void***)surf;
  auto unlock_rect =
      reinterpret_cast<int (TRT_GUEST_ABI*)(void*)>(svt[14]);
  unlock_rect(surf);
  auto rel = reinterpret_cast<u32 (TRT_GUEST_ABI*)(void*)>(svt[2]);
  rel(surf);
}
}  // namespace

}  // extern C (C++ helpers below)

// ---- D3DXFilterTexture / LoadSurfaceFromSurface / Save*ToFile -------------
// Box-filter mip generation for A8R8G8B8/X8R8G8B8 COM textures: each level
// below src_level is the 2x2 average of the level above (edge-clamped).
static int TRT_GUEST_ABI dx_FilterTexture(void* tex, const void* palette,
                                          u32 src_level, u32 filter) {
  (void)palette;
  (void)filter;
  if (!tex) return (int)0x80070057u;
  if ((uintptr_t)tex < 65536u) return E_NOTIMPL_DX;  // bare handle: 1 level
  void** vt = *(void***)tex;
  if (!vt || (const void**)vt != g_tex9_vtbl) return (int)0x80070057u;
  auto get_count = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>(vt[13]);
  const u32 levels = get_count(tex);
  if (src_level >= levels) return (int)0x80070057u;
  // Snapshot the source level, then generate downward.
  dx_locked_rect lr{};
  dx_surface_desc desc{};
  void* surf = nullptr;
  int rc = dx_lock_tex_level0(tex, src_level, &lr, &desc, &surf);
  if (rc != 0) return rc;
  u32 pw = desc.width, ph = desc.height;
  std::vector<u8> prev((size_t)pw * ph * 4);
  for (u32 y = 0; y < ph; ++y)
    memcpy(prev.data() + (size_t)y * pw * 4,
           (const u8*)lr.bits + (size_t)y * (size_t)lr.pitch, (size_t)pw * 4);
  dx_unlock_tex_level0(surf);
  for (u32 m = src_level + 1; m < levels; ++m) {
    dx_locked_rect mlr{};
    dx_surface_desc mdesc{};
    void* msurf = nullptr;
    rc = dx_lock_tex_level0(tex, m, &mlr, &mdesc, &msurf);
    if (rc != 0) return rc;
    const u32 mw = mdesc.width, mh = mdesc.height;
    std::vector<u8> cur((size_t)mw * mh * 4);
    for (u32 y = 0; y < mh; ++y) {
      for (u32 x = 0; x < mw; ++x) {
        u32 acc[4] = {0, 0, 0, 0};
        for (u32 dy = 0; dy < 2; ++dy) {
          u32 sy = y * 2 + dy;
          if (sy >= ph) sy = ph - 1;
          for (u32 dx = 0; dx < 2; ++dx) {
            u32 sx = x * 2 + dx;
            if (sx >= pw) sx = pw - 1;
            const u8* px = prev.data() + ((size_t)sy * pw + sx) * 4;
            for (int ch = 0; ch < 4; ++ch) acc[ch] += px[ch];
          }
        }
        u8* out = cur.data() + ((size_t)y * mw + x) * 4;
        for (int ch = 0; ch < 4; ++ch) out[ch] = (u8)((acc[ch] + 2) / 4);
        if (mdesc.format == 22) out[3] = 255;
      }
    }
    for (u32 y = 0; y < mh; ++y)
      memcpy((u8*)mlr.bits + (size_t)y * (size_t)mlr.pitch,
             cur.data() + (size_t)y * mw * 4, (size_t)mw * 4);
    dx_unlock_tex_level0(msurf);
    prev.swap(cur);
    pw = mw;
    ph = mh;
  }
  return 0;
}

namespace {
struct dx_surf_lock {
  void* surf = nullptr;
  dx_locked_rect lr{};
  dx_surface_desc desc{};
  bool ok = false;
};
dx_surf_lock dx_lock_surface(void* surface) {
  dx_surf_lock out;
  if (!surface) return out;
  void** vt = *(void***)surface;
  if (!vt) return out;
  auto get_desc =
      reinterpret_cast<int(TRT_GUEST_ABI*)(void*, dx_surface_desc*)>(vt[12]);
  auto lock_rect = reinterpret_cast<int(TRT_GUEST_ABI*)(
      void*, dx_locked_rect*, const void*, u32)>(vt[13]);
  if (get_desc(surface, &out.desc) != 0) return out;
  if (out.desc.format != 21 && out.desc.format != 22) return out;
  if (lock_rect(surface, &out.lr, nullptr, 0) != 0 || !out.lr.bits)
    return out;
  out.surf = surface;
  out.ok = true;
  return out;
}
void dx_unlock_surface(dx_surf_lock& l) {
  if (!l.ok) return;
  void** vt = *(void***)l.surf;
  auto unlock_rect = reinterpret_cast<int(TRT_GUEST_ABI*)(void*)>(vt[14]);
  unlock_rect(l.surf);
  l.ok = false;
}
}  // namespace

static int TRT_GUEST_ABI dx_LoadSurfaceFromSurface(
    void* dst, const void* dst_palette, const void* dst_rect, void* src,
    const void* src_palette, const void* src_rect, u32 filter, u32 color_key) {
  (void)dst_palette;
  (void)src_palette;
  (void)filter;
  dx_surf_lock s = dx_lock_surface(src);
  dx_surf_lock d = dx_lock_surface(dst);
  if (!s.ok || !d.ok) {
    dx_unlock_surface(s);
    dx_unlock_surface(d);
    return E_NOTIMPL_DX;
  }
  auto rect_or_full = [](const void* r, u32 w, u32 h, i32 out[4]) {
    if (r) {
      const i32* v = (const i32*)r;
      out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[3];
    } else {
      out[0] = 0; out[1] = 0; out[2] = (i32)w; out[3] = (i32)h;
    }
  };
  i32 sr[4], dr[4];
  rect_or_full(src_rect, s.desc.width, s.desc.height, sr);
  rect_or_full(dst_rect, d.desc.width, d.desc.height, dr);
  const i32 sw = sr[2] - sr[0], sh = sr[3] - sr[1];
  const i32 dw = dr[2] - dr[0], dh = dr[3] - dr[1];
  if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) {
    dx_unlock_surface(s);
    dx_unlock_surface(d);
    return (int)0x80070057u;
  }
  // Snapshot source first (src may alias dst).
  std::vector<u8> snap((size_t)sw * sh * 4);
  for (i32 y = 0; y < sh; ++y) {
    const i32 sy = sr[1] + y;
    if (sy < 0 || sy >= (i32)s.desc.height) continue;
    for (i32 x = 0; x < sw; ++x) {
      const i32 sx = sr[0] + x;
      if (sx < 0 || sx >= (i32)s.desc.width) continue;
      memcpy(snap.data() + ((size_t)y * sw + x) * 4,
             (const u8*)s.lr.bits + (size_t)sy * (size_t)s.lr.pitch +
                 (size_t)sx * 4,
             4);
    }
  }
  const bool use_key = (filter & 0x00010000u) != 0;  // D3DX_FILTER_DITHER? no:
  // color key applies when the caller passes D3DX_FILTER_COLORKEY (1<<16
  // is D3DX_FILTER_MIRROR in some headers); honour the documented bit
  // D3DX_FILTER_COLORKEY = 0x00010000 in d3dx9tex.h.
  for (i32 y = 0; y < dh; ++y) {
    const i32 dy = dr[1] + y;
    if (dy < 0 || dy >= (i32)d.desc.height) continue;
    const i32 sy = (i32)(((i64)y * sh) / dh);
    for (i32 x = 0; x < dw; ++x) {
      const i32 dx = dr[0] + x;
      if (dx < 0 || dx >= (i32)d.desc.width) continue;
      const i32 sx = (i32)(((i64)x * sw) / dw);
      const u8* px = snap.data() + ((size_t)sy * sw + sx) * 4;
      const u32 argb = (u32)px[3] << 24 | (u32)px[2] << 16 |
                       (u32)px[1] << 8 | px[0];
      if (use_key && argb == color_key) continue;
      u8* out = (u8*)d.lr.bits + (size_t)dy * (size_t)d.lr.pitch +
                (size_t)dx * 4;
      memcpy(out, px, 4);
      if (d.desc.format == 22) out[3] = 255;
    }
  }
  dx_unlock_surface(s);
  dx_unlock_surface(d);
  return 0;
}

// A texture save delegates to the same surface encoder as the public
// A/W surface exports. Release the level even when encoding or writing fails.
static int dx_save_texture_file(const char* a, const u16* w, u32 format,
                                void* tex, const void* palette) {
  if ((!a && !w) || (uintptr_t)tex < 65536u) return E_NOTIMPL_DX;
  void** vt = *(void***)tex;
  if ((const void*)vt != (const void*)g_tex9_vtbl) return (int)0x80070057u;
  auto get_level = reinterpret_cast<int(TRT_GUEST_ABI*)(void*, u32, void**)>(vt[18]);
  void* surf = nullptr;
  if (get_level(tex, 0, &surf) != 0 || !surf) return E_NOTIMPL_DX;
  const int rc = w ? dx_SaveSurfaceToFileW(w, format, surf, palette, nullptr)
                   : dx_SaveSurfaceToFileA(a, format, surf, palette, nullptr);
  auto rel = reinterpret_cast<u32(TRT_GUEST_ABI*)(void*)>((*(void***)surf)[2]);
  rel(surf);
  return rc;
}
static int TRT_GUEST_ABI dx_SaveTextureToFileW(const u16* file, u32 format,
                                               void* tex, const void* palette) {
  return dx_save_texture_file(nullptr, file, format, tex, palette);
}
static int TRT_GUEST_ABI dx_SaveTextureToFileA(const char* file, u32 format,
                                               void* tex, const void* palette) {
  return dx_save_texture_file(file, nullptr, format, tex, palette);
}

extern "C" {

int TRT_GUEST_ABI dx_CreateBuffer(u32 bytes, void** pp_buffer) {
  if (!pp_buffer) return (int)0x80070057u;
  *pp_buffer = nullptr;
  auto* b = (dxbuf*)malloc(sizeof(dxbuf) + (size_t)bytes);
  if (!b) return (int)0x8007000eu;
  b->vtbl = g_dxbuf_vtbl;
  b->ref = 1;
  b->bytes = bytes;
  *pp_buffer = b;
  return 0;
}

int TRT_GUEST_ABI dx_FillTexture(void* tex, dx_fill2d_fn fn, void* data) {
  if (!tex || !fn) return (int)0x80070057u;
  // Bare-handle texture (D3DXCreateTexture*): level 0 only, dims from the
  // sprite-batch registry, lock through the hooks (pitch = w * 4).
  if ((uintptr_t)tex < 65536u) {
    u32 w = 0, h = 0;
    for (u32 i = 0; i < g_tex_size_count; ++i) {
      if (g_tex_sizes[i].handle == (d3d9_handle)(uintptr_t)tex) {
        w = g_tex_sizes[i].w;
        h = g_tex_sizes[i].h;
        break;
      }
    }
    if (!w || !h) return (int)0x80070057u;
    const d3d9_hooks* hk = trt_d3d9_hooks_get();
    if (!hk || !hk->lock) return E_NOTIMPL_DX;
    void* bits = hk->lock((d3d9_handle)(uintptr_t)tex, 0, 0, w * h * 4,
                          hk->user);
    if (!bits) return E_NOTIMPL_DX;
    dx_fill_rect((u8*)bits, (int)(w * 4), w, h, 21, fn, data);
    hk->unlock((d3d9_handle)(uintptr_t)tex, hk->user);
    return 0;
  }
  // COM texture (device-created): all mip levels via GetLevelCount(13).
  void** vt = *(void***)tex;
  if (!vt || (const void**)vt != g_tex9_vtbl) return (int)0x80070057u;
  auto get_count =
      reinterpret_cast<u32 (TRT_GUEST_ABI*)(void*)>(vt[13]);
  const u32 levels = get_count(tex);
  for (u32 m = 0; m < levels; ++m) {
    dx_locked_rect lr{};
    dx_surface_desc desc{};
    void* surf = nullptr;
    const int rc = dx_lock_tex_level0(tex, m, &lr, &desc, &surf);
    if (rc != 0) return rc;
    dx_fill_rect((u8*)lr.bits, lr.pitch, desc.width, desc.height, desc.format,
                 fn, data);
    dx_unlock_tex_level0(surf);
  }
  return 0;
}

// Cube-face coordinate map (Wine texture.c coordmap + get_cube_coord).
namespace {
enum dx_cube_coord { DX_CC_X, DX_CC_Y, DX_CC_XINV, DX_CC_YINV, DX_CC_ZERO,
                     DX_CC_ONE };
float dx_cube_coord_val(dx_cube_coord c, u32 x, u32 y, u32 size) {
  switch (c) {
    case DX_CC_X: return (float)x + 0.5f;
    case DX_CC_XINV: return (float)size - (float)x - 0.5f;
    case DX_CC_Y: return (float)y + 0.5f;
    case DX_CC_YINV: return (float)size - (float)y - 0.5f;
    case DX_CC_ZERO: return 0.0f;
    case DX_CC_ONE: return (float)size;
  }
  return 0.0f;
}
}  // namespace

int TRT_GUEST_ABI dx_FillCubeTexture(void* tex, dx_fill3d_fn fn, void* data) {
  if (!tex || !fn) return (int)0x80070057u;
  void** vt = *(void***)tex;
  if (!vt) return (int)0x80070057u;
  auto get_count =
      reinterpret_cast<u32 (TRT_GUEST_ABI*)(void*)>(vt[13]);
  auto get_desc = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, u32, dx_surface_desc*)>(vt[17]);
  auto lock_rect = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, u32, u32, dx_locked_rect*, const void*, u32)>(vt[19]);
  auto unlock_rect = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, u32, u32)>(vt[20]);
  const u32 levels = get_count(tex);
  static const dx_cube_coord k_coordmap[6][3] = {
      {DX_CC_ONE, DX_CC_YINV, DX_CC_XINV},
      {DX_CC_ZERO, DX_CC_YINV, DX_CC_X},
      {DX_CC_X, DX_CC_ONE, DX_CC_Y},
      {DX_CC_X, DX_CC_ZERO, DX_CC_YINV},
      {DX_CC_X, DX_CC_YINV, DX_CC_ONE},
      {DX_CC_XINV, DX_CC_YINV, DX_CC_ZERO},
  };
  for (u32 m = 0; m < levels; ++m) {
    dx_surface_desc desc{};
    if (get_desc(tex, m, &desc) != 0) return E_NOTIMPL_DX;
    if (desc.format != 21 && desc.format != 22) return E_NOTIMPL_DX;
    for (u32 f = 0; f < 6; ++f) {
      dx_locked_rect lr{};
      if (lock_rect(tex, f, m, &lr, nullptr, 0) != 0 || !lr.bits)
        return E_NOTIMPL_DX;
      float size3[3];
      size3[0] = (f == 0 || f == 1) ? 0.0f : 2.0f / (float)desc.width;
      size3[1] = (f == 2 || f == 3) ? 0.0f : 2.0f / (float)desc.width;
      size3[2] = (f == 4 || f == 5) ? 0.0f : 2.0f / (float)desc.width;
      for (u32 y = 0; y < desc.height; ++y) {
        for (u32 x = 0; x < desc.width; ++x) {
          float coord3[3];
          coord3[0] = dx_cube_coord_val(k_coordmap[f][0], x, y, desc.width) /
                          (float)desc.width * 2.0f - 1.0f;
          coord3[1] = dx_cube_coord_val(k_coordmap[f][1], x, y, desc.width) /
                          (float)desc.width * 2.0f - 1.0f;
          coord3[2] = dx_cube_coord_val(k_coordmap[f][2], x, y, desc.width) /
                          (float)desc.width * 2.0f - 1.0f;
          float v4[4] = {0, 0, 0, 0};
          fn(v4, coord3, size3, data);
          dx_write_rgba8((u8*)lr.bits + (size_t)y * (size_t)lr.pitch +
                             (size_t)x * 4,
                         v4, desc.format);
        }
      }
      unlock_rect(tex, f, m);
    }
  }
  return 0;
}

int TRT_GUEST_ABI dx_FillVolumeTexture(void* tex, dx_fill3d_fn fn,
                                      void* data) {
  if (!tex || !fn) return (int)0x80070057u;
  void** vt = *(void***)tex;
  if (!vt) return (int)0x80070057u;
  auto get_count =
      reinterpret_cast<u32 (TRT_GUEST_ABI*)(void*)>(vt[13]);
  auto get_desc = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, u32, dx_volume_desc*)>(vt[17]);
  auto lock_box = reinterpret_cast<int (TRT_GUEST_ABI*)(
      void*, u32, dx_locked_box*, const void*, u32)>(vt[19]);
  auto unlock_box =
      reinterpret_cast<int (TRT_GUEST_ABI*)(void*, u32)>(vt[20]);
  const u32 levels = get_count(tex);
  for (u32 m = 0; m < levels; ++m) {
    dx_volume_desc desc{};
    if (get_desc(tex, m, &desc) != 0) return E_NOTIMPL_DX;
    if (desc.format != 21 && desc.format != 22) return E_NOTIMPL_DX;
    dx_locked_box lb{};
    if (lock_box(tex, m, &lb, nullptr, 0) != 0 || !lb.bits)
      return E_NOTIMPL_DX;
    float size3[3] = {1.0f / (float)desc.width, 1.0f / (float)desc.height,
                      1.0f / (float)desc.depth};
    for (u32 z = 0; z < desc.depth; ++z) {
      for (u32 y = 0; y < desc.height; ++y) {
        for (u32 x = 0; x < desc.width; ++x) {
          float coord3[3] = {((float)x + 0.5f) / (float)desc.width,
                             ((float)y + 0.5f) / (float)desc.height,
                             ((float)z + 0.5f) / (float)desc.depth};
          float v4[4] = {0, 0, 0, 0};
          fn(v4, coord3, size3, data);
          dx_write_rgba8((u8*)lb.bits + (size_t)z * (size_t)lb.slice_pitch +
                             (size_t)y * (size_t)lb.row_pitch +
                             (size_t)x * 4,
                         v4, desc.format);
        }
      }
    }
    unlock_box(tex, m);
  }
  return 0;
}


static int TRT_GUEST_ABI dx_CpuOptimizations(int enable) {
  return enable ? 1 : 0;
}
static i32 TRT_GUEST_ABI dx_GeneratePMesh(void* mesh, const u32* adj,
    const void* attr_weights, const float* vert_weights, u32 min_val,
    u32 options, void** out_pmesh) {
  (void)mesh; (void)adj; (void)attr_weights; (void)vert_weights;
  (void)min_val; (void)options;
  if (out_pmesh) *out_pmesh = nullptr;
  return (i32)0x80004001u;
}
static i32 TRT_GUEST_ABI dx_SaveMeshToXA(const char* filename, void* mesh,
    const u32* adj, const void* mats, const void* fx, u32 num_mats, u32 fmt) {
  (void)filename; (void)mesh; (void)adj; (void)mats; (void)fx;
  (void)num_mats; (void)fmt;
  return (i32)0x80004001u;
}
static i32 TRT_GUEST_ABI dx_ConcatenateMeshes(void** meshes, u32 num_meshes,
    u32 options, const void* xforms, const void* tex_xforms, const void* decl,
    void* dev, void** out_mesh) {
  (void)meshes; (void)num_meshes; (void)options; (void)xforms;
  (void)tex_xforms; (void)decl; (void)dev;
  if (out_mesh) *out_mesh = nullptr;
  return (i32)0x80004001u;
}
static i32 TRT_GUEST_ABI dx_CreatePRTEngine(void* mesh, const u32* adj,
    int extract_uvs, void* blocker_mesh, void** out_engine) {
  (void)mesh; (void)adj; (void)extract_uvs; (void)blocker_mesh;
  if (out_engine) *out_engine = nullptr;
  return (i32)0x80004001u;
}
static i32 TRT_GUEST_ABI dx_CreatePRTBuffer(u32 num_samples, u32 num_coeffs,
    u32 num_channels, void** out_buf) {
  (void)num_samples; (void)num_coeffs; (void)num_channels;
  if (out_buf) *out_buf = nullptr;
  return (i32)0x80004001u;
}
static i32 TRT_GUEST_ABI dx_CreateTextureGutterHelper(u32 width, u32 height,
    void* mesh, float gutter_size, void** out_helper) {
  (void)width; (void)height; (void)mesh; (void)gutter_size;
  if (out_helper) *out_helper = nullptr;
  return (i32)0x80004001u;
}
static i32 TRT_GUEST_ABI dx_DirectXFileCreate(void** out_dxfile) {
  if (!out_dxfile) return (i32)0x88760353u; /* DXFILEERR_BADVALUE */
  *out_dxfile = nullptr;
  return (i32)0x80004002u; /* E_NOINTERFACE */
}

int trt_bridge_register_d3dx9(void) {
// ---- D3DX9 full-port batch: math (bridge_d3dx9_full.cpp) + IO ----
// ---- (bridge_d3dx9_io.cpp). Declarations use bridge pointer ----
// ---- types (float* for dx_vec*/dx_mat*); ABI-identical. ----
float* TRT_GUEST_ABI dx_ColorAdjustContrast(float*, const float*, float);
float* TRT_GUEST_ABI dx_ColorAdjustSaturation(float*, const float*, float);
float* TRT_GUEST_ABI dx_MatrixAffineTransformation2D(float*, float, const float*, float, const float*);
int TRT_GUEST_ABI dx_MatrixDecompose(float*, float*, float*, const float*);
float TRT_GUEST_ABI dx_MatrixDeterminant(const float*);
float* TRT_GUEST_ABI dx_MatrixMultiplyTranspose(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_MatrixOrthoRH(float*, float, float, float, float);
float* TRT_GUEST_ABI dx_MatrixPerspectiveLH(float*, float, float, float, float);
float* TRT_GUEST_ABI dx_MatrixPerspectiveOffCenterLH(float*, float, float, float, float, float, float);
float* TRT_GUEST_ABI dx_MatrixReflect(float*, const float*);
float* TRT_GUEST_ABI dx_MatrixRotationQuaternion(float*, const float*);
float* TRT_GUEST_ABI dx_MatrixRotationYawPitchRoll(float*, float, float, float);
float* TRT_GUEST_ABI dx_MatrixShadow(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_MatrixTransformation(float*, const float*, const float*, const float*, const float*, const float*, const float*);
float* TRT_GUEST_ABI dx_PlaneFromPointNormal(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_PlaneIntersectLine(float*, const float*, const float*, const float*);
float* TRT_GUEST_ABI dx_PlaneTransformArray(float*, u32, const float*, u32, const float*, u32);
float* TRT_GUEST_ABI dx_QuaternionBaryCentric(float*, const float*, const float*, const float*, float, float);
float* TRT_GUEST_ABI dx_QuaternionExp(float*, const float*);
float* TRT_GUEST_ABI dx_QuaternionInverse(float*, const float*);
float* TRT_GUEST_ABI dx_QuaternionLn(float*, const float*);
float* TRT_GUEST_ABI dx_QuaternionMultiply(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_QuaternionNormalize(float*, const float*);
float* TRT_GUEST_ABI dx_QuaternionRotationAxis(float*, const float*, float);
float* TRT_GUEST_ABI dx_QuaternionRotationYawPitchRoll(float*, float, float, float);
float* TRT_GUEST_ABI dx_QuaternionSquad(float*, const float*, const float*, const float*, const float*, float);
void TRT_GUEST_ABI dx_QuaternionSquadSetup(float*, float*, float*, const float*, const float*, const float*, const float*);
void TRT_GUEST_ABI dx_QuaternionToAxisAngle(const float*, float*, float*);
float* TRT_GUEST_ABI dx_Vec2BaryCentric(float*, const float*, const float*, const float*, float, float);
float* TRT_GUEST_ABI dx_Vec2CatmullRom(float*, const float*, const float*, const float*, const float*, float);
float* TRT_GUEST_ABI dx_Vec2Hermite(float*, const float*, const float*, const float*, const float*, float);
float* TRT_GUEST_ABI dx_Vec2Normalize(float*, const float*);
float* TRT_GUEST_ABI dx_Vec2Transform(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_Vec2TransformArray(float*, u32, const float*, u32, const float*, u32);
float* TRT_GUEST_ABI dx_Vec2TransformCoordArray(float*, u32, const float*, u32, const float*, u32);
float* TRT_GUEST_ABI dx_Vec2TransformNormal(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_Vec2TransformNormalArray(float*, u32, const float*, u32, const float*, u32);
float* TRT_GUEST_ABI dx_Vec3BaryCentric(float*, const float*, const float*, const float*, float, float);
float* TRT_GUEST_ABI dx_Vec3CatmullRom(float*, const float*, const float*, const float*, const float*, float);
float* TRT_GUEST_ABI dx_Vec3Hermite(float*, const float*, const float*, const float*, const float*, float);
float* TRT_GUEST_ABI dx_Vec3Project(float*, const float*, const void*, const float*, const float*, const float*);
float* TRT_GUEST_ABI dx_Vec3ProjectArray(float*, u32, const float*, u32, const void*, const float*, const float*, const float*, u32);
float* TRT_GUEST_ABI dx_Vec3Transform(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_Vec3TransformArray(float*, u32, const float*, u32, const float*, u32);
float* TRT_GUEST_ABI dx_Vec3TransformCoordArray(float*, u32, const float*, u32, const float*, u32);
float* TRT_GUEST_ABI dx_Vec3TransformNormalArray(float*, u32, const float*, u32, const float*, u32);
float* TRT_GUEST_ABI dx_Vec3Unproject(float*, const float*, const void*, const float*, const float*, const float*);
float* TRT_GUEST_ABI dx_Vec3UnprojectArray(float*, u32, const float*, u32, const void*, const float*, const float*, const float*, u32);
float* TRT_GUEST_ABI dx_Vec4BaryCentric(float*, const float*, const float*, const float*, float, float);
float* TRT_GUEST_ABI dx_Vec4CatmullRom(float*, const float*, const float*, const float*, const float*, float);
float* TRT_GUEST_ABI dx_Vec4Cross(float*, const float*, const float*, const float*);
float* TRT_GUEST_ABI dx_Vec4Hermite(float*, const float*, const float*, const float*, const float*, float);
float* TRT_GUEST_ABI dx_Vec4TransformArray(float*, u32, const float*, u32, const float*, u32);
u16* TRT_GUEST_ABI dx_Float32To16Array(u16*, const float*, u32);
float* TRT_GUEST_ABI dx_Float16To32Array(float*, const u16*, u32);
float TRT_GUEST_ABI dx_FresnelTerm(float, float);
float* TRT_GUEST_ABI dx_SHAdd(float*, u32, const float*, const float*);
float TRT_GUEST_ABI dx_SHDot(u32, const float*, const float*);
int TRT_GUEST_ABI dx_SHEvalConeLight(u32, const float*, float, float, float, float, float*, float*, float*);
float* TRT_GUEST_ABI dx_SHEvalDirection(float*, u32, const float*);
int TRT_GUEST_ABI dx_SHEvalDirectionalLight(u32, const float*, float, float, float, float*, float*, float*);
int TRT_GUEST_ABI dx_SHEvalHemisphereLight(u32, const float*, float, float, float*, float*, float*);
int TRT_GUEST_ABI dx_SHEvalSphericalLight(u32, const float*, float, float, float, float, float*, float*, float*);
float* TRT_GUEST_ABI dx_SHMultiply2(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_SHMultiply3(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_SHMultiply4(float*, const float*, const float*);
float* TRT_GUEST_ABI dx_SHRotate(float*, u32, const float*, const float*);
float* TRT_GUEST_ABI dx_SHRotateZ(float*, u32, float, const float*);
float* TRT_GUEST_ABI dx_SHScale(float*, u32, const float*, const float);
int TRT_GUEST_ABI dx_IntersectTri(const float*, const float*, const float*, const float*, const float*, float*, float*, float*);
int TRT_GUEST_ABI dx_SphereBoundProbe(const float*, float, const float*, const float*);
int TRT_GUEST_ABI dx_BoxBoundProbe(const float*, const float*, const float*, const float*);
int TRT_GUEST_ABI dx_ComputeBoundingBox(const float*, u32, u32, float*, float*);
int TRT_GUEST_ABI dx_ComputeBoundingSphere(const float*, u32, u32, float*, float*);
int TRT_GUEST_ABI dx_AssembleShaderFromFileA(const char*, const void*, const void*, u32, void**, void**);
int TRT_GUEST_ABI dx_AssembleShaderFromFileW(const u16*, const void*, const void*, u32, void**, void**);
int TRT_GUEST_ABI dx_AssembleShaderFromResourceA(void*, const char*, const void*, const void*, u32, void**, void**);
int TRT_GUEST_ABI dx_AssembleShaderFromResourceW(void*, const u16*, const void*, const void*, u32, void**, void**);
int TRT_GUEST_ABI dx_CompileShaderFromFileA(const char*, const void*, const void*, const char*, const char*, u32, void**, void**, void**);
int TRT_GUEST_ABI dx_CompileShaderFromFileW(const u16*, const void*, const void*, const char*, const char*, u32, void**, void**, void**);
int TRT_GUEST_ABI dx_CompileShaderFromResourceA(void*, const char*, const void*, const void*, const char*, const char*, u32, void**, void**, void**);
int TRT_GUEST_ABI dx_CompileShaderFromResourceW(void*, const u16*, const void*, const void*, const char*, const char*, u32, void**, void**, void**);
int TRT_GUEST_ABI dx_PreprocessShaderFromFileA(const char*, const void*, const void*, void**, void**);
int TRT_GUEST_ABI dx_PreprocessShaderFromFileW(const u16*, const void*, const void*, void**, void**);
int TRT_GUEST_ABI dx_PreprocessShaderFromResourceA(void*, const char*, const void*, const void*, void**, void**);
int TRT_GUEST_ABI dx_PreprocessShaderFromResourceW(void*, const u16*, const void*, const void*, void**, void**);
int TRT_GUEST_ABI dx_CreateTextureFromFileA(void*, const char*, void**);
int TRT_GUEST_ABI dx_CreateTextureFromResourceA(void*, void*, const char*, void**);
int TRT_GUEST_ABI dx_CreateTextureFromResourceW(void*, void*, const u16*, void**);
int TRT_GUEST_ABI dx_CreateTextureFromResourceExA(void*, void*, const char*, u32, u32, u32, u32, u32, u32, u32, u32, u32, void*, void*, void**);
int TRT_GUEST_ABI dx_CreateTextureFromResourceExW(void*, void*, const u16*, u32, u32, u32, u32, u32, u32, u32, u32, u32, void*, void*, void**);
int TRT_GUEST_ABI dx_CreateCubeTexture(void*, u32, u32, u32, u32, u32, void**);
int TRT_GUEST_ABI dx_CreateVolumeTexture(void*, u32, u32, u32, u32, u32, u32, void**);
int TRT_GUEST_ABI dx_GetImageInfoFromFileA(const char*, void*);
int TRT_GUEST_ABI dx_GetImageInfoFromFileW(const u16*, void*);
int TRT_GUEST_ABI dx_GetImageInfoFromFileInMemory(const void*, u32, void*);
int TRT_GUEST_ABI dx_GetImageInfoFromResourceA(void*, const char*, void*);
int TRT_GUEST_ABI dx_GetImageInfoFromResourceW(void*, const u16*, void*);
int TRT_GUEST_ABI dx_CheckTextureRequirements(void*, u32*, u32*, u32*, u32, u32*, u32);
int TRT_GUEST_ABI dx_CheckCubeTextureRequirements(void*, u32*, u32*, u32, u32*, u32);
int TRT_GUEST_ABI dx_CheckVolumeTextureRequirements(void*, u32*, u32*, u32*, u32*, u32, u32*, u32);
u32 TRT_GUEST_ABI dx_GetShaderSize(const u32*);
int TRT_GUEST_ABI dx_FindShaderComment(const u32*, u32, const void**, u32*);
int TRT_GUEST_ABI dx_GetShaderSamplers(const u32*, const char**, u32*);
int TRT_GUEST_ABI dx_GetShaderInputSemantics(const u32*, void*, u32*);
int TRT_GUEST_ABI dx_GetShaderOutputSemantics(const u32*, void*, u32*);
const char* TRT_GUEST_ABI dx_GetPixelShaderProfile(void*);
const char* TRT_GUEST_ABI dx_GetVertexShaderProfile(void*);
u32 TRT_GUEST_ABI dx_GetDriverLevel(void*);

// ---- D3DX9 remaining-93 batch (mesh/effect/font/surface). ----
int TRT_GUEST_ABI dx_CleanMesh(u32 clean_type, void* mesh_in, const u32* adjacency_in, void** mesh_out, u32* adjacency_out, void** errors);
int TRT_GUEST_ABI dx_ComputeNormalMap(void* texture, void* src_texture, const void* src_palette, u32 flags, u32 channel, float amplitude);
int TRT_GUEST_ABI dx_ComputeNormals(void* mesh, const u32* adjacency);
int TRT_GUEST_ABI dx_ComputeTangentFrameEx( void* mesh_in, u32 texture_semantic, u32 texture_idx, u32 u_semantic, u32 u_idx, u32 v_semantic, u32 v_idx, u32 normal_semantic, u32 normal_idx, u32 flags, const u32* adjacency, float partial_edge_threshold, float singular_point_threshold, float normal_edge_threshold, void** mesh_out, void** vertex_mapping);
int TRT_GUEST_ABI dx_ConvertMeshSubsetToSingleStrip(void* mesh_in, u32 attribute_id, u32 ib_flags, void** index_buffer, u32* index_count);
int TRT_GUEST_ABI dx_CreateAnimationController(u32 max_animation_outputs, u32 max_animation_sets, u32 max_tracks, u32 max_events, void** animation_controller);
int TRT_GUEST_ABI dx_CreateBox(void* device, float width, float height, float depth, void** mesh, void** adjacency);
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileA(void* dev, const char* path, void** out);
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileExA( void* dev, const char* path, u32 size, u32 mip_levels, u32 usage, u32 format, u32 pool, u32 filter, u32 mip_filter, u32 color_key, void* src_info, void* palette, void** out);
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileExW( void* dev, const u16* path, u32 size, u32 mip_levels, u32 usage, u32 format, u32 pool, u32 filter, u32 mip_filter, u32 color_key, void* src_info, void* palette, void** out);
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileInMemory(void* dev, const void* data, u32 bytes, void** out);
int TRT_GUEST_ABI dx_CreateCubeTextureFromFileW(void* dev, const u16* path, void** out);
int TRT_GUEST_ABI dx_CreateCylinder(void* device, float radius1, float radius2, float length, u32 slices, u32 stacks, void** mesh, void** adjacency);
int TRT_GUEST_ABI dx_CreateEffectCompiler(const char* src, u32 len, const void* defines, void* include, u32 flags, void** compiler, void** errors);
int TRT_GUEST_ABI dx_CreateEffectCompilerFromFileA(const char* file, const void* defines, void* include, u32 flags, void** compiler, void** errors);
int TRT_GUEST_ABI dx_CreateEffectCompilerFromFileW(const u16* file, const void* defines, void* include, u32 flags, void** compiler, void** errors);
int TRT_GUEST_ABI dx_CreateEffectCompilerFromResourceA(void* module, const char* resource, const void* defines, void* include, u32 flags, void** compiler, void** errors);
int TRT_GUEST_ABI dx_CreateEffectCompilerFromResourceW(void* module, const u16* resource, const void* defines, void* include, u32 flags, void** compiler, void** errors);
int TRT_GUEST_ABI dx_CreateEffectEx(void* device, const void* src, u32 len, const void* defines, void* include, const char* skip_constants, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromFileA(void* device, const char* file, const void* defines, void* include, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromFileExA(void* device, const char* file, const void* defines, void* include, const char* skip_constants, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromFileExW(void* device, const u16* file, const void* defines, void* include, const char* skip_constants, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromFileW(void* device, const u16* file, const void* defines, void* include, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromResourceA(void* device, void* module, const char* resource, const void* defines, void* include, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromResourceExA( void* device, void* module, const char* resource, const void* defines, void* include, const char* skip_constants, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromResourceExW( void* device, void* module, const u16* resource, const void* defines, void* include, const char* skip_constants, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectFromResourceW(void* device, void* module, const u16* resource, const void* defines, void* include, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_CreateEffectPool(void** pool);
int TRT_GUEST_ABI dx_CreateFontIndirectA(void* dev, const void* desc, void** out_font);
int TRT_GUEST_ABI dx_CreateFontIndirectW(void* dev, const void* desc, void** out_font);
int TRT_GUEST_ABI dx_CreateKeyframedAnimationSet( const char* name, double ticks_per_second, u32 playback_type, u32 animation_count, u32 callback_key_count, const void* callback_keys, void** animation_set);
int TRT_GUEST_ABI dx_CreateLine(void* dev, void** out_line);
int TRT_GUEST_ABI dx_CreateMesh(u32 face_count, u32 vertex_count, u32 flags, const void* declaration, void* device, void** mesh);
int TRT_GUEST_ABI dx_CreateMeshFVF(u32 face_count, u32 vertex_count, u32 flags, u32 fvf, void* device, void** mesh);
int TRT_GUEST_ABI dx_CreatePolygon(void* device, float length, u32 sides, void** mesh, void** adjacency);
int TRT_GUEST_ABI dx_CreateRenderToEnvMap(void* dev, u32 size, u32 mip_levels, u32 format, int depth_stencil, u32 depth_stencil_format, void** out);
int TRT_GUEST_ABI dx_CreateRenderToSurface(void* dev, u32 width, u32 height, u32 format, int depth_stencil, u32 depth_stencil_format, void** out);
int TRT_GUEST_ABI dx_CreateSkinInfo(u32 vertex_count, const void* declaration, u32 bone_count, void** skin_info);
int TRT_GUEST_ABI dx_CreateSkinInfoFVF(u32 vertex_count, u32 fvf, u32 bone_count, void** skin_info);
int TRT_GUEST_ABI dx_CreateSphere(void* device, float radius, u32 slices, u32 stacks, void** mesh, void** adjacency);
int TRT_GUEST_ABI dx_CreateTeapot(void* device, void** mesh, void** adjacency);
int TRT_GUEST_ABI dx_CreateTextA(void* dev, void* hdc, const char* text, float deviation, float extrusion, void** mesh_out, void** adjacency, void* glyph_metrics);
int TRT_GUEST_ABI dx_CreateTextureShader(const u32* function, void** out);
int TRT_GUEST_ABI dx_CreateTextW(void* dev, void* hdc, const u16* text, float deviation, float extrusion, void** mesh_out, void** adjacency, void* glyph_metrics);
int TRT_GUEST_ABI dx_CreateTorus(void* device, float inner_radius, float outer_radius, u32 sides, u32 rings, void** mesh, void** adjacency);
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileA(void* dev, const char* path, void** out);
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileExA( void* dev, const char* path, u32 width, u32 height, u32 depth, u32 mip_levels, u32 usage, u32 format, u32 pool, u32 filter, u32 mip_filter, u32 color_key, void* src_info, void* palette, void** out);
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileExW( void* dev, const u16* path, u32 width, u32 height, u32 depth, u32 mip_levels, u32 usage, u32 format, u32 pool, u32 filter, u32 mip_filter, u32 color_key, void* src_info, void* palette, void** out);
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileInMemory(void* dev, const void* data, u32 bytes, void** out);
int TRT_GUEST_ABI dx_CreateVolumeTextureFromFileW(void* dev, const u16* path, void** out);
int TRT_GUEST_ABI dx_DisassembleEffect(void* effect, int enable_color_code, void** disassembly);
int TRT_GUEST_ABI dx_FileCreate(void** file);
int TRT_GUEST_ABI dx_FillCubeTextureTX(void* cube, void* shader);
int TRT_GUEST_ABI dx_FillTextureTX(void* texture, void* shader);
int TRT_GUEST_ABI dx_FillVolumeTextureTX(void* texture, void* shader);
int TRT_GUEST_ABI dx_FrameDestroy(void* frame_root, void* alloc);
void* TRT_GUEST_ABI dx_FrameFind(const void* root, const char* name);
int TRT_GUEST_ABI dx_FVFFromDeclarator(const void* declaration, u32* fvf);
u32 TRT_GUEST_ABI dx_GetDeclLength(const void* decl);
u32 TRT_GUEST_ABI dx_GetDeclVertexSize(const void* decl, u32 stream_idx);
u32 TRT_GUEST_ABI dx_GetFVFVertexSize(u32 fvf);
int TRT_GUEST_ABI dx_GetShaderConstantTableEx(const u32* byte_code, u32 flags, void** constant_table);
int TRT_GUEST_ABI dx_Intersect(void* mesh, const float* ray_pos, const float* ray_dir, int* hit, u32* face_idx, float* u, float* v, float* distance, void** hits, u32* hit_count);
int TRT_GUEST_ABI dx_IntersectSubset(void* mesh, u32 attribute_id, const float* ray_pos, const float* ray_dir, int* hit, u32* face_idx, float* u, float* v, float* distance, void** hits, u32* hit_count);
int TRT_GUEST_ABI dx_LoadMeshFromXA(const char* filename, u32 flags, void* device, void** adjacency, void** materials, void** effect_instances, u32* material_count, void** mesh);
int TRT_GUEST_ABI dx_LoadMeshFromXInMemory(const void* data, u32 data_size, u32 flags, void* device, void** adjacency, void** materials, void** effect_instances, u32* material_count, void** mesh);
int TRT_GUEST_ABI dx_LoadMeshFromXResource(void* module, const char* resource, const char* resource_type, u32 flags, void* device, void** adjacency, void** materials, void** effect_instances, u32* material_count, void** mesh);
int TRT_GUEST_ABI dx_LoadMeshFromXW(const u16* filename, u32 flags, void* device, void** adjacency, void** materials, void** effect_instances, u32* material_count, void** mesh);
int TRT_GUEST_ABI dx_LoadMeshHierarchyFromXA(const char* filename, u32 flags, void* device, void* alloc, void* user_data_loader, void** frame_hierarchy, void** animation_controller);
int TRT_GUEST_ABI dx_LoadMeshHierarchyFromXInMemory( const void* data, u32 data_size, u32 flags, void* device, void* alloc, void* user_data_loader, void** frame_hierarchy, void** animation_controller);
int TRT_GUEST_ABI dx_LoadMeshHierarchyFromXW(const u16* filename, u32 flags, void* device, void* alloc, void* user_data_loader, void** frame_hierarchy, void** animation_controller);
int TRT_GUEST_ABI dx_LoadSkinMeshFromXof(void* file_data, u32 flags, void* device, void** adjacency, void** materials, void** effect_instances, u32* material_count, void** skin_info, void** mesh);
int TRT_GUEST_ABI dx_LoadSurfaceFromFileA(void* dst_surface, const void* dst_palette, const void* dst_rect, const char* src_file, const void* src_rect, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadSurfaceFromFileInMemory(void* dst_surface, const void* dst_palette, const void* dst_rect, const void* src_data, u32 src_data_size, const void* src_rect, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadSurfaceFromFileW(void* dst_surface, const void* dst_palette, const void* dst_rect, const u16* src_file, const void* src_rect, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadSurfaceFromMemory(void* dst_surface, const void* dst_palette, const void* dst_rect, const void* src_memory, u32 src_format, u32 src_pitch, const void* src_palette, const void* src_rect, u32 filter, u32 color_key);
int TRT_GUEST_ABI dx_LoadSurfaceFromResourceA(void* dst_surface, const void* dst_palette, const void* dst_rect, void* src_module, const char* resource, const void* src_rect, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadSurfaceFromResourceW(void* dst_surface, const void* dst_palette, const void* dst_rect, void* src_module, const u16* resource, const void* src_rect, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadVolumeFromFileA(void* dst_volume, const void* dst_palette, const void* dst_box, const char* filename, const void* src_box, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadVolumeFromFileInMemory(void* dst_volume, const void* dst_palette, const void* dst_box, const void* src_data, u32 src_data_size, const void* src_box, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadVolumeFromFileW(void* dst_volume, const void* dst_palette, const void* dst_box, const u16* filename, const void* src_box, u32 filter, u32 color_key, void* src_info);
int TRT_GUEST_ABI dx_LoadVolumeFromMemory(void* dst_volume, const void* dst_palette, const void* dst_box, const void* src_memory, u32 src_format, u32 src_row_pitch, u32 src_slice_pitch, const void* src_palette, const void* src_box, u32 filter, u32 color_key);
int TRT_GUEST_ABI dx_LoadVolumeFromVolume(void* dst_volume, const void* dst_palette, const void* dst_box, void* src_volume, const void* src_palette, const void* src_box, u32 filter, u32 color_key);
int TRT_GUEST_ABI dx_OptimizeFaces(const void* indices, u32 face_count, u32 vertex_count, int idx_32bit, u32* face_remap);
int TRT_GUEST_ABI dx_OptimizeVertices(const void* indices, u32 face_count, u32 vertex_count, int idx_32bit, u32* vertex_remap);
int TRT_GUEST_ABI dx_SaveSurfaceToFileW(const u16* dst_filename, u32 file_format, void* src_surface, const void* src_palette, const void* src_rect);
int TRT_GUEST_ABI dx_SaveVolumeToFileA(const char* dst_filename, u32 file_format, void* src_volume, const void* src_palette, const void* src_box);
int TRT_GUEST_ABI dx_SaveVolumeToFileInMemory(void** dst_buffer, u32 file_format, void* src_volume, const void* src_palette, const void* src_box);
int TRT_GUEST_ABI dx_SaveVolumeToFileW(const u16* dst_filename, u32 file_format, void* src_volume, const void* src_palette, const void* src_box);
int TRT_GUEST_ABI dx_SHProjectCubeMap(u32 order, void* texture, float* red, float* green, float* blue);
int TRT_GUEST_ABI dx_TessellateNPatches(void* mesh_in, const u32* adjacency_in, float segment_count, int quad_interp, void** mesh_out, void** adjacency_out);
int TRT_GUEST_ABI dx_ValidMesh(void* mesh, const u32*, void** errors);
int TRT_GUEST_ABI dx_WeldVertices(void* mesh, u32 flags, const float* epsilons, const u32* adjacency_in, u32* adjacency_out, u32* face_remap_out, void** vertex_remap_out);
int TRT_GUEST_ABI dx_CreateEffect_real(void* device, const void* src, u32 len, const void* defines, void* include, u32 flags, void* pool, void** effect, void** errors);
int TRT_GUEST_ABI dx_GetShaderConstantTable_real(const u32* byte_code, void** constant_table);
int TRT_GUEST_ABI dx_CreateFontW_real(void* dev, int height, u32 width, u32 weight, u32 mip_levels, int italic, u32 charset, u32 precision, u32 quality, u32 pitch_and_family, const u16* face, void** out_font);
int TRT_GUEST_ABI dx_CreateFontA_real(void* dev, int height, u32 width, u32 weight, u32 mip_levels, int italic, u32 charset, u32 precision, u32 quality, u32 pitch_and_family, const char* face, void** out_font);

  static const trt_named_fn k_fns[] = {
      {"D3DXMatrixIdentity", (void*)&dx_MatrixIdentity},
      {"D3DXMatrixTranslation", (void*)&dx_MatrixTranslate},
      {"D3DXMatrixScaling", (void*)&dx_MatrixScale},
      {"D3DXMatrixRotationX", (void*)&dx_MatrixRotateX},
      {"D3DXMatrixRotationY", (void*)&dx_MatrixRotateY},
      {"D3DXMatrixRotationZ", (void*)&dx_MatrixRotateZ},
      {"D3DXMatrixMultiply", (void*)&dx_MatrixMultiply},
      {"D3DXMatrixLookAtRH", (void*)&dx_MatrixLookAtRH},
      {"D3DXMatrixRotationAxis", (void*)&dx_MatrixRotationAxis},
      {"D3DXMatrixTransformation2D", (void*)&dx_MatrixTransformation2D},
      {"D3DXPlaneFromPoints", (void*)&dx_PlaneFromPoints},
      {"D3DXVec3TransformNormal", (void*)&dx_Vec3TransformNormal},
      {"D3DXDeclaratorFromFVF", (void*)&dx_DeclaratorFromFVF},
      {"D3DXDisassembleShader", (void*)&dx_DisassembleShader},
      {"D3DXMatrixPerspectiveFovLH", (void*)&dx_MatrixPerspectiveFovLH},
      {"D3DXMatrixPerspectiveFovRH", (void*)&dx_MatrixPerspectiveFovRH},
      {"D3DXMatrixOrthoLH", (void*)&dx_MatrixOrthoLH},
      {"D3DXMatrixOrthoOffCenterLH", (void*)&dx_MatrixOrthoOffCenterLH},
      {"D3DXMatrixOrthoOffCenterRH", (void*)&dx_MatrixOrthoOffCenterRH},
      {"D3DXMatrixPerspectiveOffCenterRH", (void*)&dx_MatrixPerspectiveOffCenterRH},
      {"D3DXMatrixPerspectiveRH", (void*)&dx_MatrixPerspectiveRH},
      {"D3DXMatrixLookAtLH", (void*)&dx_MatrixLookAtLH},
      {"D3DXMatrixInverse", (void*)&dx_MatrixInverse},
      {"D3DXMatrixTranspose", (void*)&dx_MatrixTranspose},
      {"D3DXMatrixAffineTransformation",
       (void*)&dx_MatrixAffineTransformation},
      {"D3DXVec4Transform", (void*)&dx_Vec4Transform},
      {"D3DXVec3TransformCoord", (void*)&dx_Vec3TransformCoord},
      {"D3DXVec2TransformCoord", (void*)&dx_Vec2TransformCoord},
      {"D3DXVec4Normalize", (void*)&dx_Vec4Normalize},
      {"D3DXPlaneTransform", (void*)&dx_PlaneTransform},
      {"D3DXPlaneNormalize", (void*)&dx_PlaneNormalize},
      {"D3DXVec3Normalize", (void*)&dx_Vec3Normalize},
      {"D3DXVec3Cross", (void*)&dx_Vec3Cross},
      {"D3DXVec3Dot", (void*)&dx_Vec3Dot},
      {"D3DXVec3Length", (void*)&dx_Vec3Length},
      {"D3DXQuaternionRotationMatrix",
       (void*)&dx_QuatRotationMatrix},
      {"D3DXQuaternionSlerp", (void*)&dx_QuatSlerp},
      {"D3DXCreateTextureFromFileInMemory",
       (void*)&dx_CreateTextureFromFileInMemory},
      {"D3DXCreateTexture", (void*)&dx_CreateTexture},
      {"D3DXAssembleShader", (void*)&dx_AssembleShader},
      {"D3DXPreprocessShader", (void*)&dx_PreprocessShader},
      {"D3DXGetShaderVersion", (void*)&dx_GetShaderVersion},
      {"D3DXCompileShader", (void*)&dx_CompileShader},
      {"D3DXDebugMute", (void*)&dx_DebugMute},
      {"D3DXCreateMatrixStack", (void*)&dx_CreateMatrixStack},
      {"D3DXCreateSprite", (void*)&dx_CreateSprite},
      {"D3DXCreateTextureFromFileInMemoryEx",
       (void*)&dx_CreateTextureFromFileInMemoryEx},
      {"D3DXCreateTextureFromFileW", (void*)&dx_CreateTextureFromFileW},
      {"D3DXCreateTextureFromFileExW", (void*)&dx_CreateTextureFromFileExW},
      {"D3DXCreateTextureFromResourceExW", (void*)&dx_CreateTextureFromResourceExW},
      {"D3DXCreateCubeTexture", (void*)&dx_CreateCubeTexture},
      {"D3DXCreateCubeTextureFromFileInMemoryEx", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateVolumeTexture", (void*)&dx_CreateVolumeTexture},
      {"D3DXCreateVolumeTextureFromFileInMemoryEx",
       (void*)&dx9_stub_e_notimpl},
      {"D3DXFilterTexture", (void*)&dx_FilterTexture},
      {"D3DXLoadSurfaceFromSurface", (void*)&dx_LoadSurfaceFromSurface},
      {"D3DXSaveTextureToFileA", (void*)&dx_SaveTextureToFileA},
      {"D3DXSaveSurfaceToFileA", (void*)&dx_SaveSurfaceToFileA},
      {"D3DXSaveSurfaceToFileInMemory", (void*)&dx_SaveSurfaceToFileInMemory},
      {"D3DXCreateTextureFromFileExA", (void*)&dx_CreateTextureFromFileExA},
      {"D3DXSaveTextureToFileInMemory", (void*)&dx_SaveTextureToFileInMemory},
      {"D3DXSaveTextureToFileW", (void*)&dx_SaveTextureToFileW},
      {"D3DXCreateEffect", (void*)&dx_CreateEffect_real},
      {"D3DXGetShaderConstantTable", (void*)&dx_GetShaderConstantTable_real},
      {"D3DXCreateFontW", (void*)&dx_CreateFontW_real},
      {"D3DXCreateFontA", (void*)&dx_CreateFontA_real},
      {"D3DXCreateBuffer", (void*)&dx_CreateBuffer},
      {"D3DXFillTexture", (void*)&dx_FillTexture},
      {"D3DXFillCubeTexture", (void*)&dx_FillCubeTexture},
      {"D3DXFillVolumeTexture", (void*)&dx_FillVolumeTexture},
      {"D3DXColorAdjustContrast", (void*)&dx_ColorAdjustContrast},
      {"D3DXColorAdjustSaturation", (void*)&dx_ColorAdjustSaturation},
      {"D3DXMatrixAffineTransformation2D", (void*)&dx_MatrixAffineTransformation2D},
      {"D3DXMatrixDecompose", (void*)&dx_MatrixDecompose},
      {"D3DXMatrixDeterminant", (void*)&dx_MatrixDeterminant},
      {"D3DXMatrixMultiplyTranspose", (void*)&dx_MatrixMultiplyTranspose},
      {"D3DXMatrixOrthoRH", (void*)&dx_MatrixOrthoRH},
      {"D3DXMatrixPerspectiveLH", (void*)&dx_MatrixPerspectiveLH},
      {"D3DXMatrixPerspectiveOffCenterLH", (void*)&dx_MatrixPerspectiveOffCenterLH},
      {"D3DXMatrixReflect", (void*)&dx_MatrixReflect},
      {"D3DXMatrixRotationQuaternion", (void*)&dx_MatrixRotationQuaternion},
      {"D3DXMatrixRotationYawPitchRoll", (void*)&dx_MatrixRotationYawPitchRoll},
      {"D3DXMatrixShadow", (void*)&dx_MatrixShadow},
      {"D3DXMatrixTransformation", (void*)&dx_MatrixTransformation},
      {"D3DXPlaneFromPointNormal", (void*)&dx_PlaneFromPointNormal},
      {"D3DXPlaneIntersectLine", (void*)&dx_PlaneIntersectLine},
      {"D3DXPlaneTransformArray", (void*)&dx_PlaneTransformArray},
      {"D3DXQuaternionBaryCentric", (void*)&dx_QuaternionBaryCentric},
      {"D3DXQuaternionExp", (void*)&dx_QuaternionExp},
      {"D3DXQuaternionInverse", (void*)&dx_QuaternionInverse},
      {"D3DXQuaternionLn", (void*)&dx_QuaternionLn},
      {"D3DXQuaternionMultiply", (void*)&dx_QuaternionMultiply},
      {"D3DXQuaternionNormalize", (void*)&dx_QuaternionNormalize},
      {"D3DXQuaternionRotationAxis", (void*)&dx_QuaternionRotationAxis},
      {"D3DXQuaternionRotationYawPitchRoll", (void*)&dx_QuaternionRotationYawPitchRoll},
      {"D3DXQuaternionSquad", (void*)&dx_QuaternionSquad},
      {"D3DXQuaternionSquadSetup", (void*)&dx_QuaternionSquadSetup},
      {"D3DXQuaternionToAxisAngle", (void*)&dx_QuaternionToAxisAngle},
      {"D3DXVec2BaryCentric", (void*)&dx_Vec2BaryCentric},
      {"D3DXVec2CatmullRom", (void*)&dx_Vec2CatmullRom},
      {"D3DXVec2Hermite", (void*)&dx_Vec2Hermite},
      {"D3DXVec2Normalize", (void*)&dx_Vec2Normalize},
      {"D3DXVec2Transform", (void*)&dx_Vec2Transform},
      {"D3DXVec2TransformArray", (void*)&dx_Vec2TransformArray},
      {"D3DXVec2TransformCoordArray", (void*)&dx_Vec2TransformCoordArray},
      {"D3DXVec2TransformNormal", (void*)&dx_Vec2TransformNormal},
      {"D3DXVec2TransformNormalArray", (void*)&dx_Vec2TransformNormalArray},
      {"D3DXVec3BaryCentric", (void*)&dx_Vec3BaryCentric},
      {"D3DXVec3CatmullRom", (void*)&dx_Vec3CatmullRom},
      {"D3DXVec3Hermite", (void*)&dx_Vec3Hermite},
      {"D3DXVec3Project", (void*)&dx_Vec3Project},
      {"D3DXVec3ProjectArray", (void*)&dx_Vec3ProjectArray},
      {"D3DXVec3Transform", (void*)&dx_Vec3Transform},
      {"D3DXVec3TransformArray", (void*)&dx_Vec3TransformArray},
      {"D3DXVec3TransformCoordArray", (void*)&dx_Vec3TransformCoordArray},
      {"D3DXVec3TransformNormalArray", (void*)&dx_Vec3TransformNormalArray},
      {"D3DXVec3Unproject", (void*)&dx_Vec3Unproject},
      {"D3DXVec3UnprojectArray", (void*)&dx_Vec3UnprojectArray},
      {"D3DXVec4BaryCentric", (void*)&dx_Vec4BaryCentric},
      {"D3DXVec4CatmullRom", (void*)&dx_Vec4CatmullRom},
      {"D3DXVec4Cross", (void*)&dx_Vec4Cross},
      {"D3DXVec4Hermite", (void*)&dx_Vec4Hermite},
      {"D3DXVec4TransformArray", (void*)&dx_Vec4TransformArray},
      {"D3DXFloat32To16Array", (void*)&dx_Float32To16Array},
      {"D3DXFloat16To32Array", (void*)&dx_Float16To32Array},
      {"D3DXFresnelTerm", (void*)&dx_FresnelTerm},
      {"D3DXSHAdd", (void*)&dx_SHAdd},
      {"D3DXSHDot", (void*)&dx_SHDot},
      {"D3DXSHEvalConeLight", (void*)&dx_SHEvalConeLight},
      {"D3DXSHEvalDirection", (void*)&dx_SHEvalDirection},
      {"D3DXSHEvalDirectionalLight", (void*)&dx_SHEvalDirectionalLight},
      {"D3DXSHEvalHemisphereLight", (void*)&dx_SHEvalHemisphereLight},
      {"D3DXSHEvalSphericalLight", (void*)&dx_SHEvalSphericalLight},
      {"D3DXSHMultiply2", (void*)&dx_SHMultiply2},
      {"D3DXSHMultiply3", (void*)&dx_SHMultiply3},
      {"D3DXSHMultiply4", (void*)&dx_SHMultiply4},
      {"D3DXSHRotate", (void*)&dx_SHRotate},
      {"D3DXSHRotateZ", (void*)&dx_SHRotateZ},
      {"D3DXSHScale", (void*)&dx_SHScale},
      {"D3DXIntersectTri", (void*)&dx_IntersectTri},
      {"D3DXSphereBoundProbe", (void*)&dx_SphereBoundProbe},
      {"D3DXBoxBoundProbe", (void*)&dx_BoxBoundProbe},
      {"D3DXComputeBoundingBox", (void*)&dx_ComputeBoundingBox},
      {"D3DXComputeBoundingSphere", (void*)&dx_ComputeBoundingSphere},
      {"D3DXAssembleShaderFromFileA", (void*)&dx_AssembleShaderFromFileA},
      {"D3DXAssembleShaderFromFileW", (void*)&dx_AssembleShaderFromFileW},
      {"D3DXAssembleShaderFromResourceA", (void*)&dx_AssembleShaderFromResourceA},
      {"D3DXAssembleShaderFromResourceW", (void*)&dx_AssembleShaderFromResourceW},
      {"D3DXCompileShaderFromFileA", (void*)&dx_CompileShaderFromFileA},
      {"D3DXCompileShaderFromFileW", (void*)&dx_CompileShaderFromFileW},
      {"D3DXCompileShaderFromResourceA", (void*)&dx_CompileShaderFromResourceA},
      {"D3DXCompileShaderFromResourceW", (void*)&dx_CompileShaderFromResourceW},
      {"D3DXPreprocessShaderFromFileA", (void*)&dx_PreprocessShaderFromFileA},
      {"D3DXPreprocessShaderFromFileW", (void*)&dx_PreprocessShaderFromFileW},
      {"D3DXPreprocessShaderFromResourceA", (void*)&dx_PreprocessShaderFromResourceA},
      {"D3DXPreprocessShaderFromResourceW", (void*)&dx_PreprocessShaderFromResourceW},
      {"D3DXCreateTextureFromFileA", (void*)&dx_CreateTextureFromFileA},
      {"D3DXCreateTextureFromResourceA", (void*)&dx_CreateTextureFromResourceA},
      {"D3DXCreateTextureFromResourceW", (void*)&dx_CreateTextureFromResourceW},
      {"D3DXCreateTextureFromResourceExA", (void*)&dx_CreateTextureFromResourceExA},
      {"D3DXGetImageInfoFromFileA", (void*)&dx_GetImageInfoFromFileA},
      {"D3DXGetImageInfoFromFileW", (void*)&dx_GetImageInfoFromFileW},
      {"D3DXGetImageInfoFromFileInMemory", (void*)&dx_GetImageInfoFromFileInMemory},
      {"D3DXGetImageInfoFromResourceA", (void*)&dx_GetImageInfoFromResourceA},
      {"D3DXGetImageInfoFromResourceW", (void*)&dx_GetImageInfoFromResourceW},
      {"D3DXCheckTextureRequirements", (void*)&dx_CheckTextureRequirements},
      {"D3DXCheckCubeTextureRequirements", (void*)&dx_CheckCubeTextureRequirements},
      {"D3DXCheckVolumeTextureRequirements", (void*)&dx_CheckVolumeTextureRequirements},
      {"D3DXGetShaderSize", (void*)&dx_GetShaderSize},
      {"D3DXFindShaderComment", (void*)&dx_FindShaderComment},
      {"D3DXGetShaderSamplers", (void*)&dx_GetShaderSamplers},
      {"D3DXGetShaderInputSemantics", (void*)&dx_GetShaderInputSemantics},
      {"D3DXGetShaderOutputSemantics", (void*)&dx_GetShaderOutputSemantics},
      {"D3DXGetPixelShaderProfile", (void*)&dx_GetPixelShaderProfile},
      {"D3DXGetVertexShaderProfile", (void*)&dx_GetVertexShaderProfile},
      {"D3DXGetDriverLevel", (void*)&dx_GetDriverLevel},
      {"D3DXCleanMesh", (void*)&dx_CleanMesh},
      {"D3DXComputeNormalMap", (void*)&dx_ComputeNormalMap},
      {"D3DXComputeNormals", (void*)&dx_ComputeNormals},
      {"D3DXComputeTangentFrameEx", (void*)&dx_ComputeTangentFrameEx},
      {"D3DXConvertMeshSubsetToSingleStrip", (void*)&dx_ConvertMeshSubsetToSingleStrip},
      {"D3DXCreateAnimationController", (void*)&dx_CreateAnimationController},
      {"D3DXCreateBox", (void*)&dx_CreateBox},
      {"D3DXCreateCubeTextureFromFileA", (void*)&dx_CreateCubeTextureFromFileA},
      {"D3DXCreateCubeTextureFromFileExA", (void*)&dx_CreateCubeTextureFromFileExA},
      {"D3DXCreateCubeTextureFromFileExW", (void*)&dx_CreateCubeTextureFromFileExW},
      {"D3DXCreateCubeTextureFromFileInMemory", (void*)&dx_CreateCubeTextureFromFileInMemory},
      {"D3DXCreateCubeTextureFromFileW", (void*)&dx_CreateCubeTextureFromFileW},
      {"D3DXCreateCylinder", (void*)&dx_CreateCylinder},
      {"D3DXCreateEffectCompiler", (void*)&dx_CreateEffectCompiler},
      {"D3DXCreateEffectCompilerFromFileA", (void*)&dx_CreateEffectCompilerFromFileA},
      {"D3DXCreateEffectCompilerFromFileW", (void*)&dx_CreateEffectCompilerFromFileW},
      {"D3DXCreateEffectCompilerFromResourceA", (void*)&dx_CreateEffectCompilerFromResourceA},
      {"D3DXCreateEffectCompilerFromResourceW", (void*)&dx_CreateEffectCompilerFromResourceW},
      {"D3DXCreateEffectEx", (void*)&dx_CreateEffectEx},
      {"D3DXCreateEffectFromFileA", (void*)&dx_CreateEffectFromFileA},
      {"D3DXCreateEffectFromFileExA", (void*)&dx_CreateEffectFromFileExA},
      {"D3DXCreateEffectFromFileExW", (void*)&dx_CreateEffectFromFileExW},
      {"D3DXCreateEffectFromFileW", (void*)&dx_CreateEffectFromFileW},
      {"D3DXCreateEffectFromResourceA", (void*)&dx_CreateEffectFromResourceA},
      {"D3DXCreateEffectFromResourceExA", (void*)&dx_CreateEffectFromResourceExA},
      {"D3DXCreateEffectFromResourceExW", (void*)&dx_CreateEffectFromResourceExW},
      {"D3DXCreateEffectFromResourceW", (void*)&dx_CreateEffectFromResourceW},
      {"D3DXCreateEffectPool", (void*)&dx_CreateEffectPool},
      {"D3DXCreateFontIndirectA", (void*)&dx_CreateFontIndirectA},
      {"D3DXCreateFontIndirectW", (void*)&dx_CreateFontIndirectW},
      {"D3DXCreateKeyframedAnimationSet", (void*)&dx_CreateKeyframedAnimationSet},
      {"D3DXCreateLine", (void*)&dx_CreateLine},
      {"D3DXCreateMesh", (void*)&dx_CreateMesh},
      {"D3DXCreateMeshFVF", (void*)&dx_CreateMeshFVF},
      {"D3DXCreatePolygon", (void*)&dx_CreatePolygon},
      {"D3DXCreateRenderToEnvMap", (void*)&dx_CreateRenderToEnvMap},
      {"D3DXCreateRenderToSurface", (void*)&dx_CreateRenderToSurface},
      {"D3DXCreateSkinInfo", (void*)&dx_CreateSkinInfo},
      {"D3DXCreateSkinInfoFVF", (void*)&dx_CreateSkinInfoFVF},
      {"D3DXCreateSphere", (void*)&dx_CreateSphere},
      {"D3DXCreateTeapot", (void*)&dx_CreateTeapot},
      {"D3DXCreateTextA", (void*)&dx_CreateTextA},
      {"D3DXCreateTextureShader", (void*)&dx_CreateTextureShader},
      {"D3DXCreateTextW", (void*)&dx_CreateTextW},
      {"D3DXCreateTorus", (void*)&dx_CreateTorus},
      {"D3DXCreateVolumeTextureFromFileA", (void*)&dx_CreateVolumeTextureFromFileA},
      {"D3DXCreateVolumeTextureFromFileExA", (void*)&dx_CreateVolumeTextureFromFileExA},
      {"D3DXCreateVolumeTextureFromFileExW", (void*)&dx_CreateVolumeTextureFromFileExW},
      {"D3DXCreateVolumeTextureFromFileInMemory", (void*)&dx_CreateVolumeTextureFromFileInMemory},
      {"D3DXCreateVolumeTextureFromFileW", (void*)&dx_CreateVolumeTextureFromFileW},
      {"D3DXDisassembleEffect", (void*)&dx_DisassembleEffect},
      {"D3DXFileCreate", (void*)&dx_FileCreate},
      {"D3DXFillCubeTextureTX", (void*)&dx_FillCubeTextureTX},
      {"D3DXFillTextureTX", (void*)&dx_FillTextureTX},
      {"D3DXFillVolumeTextureTX", (void*)&dx_FillVolumeTextureTX},
      {"D3DXFrameDestroy", (void*)&dx_FrameDestroy},
      {"D3DXFrameFind", (void*)&dx_FrameFind},
      {"D3DXFVFFromDeclarator", (void*)&dx_FVFFromDeclarator},
      {"D3DXGetDeclLength", (void*)&dx_GetDeclLength},
      {"D3DXGetDeclVertexSize", (void*)&dx_GetDeclVertexSize},
      {"D3DXGetFVFVertexSize", (void*)&dx_GetFVFVertexSize},
      {"D3DXGetShaderConstantTableEx", (void*)&dx_GetShaderConstantTableEx},
      {"D3DXIntersect", (void*)&dx_Intersect},
      {"D3DXIntersectSubset", (void*)&dx_IntersectSubset},
      {"D3DXLoadMeshFromXA", (void*)&dx_LoadMeshFromXA},
      {"D3DXLoadMeshFromXInMemory", (void*)&dx_LoadMeshFromXInMemory},
      {"D3DXLoadMeshFromXResource", (void*)&dx_LoadMeshFromXResource},
      {"D3DXLoadMeshFromXW", (void*)&dx_LoadMeshFromXW},
      {"D3DXLoadMeshHierarchyFromXA", (void*)&dx_LoadMeshHierarchyFromXA},
      {"D3DXLoadMeshHierarchyFromXInMemory", (void*)&dx_LoadMeshHierarchyFromXInMemory},
      {"D3DXLoadMeshHierarchyFromXW", (void*)&dx_LoadMeshHierarchyFromXW},
      {"D3DXLoadSkinMeshFromXof", (void*)&dx_LoadSkinMeshFromXof},
      {"D3DXLoadSurfaceFromFileA", (void*)&dx_LoadSurfaceFromFileA},
      {"D3DXLoadSurfaceFromFileInMemory", (void*)&dx_LoadSurfaceFromFileInMemory},
      {"D3DXLoadSurfaceFromFileW", (void*)&dx_LoadSurfaceFromFileW},
      {"D3DXLoadSurfaceFromMemory", (void*)&dx_LoadSurfaceFromMemory},
      {"D3DXLoadSurfaceFromResourceA", (void*)&dx_LoadSurfaceFromResourceA},
      {"D3DXLoadSurfaceFromResourceW", (void*)&dx_LoadSurfaceFromResourceW},
      {"D3DXLoadVolumeFromFileA", (void*)&dx_LoadVolumeFromFileA},
      {"D3DXLoadVolumeFromFileInMemory", (void*)&dx_LoadVolumeFromFileInMemory},
      {"D3DXLoadVolumeFromFileW", (void*)&dx_LoadVolumeFromFileW},
      {"D3DXLoadVolumeFromMemory", (void*)&dx_LoadVolumeFromMemory},
      {"D3DXLoadVolumeFromVolume", (void*)&dx_LoadVolumeFromVolume},
      {"D3DXOptimizeFaces", (void*)&dx_OptimizeFaces},
      {"D3DXOptimizeVertices", (void*)&dx_OptimizeVertices},
      {"D3DXSaveSurfaceToFileW", (void*)&dx_SaveSurfaceToFileW},
      {"D3DXSaveVolumeToFileA", (void*)&dx_SaveVolumeToFileA},
      {"D3DXSaveVolumeToFileInMemory", (void*)&dx_SaveVolumeToFileInMemory},
      {"D3DXSaveVolumeToFileW", (void*)&dx_SaveVolumeToFileW},
      {"D3DXSHProjectCubeMap", (void*)&dx_SHProjectCubeMap},
      {"D3DXTessellateNPatches", (void*)&dx_TessellateNPatches},
      {"D3DXValidMesh", (void*)&dx_ValidMesh},
      {"D3DXWeldVertices", (void*)&dx_WeldVertices},
      {"D3DXCpuOptimizations", (void*)&dx_CpuOptimizations},
      {"D3DXGeneratePMesh", (void*)&dx_GeneratePMesh},
      {"D3DXSaveMeshToXA", (void*)&dx_SaveMeshToXA},
      {"D3DXConcatenateMeshes", (void*)&dx_ConcatenateMeshes},
      {"D3DXCreatePRTEngine", (void*)&dx_CreatePRTEngine},
      {"D3DXCreatePRTBuffer", (void*)&dx_CreatePRTBuffer},
      {"D3DXCreateTextureGutterHelper", (void*)&dx_CreateTextureGutterHelper},
  };
  using version_check = int (TRT_GUEST_ABI*)(u32, u32);
  static const version_check versions[] = {
    dx_check_version<24>, dx_check_version<25>, dx_check_version<26>, dx_check_version<27>,
    dx_check_version<28>, dx_check_version<29>, dx_check_version<30>, dx_check_version<31>,
    dx_check_version<32>, dx_check_version<33>, dx_check_version<34>, dx_check_version<35>,
    dx_check_version<36>, dx_check_version<37>, dx_check_version<38>, dx_check_version<39>,
    dx_check_version<40>, dx_check_version<41>, dx_check_version<42>, dx_check_version<43>,
  };
  for (u32 i = 0; i < sizeof(versions) / sizeof(versions[0]); ++i) {
    char dll[24];
    snprintf(dll, sizeof(dll), "d3dx9_%u.dll", 24 + i);
    trt_module_register(dll, TRT_ROUTE_BUILTIN, k_fns, sizeof(k_fns)/sizeof(k_fns[0]));
    const trt_named_fn version = {"D3DXCheckVersion", (void*)versions[i]};
    trt_module_register(dll, TRT_ROUTE_BUILTIN, &version, 1);
  }
  // Share D3DX math & float16 helpers onto d3dx10_33..43 (Splinter Cell Conviction uses d3dx10_41).
  static const trt_named_fn k_d3dx10_math_fns[] = {
      {"D3DXCpuOptimizations", (void*)&dx_CpuOptimizations},
      {"D3DXVec3Normalize", (void*)&dx_Vec3Normalize},
      {"D3DXVec3TransformCoord", (void*)&dx_Vec3TransformCoord},
      {"D3DXVec3TransformNormal", (void*)&dx_Vec3TransformNormal},
      {"D3DXQuaternionMultiply", (void*)&dx_QuaternionMultiply},
      {"D3DXQuaternionRotationAxis", (void*)&dx_QuaternionRotationAxis},
      {"D3DXQuaternionRotationMatrix", (void*)&dx_QuatRotationMatrix},
      {"D3DXQuaternionInverse", (void*)&dx_QuaternionInverse},
      {"D3DXQuaternionRotationYawPitchRoll", (void*)&dx_QuaternionRotationYawPitchRoll},
      {"D3DXQuaternionSlerp", (void*)&dx_QuatSlerp},
      {"D3DXMatrixInverse", (void*)&dx_MatrixInverse},
      {"D3DXMatrixRotationQuaternion", (void*)&dx_MatrixRotationQuaternion},
      {"D3DXMatrixOrthoRH", (void*)&dx_MatrixOrthoRH},
      {"D3DXMatrixOrthoLH", (void*)&dx_MatrixOrthoLH},
      {"D3DXMatrixPerspectiveOffCenterRH", (void*)&dx_MatrixPerspectiveOffCenterRH},
      {"D3DXMatrixPerspectiveRH", (void*)&dx_MatrixPerspectiveRH},
      {"D3DXMatrixLookAtRH", (void*)&dx_MatrixLookAtRH},
      {"D3DXMatrixLookAtLH", (void*)&dx_MatrixLookAtLH},
      {"D3DXMatrixTranspose", (void*)&dx_MatrixTranspose},
      {"D3DXMatrixMultiplyTranspose", (void*)&dx_MatrixMultiplyTranspose},
      {"D3DXFloat16To32Array", (void*)&dx_Float16To32Array},
      {"D3DXFloat32To16Array", (void*)&dx_Float32To16Array},
  };
  for (u32 ver = 33; ver <= 43; ++ver) {
    char dll[24];
    snprintf(dll, sizeof(dll), "d3dx10_%u.dll", ver);
    trt_module_register(dll, TRT_ROUTE_BUILTIN, k_d3dx10_math_fns,
                        sizeof(k_d3dx10_math_fns) / sizeof(k_d3dx10_math_fns[0]));
  }
  static const trt_named_fn k_d3dxof_fns[] = {
      {"DirectXFileCreate", (void*)&dx_DirectXFileCreate},
  };
  trt_module_register("d3dxof.dll", TRT_ROUTE_BUILTIN, k_d3dxof_fns,
                      sizeof(k_d3dxof_fns) / sizeof(k_d3dxof_fns[0]));
  // D3DX8 (d3dx8_92 common, d3dx8_81 older): register only the subset whose
  // signature/layout is identical in d3dx8 and d3dx9 (math, texture/surface
  // load, image info, matrix stack, buffer, intersect, bounding, shapes).
  // Effect/font/mesh-load/SH/PRT differ or are d3dx9-only and stay absent
  // (named missing) rather than bound with a wrong arity. Differing entry
  // points get the dx8_* adapters above.
  {
    static const char* const k_d3dx8_prefixes[] = {
        "D3DXMatrix", "D3DXVec", "D3DXQuaternion", "D3DXColor", "D3DXPlane",
        "D3DXCreateTexture", "D3DXCreateCubeTexture",
        "D3DXCreateVolumeTexture", "D3DXGetImageInfo", "D3DXFilterTexture",
        "D3DXLoadSurfaceFrom", "D3DXLoadVolumeFrom", "D3DXSaveTextureToFile",
        "D3DXSaveSurfaceToFile", "D3DXIntersect", "D3DXComputeBounding",
        "D3DXCreatePolygon", "D3DXCreateBox", "D3DXCreateCylinder",
        "D3DXCreateSphere", "D3DXCreateTeapot", "D3DXCreateText",
    };
    static const char* const k_d3dx8_exact[] = {
        "D3DXFresnelTerm", "D3DXCreateMatrixStack", "D3DXCreateBuffer",
        "D3DXCpuOptimizations", "D3DXGetShaderVersion",
        "D3DXDisassembleShader",
    };
    trt_named_fn filtered[sizeof(k_fns) / sizeof(k_fns[0])];
    int nf = 0;
    for (size_t i = 0; i < sizeof(k_fns) / sizeof(k_fns[0]); ++i) {
      const char* name = k_fns[i].name;
      bool take = false;
      for (const char* pre : k_d3dx8_prefixes)
        if (strncmp(name, pre, strlen(pre)) == 0) take = true;
      for (const char* ex : k_d3dx8_exact)
        if (strcmp(name, ex) == 0) take = true;
      if (take) filtered[nf++] = k_fns[i];
    }
    static const trt_named_fn k_d3dx8_adapters[] = {
        {"D3DXAssembleShader", (void*)&dx8_AssembleShader},
        {"D3DXAssembleVertexShader", (void*)&dx8_AssembleShader},
        {"D3DXAssemblePixelShader", (void*)&dx8_AssembleShader},
        {"D3DXCreateSprite", (void*)&dx8_CreateSprite},
        {"D3DXCheckVersion", (void*)&dx8_check_version},
    };
    for (const char* dll : {"d3dx8_92.dll", "d3dx8_81.dll"}) {
      trt_module_register(dll, TRT_ROUTE_BUILTIN, filtered, nf);
      trt_module_register(dll, TRT_ROUTE_BUILTIN, k_d3dx8_adapters,
                          (int)(sizeof(k_d3dx8_adapters) /
                                sizeof(k_d3dx8_adapters[0])));
    }
  }
  return 0;
}

// D3DX8 registration rides the d3dx9 registrar (shared subset + adapters
// above); separate entry so callers/tests can ask for it by name. Safe to
// call alongside trt_bridge_register_d3dx9 (module tables merge).
int trt_bridge_register_d3dx8(void) { return trt_bridge_register_d3dx9(); }

}  // extern "C"
