// tiramisu/src/guest/guest_d3dx9_full.c
// Proves the full D3DX9 math port (Wine dlls/d3dx9_36/math.c): the guest
// calls the new functions through the IAT and returns a bitmask.
//   0x001 MatrixTransformation compose (scale*translate)
//   0x002 MatrixDecompose round-trip
//   0x004 QuaternionSlerp midpoint (45 deg Z)
//   0x008 Vec3TransformCoord + Vec4Transform
//   0x010 PlaneNormalize + PlaneFromPoints
//   0x020 ColorAdjustContrast + ColorAdjustSaturation
//   0x040 Float32<->16 round-trip
//   0x080 SHEvalDirection order 3, dir (0,0,1)
//   0x100 MatrixDeterminant + MatrixOrthoRH
//   0x200 IntersectTri + SphereBoundProbe
//   0x400 QuaternionRotationAxis + MatrixRotationQuaternion
//   0x800 Vec2Normalize + Vec4Normalize + Vec2TransformNormal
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

typedef float mat4[16];
typedef float vec4[4];
typedef float vec3[3];
typedef float vec2[2];
typedef float quat[4];
typedef float plane[4];
typedef float color4[4];

__attribute__((dllimport)) void GSTD D3DXMatrixTransformation(
    mat4 out, const vec3 scaling_center, const quat scaling_rotation,
    const vec3 scaling, const vec3 rotation_center, const quat rotation,
    const vec3 translation);
__attribute__((dllimport)) i32 GSTD D3DXMatrixDecompose(
    vec3 scale, quat rotation, vec3 translation, const mat4 m);
__attribute__((dllimport)) quat* GSTD D3DXQuaternionSlerp(
    quat out, const quat q1, const quat q2, float t);
__attribute__((dllimport)) vec3* GSTD D3DXVec3TransformCoord(
    vec3 out, const vec3 v, const mat4 m);
__attribute__((dllimport)) vec4* GSTD D3DXVec4Transform(
    vec4 out, const vec4 v, const mat4 m);
__attribute__((dllimport)) plane* GSTD D3DXPlaneNormalize(
    plane out, const plane p);
__attribute__((dllimport)) plane* GSTD D3DXPlaneFromPoints(
    plane out, const vec3 p1, const vec3 p2, const vec3 p3);
__attribute__((dllimport)) color4* GSTD D3DXColorAdjustContrast(
    color4 out, const color4 c, float s);
__attribute__((dllimport)) color4* GSTD D3DXColorAdjustSaturation(
    color4 out, const color4 c, float s);
__attribute__((dllimport)) u16* GSTD D3DXFloat32To16Array(
    u16* out, const float* in, u32 n);
__attribute__((dllimport)) float* GSTD D3DXFloat16To32Array(
    float* out, const u16* in, u32 n);
__attribute__((dllimport)) float* GSTD D3DXSHEvalDirection(
    float* out, u32 order, const vec3 dir);
__attribute__((dllimport)) float GSTD D3DXMatrixDeterminant(const mat4 m);
__attribute__((dllimport)) void GSTD D3DXMatrixOrthoRH(
    mat4 out, float w, float h, float zn, float zf);
__attribute__((dllimport)) i32 GSTD D3DXIntersectTri(
    const vec3 p0, const vec3 p1, const vec3 p2, const vec3 ray_pos,
    const vec3 ray_dir, float* u, float* v, float* dist);
__attribute__((dllimport)) i32 GSTD D3DXSphereBoundProbe(
    const vec3 center, float radius, const vec3 ray_pos,
    const vec3 ray_dir);
__attribute__((dllimport)) quat* GSTD D3DXQuaternionRotationAxis(
    quat out, const vec3 axis, float angle);
__attribute__((dllimport)) mat4* GSTD D3DXMatrixRotationQuaternion(
    mat4 out, const quat q);
__attribute__((dllimport)) vec2* GSTD D3DXVec2Normalize(
    vec2 out, const vec2 v);
__attribute__((dllimport)) vec4* GSTD D3DXVec4Normalize(
    vec4 out, const vec4 v);
__attribute__((dllimport)) vec2* GSTD D3DXVec2TransformNormal(
    vec2 out, const vec2 v, const mat4 m);
