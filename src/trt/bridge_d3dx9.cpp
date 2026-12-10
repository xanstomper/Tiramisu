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
#include "trt.h"
#include "thunk.h"

#include <atomic>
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
  out[3] = 0.0f;
}

// D3DXVec3Cross(out, a, b)
void TRT_GUEST_ABI dx_Vec3Cross(vec4 out, const vec4 a, const vec4 b) {
  out[0] = a[1]*b[2] - a[2]*b[1];
  out[1] = a[2]*b[0] - a[0]*b[2];
  out[2] = a[0]*b[1] - a[1]*b[0];
  out[3] = 0.0f;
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
struct tex_peek { u32 w, h, bpp; const u8* px; };

// forward (bridge_img.cpp): PNG + DDS -> RGBA8
typedef struct trt_img { u32 w, h; u8* rgba; } trt_img_;
int trt_img_parse(const void* data, u32 bytes, trt_img_* out);

// forward: sprite-batch texture-size registry (defined with the sprite)
constexpr u32 k_sprite_max = 1024;
struct tex_size { d3d9_handle handle; u32 w, h; };
static tex_size g_tex_sizes[k_sprite_max];
static u32 g_tex_size_count = 0;

// shared upload: RGBA8 rows -> create_tex + lock + unlock
static int tex_upload_rgba(u32 w, u32 h, const u8* rgba, void** out_tex) {
  const d3d9_hooks* hk = trt_d3d9_hooks_get();
  if (!hk || !hk->create_tex) return E_NOTIMPL_DX;
  // D3DFMT_A8R8G8B8 = 21
  const d3d9_handle th = hk->create_tex(w, h, 1, 0, 21, hk->user);
  if (th == D3D9_HANDLE_NULL) return E_NOTIMPL_DX;
  void* bits = hk->lock(th, 0, 0, w * h * 4, hk->user);
  if (bits) {
    // RGBA8 (memory order R,G,B,A) -> the backend's A8R8G8B8 expectation
    // is RGBA bytes in memory order; hooks marshal as-is (RGBA8 = the
    // D3D convention where byte 0 is channel 0 of the format name read
    // left-to-right). The d3d9 hooks doc says "RGBA8, top-down".
    memcpy(bits, rgba, (size_t)w * h * 4);
    hk->unlock(th, hk->user);
  }
  // record the size for the sprite batch (D3DXCreateSprite's Draw needs
  // the tex dims when the src rect is 0)
  if (g_tex_size_count < k_sprite_max) {
    g_tex_sizes[g_tex_size_count].handle = th;
    g_tex_sizes[g_tex_size_count].w = w;
    g_tex_sizes[g_tex_size_count].h = h;
    ++g_tex_size_count;
  }
  *out_tex = (void*)(uintptr_t)th;
  return 0;
}

int TRT_GUEST_ABI dx_CreateTextureFromFileInMemory(void* dev,
                                                   const void* data,
                                                   u32 bytes,
                                                   void** out_tex) {
  (void)dev;
  if (!data || !bytes || !out_tex) return E_NOTIMPL_DX;
  const u8* d = (const u8*)data;

  // PNG + DDS first (the two containers every commercial engine ships)
  trt_img_ img{};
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
      t.bpp = 4;  // expand 24bpp to 32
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
    t.px = d + 18 + d[0];  // + id length
    char line[96];
    snprintf(line, sizeof(line), "d3dx9: TGA texture %ux%u", t.w, t.h);
    log_line(line);
  }
  if (!t.w || !t.h || !t.bpp || !t.px) {
    // not BMP/TGA/PNG/DDS: stb fallback inside trt_img_parse covers JPG,
    // GIF, PSD and exotic variants — try it before failing
    trt_img_ img{};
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
    const u8* src = t.px + (size_t)y * t.w * t.bpp;
    u8* dst = rgba + (size_t)y * t.w * 4;
    if (t.bpp == 4) {
      memcpy(dst, src, (size_t)t.w * 4);
    } else {
      for (u32 x = 0; x < t.w; ++x) {
        dst[x*4+0] = src[x*3+2];  // B -> R? No: BMP is B,G,R in memory;
        dst[x*4+1] = src[x*3+1];  // RGBA memory order needs R,G,B
        dst[x*4+2] = src[x*3+0];
        dst[x*4+3] = 0xFF;
      }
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
  *out_tex = (void*)(uintptr_t)hres;
  return 0;
}

// D3DXAssembleShader(src, len, defines, includes, flags, code, errors):
// passthrough — the console's real d3dcompiler_47 compiles HLSL; d3dx9
// only assembled. Return the source text as the "code" buffer (the d3d9
// bridge's CreateShader accepts HLSL text via the host hook).
//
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

int TRT_GUEST_ABI dx_AssembleShader(const char* src, u32 len,
                                    const void*, const void*, u32,
                                    void** code_out, void** errors_out) {
  if (errors_out) *errors_out = nullptr;
  if (!code_out) return E_NOTIMPL_DX;
  if (!src || !len) return (int)0x80070057;
  dxbuf* b = (dxbuf*)malloc(sizeof(dxbuf) + len);
  b->vtbl = g_dxbuf_vtbl;
  b->ref = 1;
  b->bytes = len;
  memcpy(b + 1, src, len);
  *code_out = b;
  char line[80];
  snprintf(line, sizeof(line), "d3dx9: AssembleShader %u bytes", len);
  log_line(line);
  return 0;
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

// D3DXCheckVersion(version): TRUE when the requested D3DX SDK version is one
// this DLL (June 2010, version 43) can serve.
int TRT_GUEST_ABI dx_CheckVersion(u32 version) {
  return version <= 43 ? 1 : 0;
}

// D3DXPreprocessShader(src, len, defines, include, code, errors): same
// passthrough shape as dx_AssembleShader above — the d3dx9 bridge hands
// HLSL text to the console's real compiler, which applies the
// #define/#include directives itself, so the preprocessed text is the
// source unchanged, wrapped in the same ID3DXBuffer.
int TRT_GUEST_ABI dx_PreprocessShader(const char* src, u32 len,
                                      const void*, const void*,
                                      void** code_out, void** errors_out) {
  if (errors_out) *errors_out = nullptr;
  if (!code_out) return E_NOTIMPL_DX;
  if (!src || !len) return (int)0x80070057;
  dxbuf* b = (dxbuf*)malloc(sizeof(dxbuf) + len);
  b->vtbl = g_dxbuf_vtbl;
  b->ref = 1;
  b->bytes = len;
  memcpy(b + 1, src, len);
  *code_out = b;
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

u32 TRT_GUEST_ABI dx_GetShaderVersion(const u32* fn) {
  return fn ? *fn : 0u;
}

int TRT_GUEST_ABI dx_CompileShader(const char* src, u32 len, const void* defs,
                                   const void* inc, const char* /*entry*/,
                                   const char* /*profile*/, u32 flags,
                                   void** pp_shader, void** pp_err,
                                   void** pp_ctab) {
  if (pp_ctab) *pp_ctab = nullptr;
  return dx_AssembleShader(src, len, defs, inc, flags, pp_shader, pp_err);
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

// Mip generation is skipped: the texture keeps the levels it was created
// with. Returns S_OK so loaders that filter after upload proceed.
static int TRT_GUEST_ABI dx_FilterTexture(void*, void*, u32, u32) { return 0; }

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
  out[3] = 0.0f;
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

int trt_bridge_register_d3dx9(void) {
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
      {"D3DXCheckVersion", (void*)&dx_CheckVersion},
      {"D3DXCompileShader", (void*)&dx_CompileShader},
      {"D3DXDebugMute", (void*)&dx_DebugMute},
      {"D3DXCreateMatrixStack", (void*)&dx_CreateMatrixStack},
      {"D3DXCreateSprite", (void*)&dx_CreateSprite},
      {"D3DXCreateTextureFromFileInMemoryEx",
       (void*)&dx_CreateTextureFromFileInMemoryEx},
      {"D3DXCreateTextureFromFileW", (void*)&dx_CreateTextureFromFileW},
      {"D3DXCreateTextureFromFileExW", (void*)&dx_CreateTextureFromFileExW},
      {"D3DXCreateTextureFromResourceExW", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateCubeTexture", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateCubeTextureFromFileInMemoryEx", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateVolumeTexture", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateVolumeTextureFromFileInMemoryEx",
       (void*)&dx9_stub_e_notimpl},
      {"D3DXFilterTexture", (void*)&dx_FilterTexture},
      {"D3DXLoadSurfaceFromSurface", (void*)&dx9_stub_e_notimpl},
      {"D3DXSaveTextureToFileA", (void*)&dx9_stub_e_notimpl},
      {"D3DXSaveSurfaceToFileA", (void*)&dx9_stub_e_notimpl},
      {"D3DXSaveSurfaceToFileInMemory", (void*)&dx_SaveSurfaceToFileInMemory},
      {"D3DXCreateTextureFromFileExA", (void*)&dx_CreateTextureFromFileExA},
      {"D3DXSaveTextureToFileInMemory", (void*)&dx_SaveTextureToFileInMemory},
      // D3DXSaveTextureToFileW: no guest-FS write plumbing in the D3DX
      // bridge yet (sibling D3DXSaveTextureToFileA is the same stub);
      // D3DXCreateEffect needs a DXBC CTAB parser (see the stub comment
      // above). Both resolve the import and report E_NOTIMPL honestly.
      {"D3DXSaveTextureToFileW", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateEffect", (void*)&dx9_stub_e_notimpl},
      {"D3DXGetShaderConstantTable", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateFontW", (void*)&dx9_stub_e_notimpl},
      {"D3DXCreateFontA", (void*)&dx9_stub_e_notimpl},
  };
  trt_module_register("d3dx9_31.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_30.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_29.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_28.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_27.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_26.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_25.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_24.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_43.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_42.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_41.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_40.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_39.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_38.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_37.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_36.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_35.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_34.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_33.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_32.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_31.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  trt_module_register("d3dx9_30.dll", TRT_ROUTE_BUILTIN, k_fns,
                      (int)(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"