__attribute__((dllimport)) void GSTD D3DXMatrixRotationZ(mat4 out, float a);
__attribute__((dllimport)) void GSTD D3DXMatrixTranslation(mat4 out, float x,
                                                           float y, float z);
__attribute__((dllimport)) void GSTD D3DXMatrixScaling(mat4 out, float x,
                                                       float y, float z);

static int feq(float a, float b) {
  const float d = a - b;
  return (d < 0.0f ? -d : d) < 0.0001f;
}

u32 GSTD guest_d3dx9_full_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;
  const float pi = 3.14159265f;

  // 1. MatrixTransformation: scale(2,2,2) then translate(5,0,0)
  mat4 m;
  vec3 zero3 = {0.0f, 0.0f, 0.0f};
  quat identq = {0.0f, 0.0f, 0.0f, 1.0f};
  vec3 sc2 = {2.0f, 2.0f, 2.0f};
  vec3 tr5 = {5.0f, 0.0f, 0.0f};
  D3DXMatrixTransformation(m, zero3, identq, sc2, zero3, identq, tr5);
  if (feq(m[0], 2.0f) && feq(m[5], 2.0f) && feq(m[10], 2.0f) &&
      feq(m[12], 5.0f) && feq(m[15], 1.0f))
    bits |= 0x001u;

  // 2. MatrixDecompose round-trip of the matrix above
  vec3 dscale;
  quat drot;
  vec3 dtrans;
  if (D3DXMatrixDecompose(dscale, drot, dtrans, m) == 0 &&
      feq(dscale[0], 2.0f) && feq(dscale[1], 2.0f) &&
      feq(dtrans[0], 5.0f) && feq(dtrans[1], 0.0f) &&
      feq(drot[3], 1.0f))
    bits |= 0x002u;

  // 3. QuaternionSlerp: identity -> 90deg Z at t=0.5 -> 45deg Z
  quat q0 = {0.0f, 0.0f, 0.0f, 1.0f};
  quat q90 = {0.0f, 0.0f, 0.70710678f, 0.70710678f};
  quat qs;
  D3DXQuaternionSlerp(qs, q0, q90, 0.5f);
  if (feq(qs[2], 0.38268343f) && feq(qs[3], 0.92387953f))
    bits |= 0x004u;

  // 4. Vec3TransformCoord + Vec4Transform by a translation
  mat4 t;
  D3DXMatrixTranslation(t, 10.0f, 20.0f, 30.0f);
  vec3 v3 = {1.0f, 2.0f, 3.0f};
  vec3 o3;
  D3DXVec3TransformCoord(o3, v3, t);
  vec4 v4 = {1.0f, 2.0f, 3.0f, 1.0f};
  vec4 o4;
  D3DXVec4Transform(o4, v4, t);
  if (feq(o3[0], 11.0f) && feq(o3[1], 22.0f) && feq(o3[2], 33.0f) &&
      feq(o4[0], 11.0f) && feq(o4[3], 1.0f))
    bits |= 0x008u;

  // 5. PlaneNormalize + PlaneFromPoints
  plane p = {3.0f, 4.0f, 0.0f, 5.0f};
  plane pn;
  D3DXPlaneNormalize(pn, p);
  vec3 pp1 = {0.0f, 0.0f, 0.0f};
  vec3 pp2 = {1.0f, 0.0f, 0.0f};
  vec3 pp3 = {0.0f, 1.0f, 0.0f};
  plane pf;
  D3DXPlaneFromPoints(pf, pp1, pp2, pp3);
  if (feq(pn[0], 0.6f) && feq(pn[1], 0.8f) && feq(pn[3], 1.0f) &&
      feq(pf[2], 1.0f) && feq(pf[3], 0.0f))
    bits |= 0x010u;

  // 6. ColorAdjustContrast + ColorAdjustSaturation
  // Wine's saturation grey uses weights 0.2125/0.7154/0.0721, so red
  // desaturates to 0.2125, not the NTSC 0.299.
  color4 col = {0.75f, 0.75f, 0.75f, 1.0f};
  color4 oc;
  D3DXColorAdjustContrast(oc, col, 2.0f);
  color4 red = {1.0f, 0.0f, 0.0f, 1.0f};
  color4 og;
  D3DXColorAdjustSaturation(og, red, 0.0f);
  if (feq(oc[0], 1.0f) && feq(og[0], 0.2125f) && feq(og[1], 0.2125f) &&
      feq(og[2], 0.2125f))
    bits |= 0x020u;

  // 7. Float32<->16 round-trip
  float fin[2] = {1.0f, 0.5f};
  u16 half[2];
  float fout[2];
  D3DXFloat32To16Array(half, fin, 2);
  D3DXFloat16To32Array(fout, half, 2);
  if (half[0] == 0x3c00 && half[1] == 0x3800 && feq(fout[0], 1.0f) &&
      feq(fout[1], 0.5f))
    bits |= 0x040u;

  // 8. SHEvalDirection order 3 (9 coeffs), dir (0,0,1): Y00, Y10, Y20.
  // Order 2 only fills 4 coeffs; Y20 (index 6) needs order 3.
  float sh[9];
  vec3 dir = {0.0f, 0.0f, 1.0f};
  D3DXSHEvalDirection(sh, 3, dir);
  if (feq(sh[0], 0.28209479f) && feq(sh[2], 0.48860251f) &&
      feq(sh[6], 0.63078313f))
    bits |= 0x080u;

  // 9. MatrixDeterminant + MatrixOrthoRH
  mat4 sc;
  D3DXMatrixScaling(sc, 2.0f, 3.0f, 4.0f);
  mat4 ortho;
  D3DXMatrixOrthoRH(ortho, 2.0f, 2.0f, 0.0f, 1.0f);
  if (feq(D3DXMatrixDeterminant(sc), 24.0f) && feq(ortho[0], 1.0f) &&
      feq(ortho[10], -1.0f))
    bits |= 0x100u;

  // 10. IntersectTri + SphereBoundProbe
  vec3 t0 = {0.0f, 0.0f, 0.0f};
  vec3 t1 = {1.0f, 0.0f, 0.0f};
  vec3 t2 = {0.0f, 1.0f, 0.0f};
  vec3 rpos = {0.25f, 0.25f, -1.0f};
  vec3 rdir = {0.0f, 0.0f, 1.0f};
  float uu = 0.0f, vv = 0.0f, dd = 0.0f;
  const i32 hit = D3DXIntersectTri(t0, t1, t2, rpos, rdir, &uu, &vv, &dd);
  vec3 sphc = {0.0f, 0.0f, 0.0f};
  vec3 spos = {0.0f, 0.0f, -5.0f};
  vec3 sdir = {0.0f, 0.0f, 1.0f};
  const i32 probe = D3DXSphereBoundProbe(sphc, 1.0f, spos, sdir);
  if (hit && feq(uu, 0.25f) && feq(vv, 0.25f) && feq(dd, 1.0f) && probe)
    bits |= 0x200u;

  // 11. QuaternionRotationAxis + MatrixRotationQuaternion (90deg Z)
  quat qa;
  vec3 zaxis = {0.0f, 0.0f, 1.0f};
  D3DXQuaternionRotationAxis(qa, zaxis, pi / 2.0f);
  mat4 qr;
  D3DXMatrixRotationQuaternion(qr, qa);
  if (feq(qa[2], 0.70710678f) && feq(qr[0], 0.0f) && feq(qr[1], 1.0f) &&
      feq(qr[4], -1.0f) && feq(qr[5], 0.0f))
    bits |= 0x400u;

  // 12. Vec2Normalize + Vec4Normalize + Vec2TransformNormal
  // (Vec2Length/Vec4Dot/Vec4Length are header inlines in D3DX, not DLL
  // exports, so they are not imported here.)
  vec2 v2 = {3.0f, 4.0f};
  vec2 o2;
  D3DXVec2Normalize(o2, v2);
  vec4 va = {1.0f, 2.0f, 3.0f, 4.0f};
  vec4 o4n;
  D3DXVec4Normalize(o4n, va);
  mat4 rz;
  D3DXMatrixRotationZ(rz, pi / 2.0f);
  vec2 vx = {1.0f, 0.0f};
  vec2 ox;
  D3DXVec2TransformNormal(ox, vx, rz);
  if (feq(o2[0], 0.6f) && feq(o2[1], 0.8f) &&
      feq(o4n[0], 0.18257419f) && feq(o4n[3], 0.73029674f) &&
      feq(ox[0], 0.0f) && feq(ox[1], 1.0f))
    bits |= 0x800u;

  return bits;
}
