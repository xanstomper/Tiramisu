// tiramisu/src/trt/bridge_d3dx9_full.cpp
// D3DX9 full port (Wine dlls/d3dx9_36, Wine 12.0-rc1, commit 42c95e6).
// Generated from Wine math.c by gen_d3dx9_math.py — the formulas are
// Wine's, mechanically adapted to the bridge: D3DX types become local
// layout-identical structs, WINAPI becomes TRT_GUEST_ABI, D3DXFoo becomes
// dx_Foo, TRACE lines are dropped. Nothing here is a stub: every function
// computes the real result. See bridge_d3dx9.cpp for the already-covered
// functions (matrix constructors, Vec3Normalize/Cross/Dot/Length, sprite,
// textures) and the k_fns registration table.
#include "bridge_d3dx9.h"
#include "bridge_d3d9.h"
#include "trt.h"
#include "thunk.h"

#include <math.h>
#include <string.h>

namespace {

// Layout-identical to Wine's D3DX types (d3dx9math.h): float arrays in the
// same order, so a guest pointer to D3DXVECTOR3/D3DXMATRIX is valid here.
struct dx_vec2 { float x, y; };
struct dx_vec3 { float x, y, z; };
struct dx_vec4 { float x, y, z, w; };
struct dx_quat { float x, y, z, w; };
struct dx_plane { float a, b, c, d; };
struct dx_color { float r, g, b, a; };
struct dx_f16 { unsigned short value; };
struct dx_mat {
  union {
    struct {
      float _11, _12, _13, _14;
      float _21, _22, _23, _24;
      float _31, _32, _33, _34;
      float _41, _42, _43, _44;
    };
    float m[4][4];
  };
};
struct dx_viewport9 {
  u32 X, Y, Width, Height;
  float MinZ, MaxZ;
};

// Header-inline helpers from d3dx9math.h (not DLL exports) that Wine's
// math.c calls.
static dx_vec3* dx_vec3_subtract(dx_vec3* out, const dx_vec3* a,
                                 const dx_vec3* b) {
  out->x = a->x - b->x;
  out->y = a->y - b->y;
  out->z = a->z - b->z;
  return out;
}
static dx_vec3* dx_vec3_add(dx_vec3* out, const dx_vec3* a,
                            const dx_vec3* b) {
  out->x = a->x + b->x;
  out->y = a->y + b->y;
  out->z = a->z + b->z;
  return out;
}
static dx_vec3* dx_vec3_scale(dx_vec3* out, const dx_vec3* v, float s) {
  out->x = v->x * s;
  out->y = v->y * s;
  out->z = v->z * s;
  return out;
}
static float dx_vec3_lengthsq(const dx_vec3* v) {
  return v->x * v->x + v->y * v->y + v->z * v->z;
}
static float dx_plane_dot(const dx_plane* p, const dx_vec4* v) {
  return p->a * v->x + p->b * v->y + p->c * v->z + p->d * v->w;
}
static float dx_quat_dot(const dx_quat* a, const dx_quat* b) {
  return a->x * b->x + a->y * b->y + a->z * b->z + a->w * b->w;
}
static float dx_quat_lengthsq(const dx_quat* q) {
  return dx_quat_dot(q, q);
}
static float dx_quat_length(const dx_quat* q) {
  return sqrtf(dx_quat_dot(q, q));
}
static float dx_vec2_length(const dx_vec2* v) {
  return sqrtf(v->x * v->x + v->y * v->y);
}

// Static helpers from Wine math.c (add_diff, weightedcapintegrale).
static dx_quat add_diff(const dx_quat* q1, const dx_quat* q2,
                        const float add) {
  dx_quat temp;
  temp.x = q1->x + add * q2->x;
  temp.y = q1->y + add * q2->y;
  temp.z = q1->z + add * q2->z;
  temp.w = q1->w + add * q2->w;
  return temp;
}
static void weightedcapintegrale(float* out, u32 order, float angle) {
  float coeff[3];
  coeff[0] = cosf(angle);
  out[0] = 2.0f * 3.14159265358979323846f * (1.0f - coeff[0]);
  out[1] = 3.14159265358979323846f * sinf(angle) * sinf(angle);
  if (order <= 2) return;
  out[2] = coeff[0] * out[1];
  if (order == 3) return;
  coeff[1] = coeff[0] * coeff[0];
  coeff[2] = coeff[1] * coeff[1];
  out[3] = 3.14159265358979323846f * (-1.25f * coeff[2] + 1.5f * coeff[1] - 0.25f);
  if (order == 4) return;
  out[4] = -0.25f * 3.14159265358979323846f * coeff[0] * (7.0f * coeff[2] - 10.0f * coeff[1] + 3.0f);
  if (order == 5) return;
  out[5] = 3.14159265358979323846f * (-2.625f * coeff[2] * coeff[1] + 4.375f * coeff[2] - 1.875f * coeff[1] + 0.125f);
}

// Half-float conversion (Wine dlls/d3dx9_36/d3dx_helpers.c, verbatim).
static unsigned short float_32_to_16(const float in) {
  int exp = 0, origexp;
  float tmp = fabsf(in);
  int sign = (copysignf(1, in) < 0);
  unsigned int mantissa;
  unsigned short ret;
  if (isinf(in)) return (sign ? 0xffff : 0x7fff);
  if (isnan(in)) return (sign ? 0xffff : 0x7fff);
  if (in == 0.0f) return (sign ? 0x8000 : 0x0000);
  if (tmp < (float)(1u << 10)) {
    do { tmp *= 2.0f; exp--; } while (tmp < (float)(1u << 10));
  } else if (tmp >= (float)(1u << 11)) {
    do { tmp /= 2.0f; exp++; } while (tmp >= (float)(1u << 11));
  }
  exp += 10;
  exp += 15;
  origexp = exp;
  mantissa = (unsigned int)tmp;
  if ((tmp - mantissa == 0.5f && mantissa % 2 == 1) ||
      (tmp - mantissa > 0.5f)) {
    mantissa++;
  }
  if (mantissa == 2048) { mantissa = 1024; exp++; }
  if (exp > 31) {
    ret = 0x7fff;
  } else if (exp <= 0) {
    unsigned int rounding = 0;
    if (exp < -11) return (sign ? 0x8000 : 0x0000);
    exp = origexp;
    mantissa = (unsigned int)(tmp * (1u << 13));
    mantissa >>= 1 - exp;
    mantissa -= ~(mantissa >> 13) & 1;
    mantissa >>= 12;
    rounding = mantissa & 1;
    mantissa >>= 1;
    ret = mantissa + rounding;
  } else {
    ret = (exp << 10) | (mantissa & 0x3ff);
  }
  ret |= ((sign ? 1 : 0) << 15);
  return ret;
}
static float float_16_to_32(const unsigned short in) {
  const unsigned short s = (in & 0x8000);
  const unsigned short e = (in & 0x7C00) >> 10;
  const unsigned short m = in & 0x3FF;
  const float sgn = (s ? -1.0f : 1.0f);
  if (e == 0) {
    if (m == 0) return sgn * 0.0f;
    else return sgn * powf(2, -14.0f) * (m / 1024.0f);
  } else {
    return sgn * powf(2, e - 15.0f) * (1.0f + (m / 1024.0f));
  }
}

}  // namespace

extern "C" {

void TRT_GUEST_ABI dx_MatrixIdentity(dx_mat* out);
void TRT_GUEST_ABI dx_MatrixInverse(dx_mat* out, float* det, const dx_mat* m);
void TRT_GUEST_ABI dx_MatrixMultiply(dx_mat* out, const dx_mat* a, const dx_mat* b);
void TRT_GUEST_ABI dx_MatrixScale(dx_mat* out, float sx, float sy, float sz);
void TRT_GUEST_ABI dx_MatrixTranslate(dx_mat* out, float x, float y, float z);
void TRT_GUEST_ABI dx_PlaneNormalize(dx_plane* out, const dx_plane* p);
void TRT_GUEST_ABI dx_PlaneTransform(dx_plane* out, const dx_plane* p, const dx_mat* m);
void TRT_GUEST_ABI dx_QuatRotationMatrix(dx_quat* out, const dx_mat* m);
void TRT_GUEST_ABI dx_QuatSlerp(dx_quat* out, const dx_quat* a, const dx_quat* b, float t);
void TRT_GUEST_ABI dx_Vec2TransformCoord(dx_vec2* out, const dx_vec2* v, const dx_mat* m);
float TRT_GUEST_ABI dx_Vec3Dot(const dx_vec3* a, const dx_vec3* b);
float TRT_GUEST_ABI dx_Vec3Length(const dx_vec3* v);
void TRT_GUEST_ABI dx_Vec3Normalize(dx_vec3* out, const dx_vec3* v);
void TRT_GUEST_ABI dx_Vec3TransformCoord(dx_vec3* out, const dx_vec3* v, const dx_mat* m);
void TRT_GUEST_ABI dx_Vec3TransformNormal(dx_vec3* out, const dx_vec3* v, const dx_mat* m);
void TRT_GUEST_ABI dx_Vec4Transform(dx_vec4* out, const dx_vec4* v, const dx_mat* m);

dx_color* TRT_GUEST_ABI dx_ColorAdjustContrast(dx_color *pout, const dx_color *pc, float s);
dx_color* TRT_GUEST_ABI dx_ColorAdjustSaturation(dx_color *pout, const dx_color *pc, float s);
dx_mat * TRT_GUEST_ABI dx_MatrixAffineTransformation2D(dx_mat *out, float scaling,
        const dx_vec2 *rotationcenter, float rotation, const dx_vec2 *translation);
int TRT_GUEST_ABI dx_MatrixDecompose(dx_vec3 *poutscale, dx_quat *poutrotation, dx_vec3 *pouttranslation, const dx_mat *pm);
float TRT_GUEST_ABI dx_MatrixDeterminant(const dx_mat *pm);
dx_mat* TRT_GUEST_ABI dx_MatrixMultiplyTranspose(dx_mat *pout, const dx_mat *pm1, const dx_mat *pm2);
dx_mat* TRT_GUEST_ABI dx_MatrixOrthoRH(dx_mat *pout, float w, float h, float zn, float zf);
dx_mat* TRT_GUEST_ABI dx_MatrixPerspectiveLH(dx_mat *pout, float w, float h, float zn, float zf);
dx_mat* TRT_GUEST_ABI dx_MatrixPerspectiveOffCenterLH(dx_mat *pout, float l, float r, float b, float t, float zn, float zf);
dx_mat* TRT_GUEST_ABI dx_MatrixReflect(dx_mat *pout, const dx_plane *pplane);
dx_mat* TRT_GUEST_ABI dx_MatrixRotationQuaternion(dx_mat *pout, const dx_quat *pq);
dx_mat * TRT_GUEST_ABI dx_MatrixRotationYawPitchRoll(dx_mat *out, float yaw, float pitch, float roll);
dx_mat* TRT_GUEST_ABI dx_MatrixShadow(dx_mat *pout, const dx_vec4 *plight, const dx_plane *pplane);
dx_mat * TRT_GUEST_ABI dx_MatrixTransformation(dx_mat *out, const dx_vec3 *scaling_center,
        const dx_quat *scaling_rotation, const dx_vec3 *scaling,
        const dx_vec3 *rotation_center, const dx_quat *rotation,
        const dx_vec3 *translation);
dx_plane* TRT_GUEST_ABI dx_PlaneFromPointNormal(dx_plane *pout, const dx_vec3 *pvpoint, const dx_vec3 *pvnormal);
dx_vec3* TRT_GUEST_ABI dx_PlaneIntersectLine(dx_vec3 *pout, const dx_plane *pp, const dx_vec3 *pv1, const dx_vec3 *pv2);
dx_plane* TRT_GUEST_ABI dx_PlaneTransformArray(dx_plane* out, u32 outstride, const dx_plane* in, u32 instride, const dx_mat* matrix, u32 elements);
dx_quat* TRT_GUEST_ABI dx_QuaternionBaryCentric(dx_quat *pout, const dx_quat *pq1, const dx_quat *pq2, const dx_quat *pq3, float f, float g);
dx_quat * TRT_GUEST_ABI dx_QuaternionExp(dx_quat *out, const dx_quat *q);
dx_quat* TRT_GUEST_ABI dx_QuaternionInverse(dx_quat *pout, const dx_quat *pq);
dx_quat * TRT_GUEST_ABI dx_QuaternionLn(dx_quat *out, const dx_quat *q);
dx_quat* TRT_GUEST_ABI dx_QuaternionMultiply(dx_quat *pout, const dx_quat *pq1, const dx_quat *pq2);
dx_quat * TRT_GUEST_ABI dx_QuaternionNormalize(dx_quat *out, const dx_quat *q);
dx_quat * TRT_GUEST_ABI dx_QuaternionRotationAxis(dx_quat *out, const dx_vec3 *v, float angle);
dx_quat * TRT_GUEST_ABI dx_QuaternionRotationYawPitchRoll(dx_quat *out, float yaw, float pitch, float roll);
dx_quat* TRT_GUEST_ABI dx_QuaternionSquad(dx_quat *pout, const dx_quat *pq1, const dx_quat *pq2, const dx_quat *pq3, const dx_quat *pq4, float t);
void TRT_GUEST_ABI dx_QuaternionSquadSetup(dx_quat *paout, dx_quat *pbout, dx_quat *pcout, const dx_quat *pq0, const dx_quat *pq1, const dx_quat *pq2, const dx_quat *pq3);
void TRT_GUEST_ABI dx_QuaternionToAxisAngle(const dx_quat *pq, dx_vec3 *paxis, float *pangle);
dx_vec2* TRT_GUEST_ABI dx_Vec2BaryCentric(dx_vec2 *pout, const dx_vec2 *pv1, const dx_vec2 *pv2, const dx_vec2 *pv3, float f, float g);
dx_vec2* TRT_GUEST_ABI dx_Vec2CatmullRom(dx_vec2 *pout, const dx_vec2 *pv0, const dx_vec2 *pv1, const dx_vec2 *pv2, const dx_vec2 *pv3, float s);
dx_vec2* TRT_GUEST_ABI dx_Vec2Hermite(dx_vec2 *pout, const dx_vec2 *pv1, const dx_vec2 *pt1, const dx_vec2 *pv2, const dx_vec2 *pt2, float s);
dx_vec2* TRT_GUEST_ABI dx_Vec2Normalize(dx_vec2 *pout, const dx_vec2 *pv);
dx_vec4* TRT_GUEST_ABI dx_Vec2Transform(dx_vec4 *pout, const dx_vec2 *pv, const dx_mat *pm);
dx_vec4* TRT_GUEST_ABI dx_Vec2TransformArray(dx_vec4* out, u32 outstride, const dx_vec2* in, u32 instride, const dx_mat* matrix, u32 elements);
dx_vec2* TRT_GUEST_ABI dx_Vec2TransformCoordArray(dx_vec2* out, u32 outstride, const dx_vec2* in, u32 instride, const dx_mat* matrix, u32 elements);
dx_vec2* TRT_GUEST_ABI dx_Vec2TransformNormal(dx_vec2 *pout, const dx_vec2 *pv, const dx_mat *pm);
dx_vec2* TRT_GUEST_ABI dx_Vec2TransformNormalArray(dx_vec2* out, u32 outstride, const dx_vec2 *in, u32 instride, const dx_mat *matrix, u32 elements);
dx_vec3* TRT_GUEST_ABI dx_Vec3BaryCentric(dx_vec3 *pout, const dx_vec3 *pv1, const dx_vec3 *pv2, const dx_vec3 *pv3, float f, float g);
dx_vec3* TRT_GUEST_ABI dx_Vec3CatmullRom( dx_vec3 *pout, const dx_vec3 *pv0, const dx_vec3 *pv1, const dx_vec3 *pv2, const dx_vec3 *pv3, float s);
dx_vec3* TRT_GUEST_ABI dx_Vec3Hermite(dx_vec3 *pout, const dx_vec3 *pv1, const dx_vec3 *pt1, const dx_vec3 *pv2, const dx_vec3 *pt2, float s);
dx_vec3* TRT_GUEST_ABI dx_Vec3Project(dx_vec3 *pout, const dx_vec3 *pv, const dx_viewport9 *pviewport, const dx_mat *pprojection, const dx_mat *pview, const dx_mat *pworld);
dx_vec3* TRT_GUEST_ABI dx_Vec3ProjectArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_viewport9* viewport, const dx_mat* projection, const dx_mat* view, const dx_mat* world, u32 elements);
dx_vec4* TRT_GUEST_ABI dx_Vec3Transform(dx_vec4 *pout, const dx_vec3 *pv, const dx_mat *pm);
dx_vec4* TRT_GUEST_ABI dx_Vec3TransformArray(dx_vec4* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_mat* matrix, u32 elements);
dx_vec3* TRT_GUEST_ABI dx_Vec3TransformCoordArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_mat* matrix, u32 elements);
dx_vec3* TRT_GUEST_ABI dx_Vec3TransformNormalArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_mat* matrix, u32 elements);
dx_vec3 * TRT_GUEST_ABI dx_Vec3Unproject(dx_vec3 *out, const dx_vec3 *v,
        const dx_viewport9 *viewport, const dx_mat *projection, const dx_mat *view,
        const dx_mat *world);
dx_vec3* TRT_GUEST_ABI dx_Vec3UnprojectArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_viewport9* viewport, const dx_mat* projection, const dx_mat* view, const dx_mat* world, u32 elements);
dx_vec4* TRT_GUEST_ABI dx_Vec4BaryCentric(dx_vec4 *pout, const dx_vec4 *pv1, const dx_vec4 *pv2, const dx_vec4 *pv3, float f, float g);
dx_vec4* TRT_GUEST_ABI dx_Vec4CatmullRom(dx_vec4 *pout, const dx_vec4 *pv0, const dx_vec4 *pv1, const dx_vec4 *pv2, const dx_vec4 *pv3, float s);
dx_vec4* TRT_GUEST_ABI dx_Vec4Cross(dx_vec4 *pout, const dx_vec4 *pv1, const dx_vec4 *pv2, const dx_vec4 *pv3);
dx_vec4* TRT_GUEST_ABI dx_Vec4Hermite(dx_vec4 *pout, const dx_vec4 *pv1, const dx_vec4 *pt1, const dx_vec4 *pv2, const dx_vec4 *pt2, float s);
dx_vec4* TRT_GUEST_ABI dx_Vec4TransformArray(dx_vec4* out, u32 outstride, const dx_vec4* in, u32 instride, const dx_mat* matrix, u32 elements);
dx_f16 *TRT_GUEST_ABI dx_Float32To16Array(dx_f16 *pout, const float *pin, u32 n);
float *TRT_GUEST_ABI dx_Float16To32Array(float *pout, const dx_f16 *pin, u32 n);
float TRT_GUEST_ABI dx_FresnelTerm(float costheta, float refractionindex);
float* TRT_GUEST_ABI dx_SHAdd(float *out, u32 order, const float *a, const float *b);
float TRT_GUEST_ABI dx_SHDot(u32 order, const float *a, const float *b);
int TRT_GUEST_ABI dx_SHEvalConeLight(u32 order, const dx_vec3 *dir, float radius,
    float Rintensity, float Gintensity, float Bintensity, float *rout, float *gout, float *bout);
float* TRT_GUEST_ABI dx_SHEvalDirection(float *out, u32 order, const dx_vec3 *dir);
int TRT_GUEST_ABI dx_SHEvalDirectionalLight(u32 order, const dx_vec3 *dir, float Rintensity, float Gintensity, float Bintensity, float *Rout, float *Gout, float *Bout);
int TRT_GUEST_ABI dx_SHEvalHemisphereLight(u32 order, const dx_vec3 *dir, dx_color top, dx_color bottom,
    float *rout, float *gout, float *bout);
int TRT_GUEST_ABI dx_SHEvalSphericalLight(u32 order, const dx_vec3 *dir, float radius,
    float Rintensity, float Gintensity, float Bintensity, float *rout, float *gout, float *bout);
float * TRT_GUEST_ABI dx_SHMultiply2(float *out, const float *a, const float *b);
float * TRT_GUEST_ABI dx_SHMultiply3(float *out, const float *a, const float *b);
float * TRT_GUEST_ABI dx_SHMultiply4(float *out, const float *a, const float *b);
float* TRT_GUEST_ABI dx_SHRotate(float *out, u32 order, const dx_mat *matrix, const float *in);
float * TRT_GUEST_ABI dx_SHRotateZ(float *out, u32 order, float angle, const float *in);
float* TRT_GUEST_ABI dx_SHScale(float *out, u32 order, const float *a, const float scale);
int TRT_GUEST_ABI dx_IntersectTri(const dx_vec3 *p0, const dx_vec3 *p1, const dx_vec3 *p2,
        const dx_vec3 *praypos, const dx_vec3 *praydir, float *pu, float *pv, float *pdist);
int TRT_GUEST_ABI dx_SphereBoundProbe(const dx_vec3 *center, float radius,
        const dx_vec3 *ray_position, const dx_vec3 *ray_direction);
int TRT_GUEST_ABI dx_BoxBoundProbe(const dx_vec3 *pmin, const dx_vec3 *pmax,
        const dx_vec3 *prayposition, const dx_vec3 *praydirection);
int TRT_GUEST_ABI dx_ComputeBoundingBox(const dx_vec3 *pfirstposition,
        u32 numvertices, u32 dwstride, dx_vec3 *pmin, dx_vec3 *pmax);
int TRT_GUEST_ABI dx_ComputeBoundingSphere(const dx_vec3 *pfirstposition,
        u32 numvertices, u32 dwstride, dx_vec3 *pcenter, float *pradius);


// ---- static helper (Wine dlls/d3dx9_36/math.c) ----

static void dx_sh_rotate_x(float *out, u32 order, float a, float *in)
{
    out[0] = in[0];

    out[1] = a * in[2];
    out[2] = -a * in[1];
    out[3] = in[3];

    out[4] = a * in[7];
    out[5] = -in[5];
    out[6] = -0.5f * in[6] - 0.8660253882f * in[8];
    out[7] = -a * in[4];
    out[8] = -0.8660253882f * in[6] + 0.5f * in[8];
    out[9] = -a * 0.7905694842f * in[12] + a * 0.6123724580f * in[14];

    out[10] = -in[10];
    out[11] = -a * 0.6123724580f * in[12] - a * 0.7905694842f * in[14];
    out[12] = a * 0.7905694842f * in[9] + a * 0.6123724580f * in[11];
    out[13] = -0.25f * in[13] - 0.9682458639f * in[15];
    out[14] = -a * 0.6123724580f * in[9] + a * 0.7905694842f * in[11];
    out[15] = -0.9682458639f * in[13] + 0.25f * in[15];
    if (order == 4)
        return;

    out[16] = -a * 0.9354143739f * in[21] + a * 0.3535533845f * in[23];
    out[17] = -0.75f * in[17] + 0.6614378095f * in[19];
    out[18] = -a * 0.3535533845f * in[21] - a * 0.9354143739f * in[23];
    out[19] = 0.6614378095f * in[17] + 0.75f * in[19];
    out[20] = 0.375f * in[20] + 0.5590170026f * in[22] + 0.7395099998f * in[24];
    out[21] = a * 0.9354143739f * in[16] + a * 0.3535533845f * in[18];
    out[22] = 0.5590170026f * in[20] + 0.5f * in[22] - 0.6614378691f * in[24];
    out[23] = -a * 0.3535533845f * in[16] + a * 0.9354143739f * in[18];
    out[24] = 0.7395099998f * in[20] - 0.6614378691f * in[22] + 0.125f * in[24];
    if (order == 5)
        return;

    out[25] = a * 0.7015607357f * in[30] - a * 0.6846531630f * in[32] + a * 0.1976423711f * in[34];
    out[26] = -0.5f * in[26] + 0.8660253882f * in[28];
    out[27] = a * 0.5229125023f * in[30] + a * 0.3061861992f * in[32] - a * 0.7954951525f * in[34];
    out[28] = 0.8660253882f * in[26] + 0.5f * in[28];
    out[29] = a * 0.4841229022f * in[30] + a * 0.6614378691f * in[32] + a * 0.5728219748f * in[34];
    out[30] = -a * 0.7015607357f * in[25] - a * 0.5229125023f * in[27] - a * 0.4841229022f * in[29];
    out[31] = 0.125f * in[31] + 0.4050463140f * in[33] + 0.9057110548f * in[35];
    out[32] = a * 0.6846531630f * in[25] - a * 0.3061861992f * in[27] - a * 0.6614378691f * in[29];
    out[33] = 0.4050463140f * in[31] + 0.8125f * in[33] - 0.4192627370f * in[35];
    out[34] = -a * 0.1976423711f * in[25] + a * 0.7954951525f * in[27] - a * 0.5728219748f * in[29];
    out[35] = 0.9057110548f * in[31] - 0.4192627370f * in[33] + 0.0624999329f * in[35];
}


// ---- static helper (Wine dlls/d3dx9_36/math.c) ----

static dx_mat* TRT_GUEST_ABI dx_mat_inverse_checked(dx_mat *pout, float *pdeterminant, const dx_mat *pm)
{
    float det, t[3], v[16];
    u32 i, j;


    t[0] = pm->m[2][2] * pm->m[3][3] - pm->m[2][3] * pm->m[3][2];
    t[1] = pm->m[1][2] * pm->m[3][3] - pm->m[1][3] * pm->m[3][2];
    t[2] = pm->m[1][2] * pm->m[2][3] - pm->m[1][3] * pm->m[2][2];
    v[0] = pm->m[1][1] * t[0] - pm->m[2][1] * t[1] + pm->m[3][1] * t[2];
    v[4] = -pm->m[1][0] * t[0] + pm->m[2][0] * t[1] - pm->m[3][0] * t[2];

    t[0] = pm->m[1][0] * pm->m[2][1] - pm->m[2][0] * pm->m[1][1];
    t[1] = pm->m[1][0] * pm->m[3][1] - pm->m[3][0] * pm->m[1][1];
    t[2] = pm->m[2][0] * pm->m[3][1] - pm->m[3][0] * pm->m[2][1];
    v[8] = pm->m[3][3] * t[0] - pm->m[2][3] * t[1] + pm->m[1][3] * t[2];
    v[12] = -pm->m[3][2] * t[0] + pm->m[2][2] * t[1] - pm->m[1][2] * t[2];

    det = pm->m[0][0] * v[0] + pm->m[0][1] * v[4] +
        pm->m[0][2] * v[8] + pm->m[0][3] * v[12];
    if (det == 0.0f)
        return NULL;
    if (pdeterminant)
        *pdeterminant = det;

    t[0] = pm->m[2][2] * pm->m[3][3] - pm->m[2][3] * pm->m[3][2];
    t[1] = pm->m[0][2] * pm->m[3][3] - pm->m[0][3] * pm->m[3][2];
    t[2] = pm->m[0][2] * pm->m[2][3] - pm->m[0][3] * pm->m[2][2];
    v[1] = -pm->m[0][1] * t[0] + pm->m[2][1] * t[1] - pm->m[3][1] * t[2];
    v[5] = pm->m[0][0] * t[0] - pm->m[2][0] * t[1] + pm->m[3][0] * t[2];

    t[0] = pm->m[0][0] * pm->m[2][1] - pm->m[2][0] * pm->m[0][1];
    t[1] = pm->m[3][0] * pm->m[0][1] - pm->m[0][0] * pm->m[3][1];
    t[2] = pm->m[2][0] * pm->m[3][1] - pm->m[3][0] * pm->m[2][1];
    v[9] = -pm->m[3][3] * t[0] - pm->m[2][3] * t[1]- pm->m[0][3] * t[2];
    v[13] = pm->m[3][2] * t[0] + pm->m[2][2] * t[1] + pm->m[0][2] * t[2];

    t[0] = pm->m[1][2] * pm->m[3][3] - pm->m[1][3] * pm->m[3][2];
    t[1] = pm->m[0][2] * pm->m[3][3] - pm->m[0][3] * pm->m[3][2];
    t[2] = pm->m[0][2] * pm->m[1][3] - pm->m[0][3] * pm->m[1][2];
    v[2] = pm->m[0][1] * t[0] - pm->m[1][1] * t[1] + pm->m[3][1] * t[2];
    v[6] = -pm->m[0][0] * t[0] + pm->m[1][0] * t[1] - pm->m[3][0] * t[2];

    t[0] = pm->m[0][0] * pm->m[1][1] - pm->m[1][0] * pm->m[0][1];
    t[1] = pm->m[3][0] * pm->m[0][1] - pm->m[0][0] * pm->m[3][1];
    t[2] = pm->m[1][0] * pm->m[3][1] - pm->m[3][0] * pm->m[1][1];
    v[10] = pm->m[3][3] * t[0] + pm->m[1][3] * t[1] + pm->m[0][3] * t[2];
    v[14] = -pm->m[3][2] * t[0] - pm->m[1][2] * t[1] - pm->m[0][2] * t[2];

    t[0] = pm->m[1][2] * pm->m[2][3] - pm->m[1][3] * pm->m[2][2];
    t[1] = pm->m[0][2] * pm->m[2][3] - pm->m[0][3] * pm->m[2][2];
    t[2] = pm->m[0][2] * pm->m[1][3] - pm->m[0][3] * pm->m[1][2];
    v[3] = -pm->m[0][1] * t[0] + pm->m[1][1] * t[1] - pm->m[2][1] * t[2];
    v[7] = pm->m[0][0] * t[0] - pm->m[1][0] * t[1] + pm->m[2][0] * t[2];

    v[11] = -pm->m[0][0] * (pm->m[1][1] * pm->m[2][3] - pm->m[1][3] * pm->m[2][1]) +
        pm->m[1][0] * (pm->m[0][1] * pm->m[2][3] - pm->m[0][3] * pm->m[2][1]) -
        pm->m[2][0] * (pm->m[0][1] * pm->m[1][3] - pm->m[0][3] * pm->m[1][1]);

    v[15] = pm->m[0][0] * (pm->m[1][1] * pm->m[2][2] - pm->m[1][2] * pm->m[2][1]) -
        pm->m[1][0] * (pm->m[0][1] * pm->m[2][2] - pm->m[0][2] * pm->m[2][1]) +
        pm->m[2][0] * (pm->m[0][1] * pm->m[1][2] - pm->m[0][2] * pm->m[1][1]);

    det = 1.0f / det;

    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            pout->m[i][j] = v[4 * i + j] * det;

    return pout;
}


// ---- D3DXColorAdjustContrast (Wine dlls/d3dx9_36/math.c) ----

dx_color* TRT_GUEST_ABI dx_ColorAdjustContrast(dx_color *pout, const dx_color *pc, float s)
{

    pout->r = 0.5f + s * (pc->r - 0.5f);
    pout->g = 0.5f + s * (pc->g - 0.5f);
    pout->b = 0.5f + s * (pc->b - 0.5f);
    pout->a = pc->a;
    return pout;
}


// ---- D3DXColorAdjustSaturation (Wine dlls/d3dx9_36/math.c) ----

dx_color* TRT_GUEST_ABI dx_ColorAdjustSaturation(dx_color *pout, const dx_color *pc, float s)
{
    float grey;


    grey = pc->r * 0.2125f + pc->g * 0.7154f + pc->b * 0.0721f;
    pout->r = grey + s * (pc->r - grey);
    pout->g = grey + s * (pc->g - grey);
    pout->b = grey + s * (pc->b - grey);
    pout->a = pc->a;
    return pout;
}


// ---- D3DXMatrixAffineTransformation2D (Wine dlls/d3dx9_36/math.c) ----

dx_mat * TRT_GUEST_ABI dx_MatrixAffineTransformation2D(dx_mat *out, float scaling,
        const dx_vec2 *rotationcenter, float rotation, const dx_vec2 *translation)
{
    float tmp1, tmp2, s;


    s = sinf(rotation / 2.0f);
    tmp1 = 1.0f - 2.0f * s * s;
    tmp2 = 2.0f * s * cosf(rotation / 2.0f);

    dx_MatrixIdentity(out);
    out->m[0][0] = scaling * tmp1;
    out->m[0][1] = scaling * tmp2;
    out->m[1][0] = -scaling * tmp2;
    out->m[1][1] = scaling * tmp1;

    if (rotationcenter)
    {
        float x, y;

        x = rotationcenter->x;
        y = rotationcenter->y;

        out->m[3][0] = y * tmp2 - x * tmp1 + x;
        out->m[3][1] = -x * tmp2 - y * tmp1 + y;
    }

    if (translation)
    {
        out->m[3][0] += translation->x;
        out->m[3][1] += translation->y;
    }

    return out;
}


// ---- D3DXMatrixDecompose (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_MatrixDecompose(dx_vec3 *poutscale, dx_quat *poutrotation, dx_vec3 *pouttranslation, const dx_mat *pm)
{
    dx_mat normalized;
    dx_vec3 vec;


    /*Compute the scaling part.*/
    vec.x = pm->m[0][0];
    vec.y = pm->m[0][1];
    vec.z = pm->m[0][2];
    poutscale->x = dx_Vec3Length(&vec);

    vec.x = pm->m[1][0];
    vec.y = pm->m[1][1];
    vec.z = pm->m[1][2];
    poutscale->y = dx_Vec3Length(&vec);

    vec.x = pm->m[2][0];
    vec.y = pm->m[2][1];
    vec.z = pm->m[2][2];
    poutscale->z = dx_Vec3Length(&vec);

    /*Compute the translation part.*/
    pouttranslation->x = pm->m[3][0];
    pouttranslation->y = pm->m[3][1];
    pouttranslation->z = pm->m[3][2];

    /*Let's calculate the rotation now*/
    if ( (poutscale->x == 0.0f) || (poutscale->y == 0.0f) || (poutscale->z == 0.0f) ) return (int)0x8876086cu;

    normalized.m[0][0] = pm->m[0][0]/poutscale->x;
    normalized.m[0][1] = pm->m[0][1]/poutscale->x;
    normalized.m[0][2] = pm->m[0][2]/poutscale->x;
    normalized.m[1][0] = pm->m[1][0]/poutscale->y;
    normalized.m[1][1] = pm->m[1][1]/poutscale->y;
    normalized.m[1][2] = pm->m[1][2]/poutscale->y;
    normalized.m[2][0] = pm->m[2][0]/poutscale->z;
    normalized.m[2][1] = pm->m[2][1]/poutscale->z;
    normalized.m[2][2] = pm->m[2][2]/poutscale->z;

    dx_QuatRotationMatrix(poutrotation,&normalized);
    return 0;
}


// ---- D3DXMatrixDeterminant (Wine dlls/d3dx9_36/math.c) ----

float TRT_GUEST_ABI dx_MatrixDeterminant(const dx_mat *pm)
{
    float t[3], v[4];


    t[0] = pm->m[2][2] * pm->m[3][3] - pm->m[2][3] * pm->m[3][2];
    t[1] = pm->m[1][2] * pm->m[3][3] - pm->m[1][3] * pm->m[3][2];
    t[2] = pm->m[1][2] * pm->m[2][3] - pm->m[1][3] * pm->m[2][2];
    v[0] = pm->m[1][1] * t[0] - pm->m[2][1] * t[1] + pm->m[3][1] * t[2];
    v[1] = -pm->m[1][0] * t[0] + pm->m[2][0] * t[1] - pm->m[3][0] * t[2];

    t[0] = pm->m[1][0] * pm->m[2][1] - pm->m[2][0] * pm->m[1][1];
    t[1] = pm->m[1][0] * pm->m[3][1] - pm->m[3][0] * pm->m[1][1];
    t[2] = pm->m[2][0] * pm->m[3][1] - pm->m[3][0] * pm->m[2][1];
    v[2] = pm->m[3][3] * t[0] - pm->m[2][3] * t[1] + pm->m[1][3] * t[2];
    v[3] = -pm->m[3][2] * t[0] + pm->m[2][2] * t[1] - pm->m[1][2] * t[2];

    return pm->m[0][0] * v[0] + pm->m[0][1] * v[1] +
        pm->m[0][2] * v[2] + pm->m[0][3] * v[3];
}


// ---- D3DXMatrixMultiplyTranspose (Wine dlls/d3dx9_36/math.c) ----

dx_mat* TRT_GUEST_ABI dx_MatrixMultiplyTranspose(dx_mat *pout, const dx_mat *pm1, const dx_mat *pm2)
{
    dx_mat temp;
    int i, j;


    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            temp.m[j][i] = pm1->m[i][0] * pm2->m[0][j] + pm1->m[i][1] * pm2->m[1][j] + pm1->m[i][2] * pm2->m[2][j] + pm1->m[i][3] * pm2->m[3][j];

    *pout = temp;
    return pout;
}


// ---- D3DXMatrixOrthoRH (Wine dlls/d3dx9_36/math.c) ----

dx_mat* TRT_GUEST_ABI dx_MatrixOrthoRH(dx_mat *pout, float w, float h, float zn, float zf)
{

    dx_MatrixIdentity(pout);
    pout->m[0][0] = 2.0f / w;
    pout->m[1][1] = 2.0f / h;
    pout->m[2][2] = 1.0f / (zn - zf);
    pout->m[3][2] = zn / (zn - zf);
    return pout;
}


// ---- D3DXMatrixPerspectiveLH (Wine dlls/d3dx9_36/math.c) ----

dx_mat* TRT_GUEST_ABI dx_MatrixPerspectiveLH(dx_mat *pout, float w, float h, float zn, float zf)
{

    dx_MatrixIdentity(pout);
    pout->m[0][0] = 2.0f * zn / w;
    pout->m[1][1] = 2.0f * zn / h;
    pout->m[2][2] = zf / (zf - zn);
    pout->m[3][2] = (zn * zf) / (zn - zf);
    pout->m[2][3] = 1.0f;
    pout->m[3][3] = 0.0f;
    return pout;
}


// ---- D3DXMatrixPerspectiveOffCenterLH (Wine dlls/d3dx9_36/math.c) ----

dx_mat* TRT_GUEST_ABI dx_MatrixPerspectiveOffCenterLH(dx_mat *pout, float l, float r, float b, float t, float zn, float zf)
{

    dx_MatrixIdentity(pout);
    pout->m[0][0] = 2.0f * zn / (r - l);
    pout->m[1][1] = -2.0f * zn / (b - t);
    pout->m[2][0] = -1.0f - 2.0f * l / (r - l);
    pout->m[2][1] = 1.0f + 2.0f * t / (b - t);
    pout->m[2][2] = - zf / (zn - zf);
    pout->m[3][2] = (zn * zf) / (zn -zf);
    pout->m[2][3] = 1.0f;
    pout->m[3][3] = 0.0f;
    return pout;
}


// ---- D3DXMatrixReflect (Wine dlls/d3dx9_36/math.c) ----

dx_mat* TRT_GUEST_ABI dx_MatrixReflect(dx_mat *pout, const dx_plane *pplane)
{
    dx_plane Nplane;


    dx_PlaneNormalize(&Nplane, pplane);
    dx_MatrixIdentity(pout);
    pout->m[0][0] = 1.0f - 2.0f * Nplane.a * Nplane.a;
    pout->m[0][1] = -2.0f * Nplane.a * Nplane.b;
    pout->m[0][2] = -2.0f * Nplane.a * Nplane.c;
    pout->m[1][0] = -2.0f * Nplane.a * Nplane.b;
    pout->m[1][1] = 1.0f - 2.0f * Nplane.b * Nplane.b;
    pout->m[1][2] = -2.0f * Nplane.b * Nplane.c;
    pout->m[2][0] = -2.0f * Nplane.c * Nplane.a;
    pout->m[2][1] = -2.0f * Nplane.c * Nplane.b;
    pout->m[2][2] = 1.0f - 2.0f * Nplane.c * Nplane.c;
    pout->m[3][0] = -2.0f * Nplane.d * Nplane.a;
    pout->m[3][1] = -2.0f * Nplane.d * Nplane.b;
    pout->m[3][2] = -2.0f * Nplane.d * Nplane.c;
    return pout;
}


// ---- D3DXMatrixRotationQuaternion (Wine dlls/d3dx9_36/math.c) ----

dx_mat* TRT_GUEST_ABI dx_MatrixRotationQuaternion(dx_mat *pout, const dx_quat *pq)
{

    dx_MatrixIdentity(pout);
    pout->m[0][0] = 1.0f - 2.0f * (pq->y * pq->y + pq->z * pq->z);
    pout->m[0][1] = 2.0f * (pq->x *pq->y + pq->z * pq->w);
    pout->m[0][2] = 2.0f * (pq->x * pq->z - pq->y * pq->w);
    pout->m[1][0] = 2.0f * (pq->x * pq->y - pq->z * pq->w);
    pout->m[1][1] = 1.0f - 2.0f * (pq->x * pq->x + pq->z * pq->z);
    pout->m[1][2] = 2.0f * (pq->y *pq->z + pq->x *pq->w);
    pout->m[2][0] = 2.0f * (pq->x * pq->z + pq->y * pq->w);
    pout->m[2][1] = 2.0f * (pq->y *pq->z - pq->x *pq->w);
    pout->m[2][2] = 1.0f - 2.0f * (pq->x * pq->x + pq->y * pq->y);
    return pout;
}


// ---- D3DXMatrixRotationYawPitchRoll (Wine dlls/d3dx9_36/math.c) ----

dx_mat * TRT_GUEST_ABI dx_MatrixRotationYawPitchRoll(dx_mat *out, float yaw, float pitch, float roll)
{
    float sroll, croll, spitch, cpitch, syaw, cyaw;


    sroll = sinf(roll);
    croll = cosf(roll);
    spitch = sinf(pitch);
    cpitch = cosf(pitch);
    syaw = sinf(yaw);
    cyaw = cosf(yaw);

    out->m[0][0] = sroll * spitch * syaw + croll * cyaw;
    out->m[0][1] = sroll * cpitch;
    out->m[0][2] = sroll * spitch * cyaw - croll * syaw;
    out->m[0][3] = 0.0f;
    out->m[1][0] = croll * spitch * syaw - sroll * cyaw;
    out->m[1][1] = croll * cpitch;
    out->m[1][2] = croll * spitch * cyaw + sroll * syaw;
    out->m[1][3] = 0.0f;
    out->m[2][0] = cpitch * syaw;
    out->m[2][1] = -spitch;
    out->m[2][2] = cpitch * cyaw;
    out->m[2][3] = 0.0f;
    out->m[3][0] = 0.0f;
    out->m[3][1] = 0.0f;
    out->m[3][2] = 0.0f;
    out->m[3][3] = 1.0f;

    return out;
}


// ---- D3DXMatrixShadow (Wine dlls/d3dx9_36/math.c) ----

dx_mat* TRT_GUEST_ABI dx_MatrixShadow(dx_mat *pout, const dx_vec4 *plight, const dx_plane *pplane)
{
    dx_plane Nplane;
    float dot;


    dx_PlaneNormalize(&Nplane, pplane);
    dot = dx_plane_dot(&Nplane, plight);
    pout->m[0][0] = dot - Nplane.a * plight->x;
    pout->m[0][1] = -Nplane.a * plight->y;
    pout->m[0][2] = -Nplane.a * plight->z;
    pout->m[0][3] = -Nplane.a * plight->w;
    pout->m[1][0] = -Nplane.b * plight->x;
    pout->m[1][1] = dot - Nplane.b * plight->y;
    pout->m[1][2] = -Nplane.b * plight->z;
    pout->m[1][3] = -Nplane.b * plight->w;
    pout->m[2][0] = -Nplane.c * plight->x;
    pout->m[2][1] = -Nplane.c * plight->y;
    pout->m[2][2] = dot - Nplane.c * plight->z;
    pout->m[2][3] = -Nplane.c * plight->w;
    pout->m[3][0] = -Nplane.d * plight->x;
    pout->m[3][1] = -Nplane.d * plight->y;
    pout->m[3][2] = -Nplane.d * plight->z;
    pout->m[3][3] = dot - Nplane.d * plight->w;
    return pout;
}


// ---- D3DXMatrixTransformation (Wine dlls/d3dx9_36/math.c) ----

dx_mat * TRT_GUEST_ABI dx_MatrixTransformation(dx_mat *out, const dx_vec3 *scaling_center,
        const dx_quat *scaling_rotation, const dx_vec3 *scaling,
        const dx_vec3 *rotation_center, const dx_quat *rotation,
        const dx_vec3 *translation)
{
    static const dx_vec3 zero_vector = {};
    dx_mat m1, msr1, ms, msr, msc, mrc1, mr, mrc, mt;
    dx_vec3 sc, rc;
    dx_quat q;


    if (scaling)
    {
        sc = scaling_center ? *scaling_center : zero_vector;
        dx_MatrixTranslate(&m1, -sc.x, -sc.y, -sc.z);
        if (scaling_rotation)
        {
            q.x = -scaling_rotation->x;
            q.y = -scaling_rotation->y;
            q.z = -scaling_rotation->z;
            q.w = scaling_rotation->w;
            dx_MatrixRotationQuaternion(&msr1, &q);
            dx_MatrixMultiply(&m1, &m1, &msr1);
        }
        dx_MatrixScale(&ms, scaling->x, scaling->y, scaling->z);
        dx_MatrixMultiply(&m1, &m1, &ms);
        if (scaling_rotation)
        {
            dx_MatrixRotationQuaternion(&msr, scaling_rotation);
            dx_MatrixMultiply(&m1, &m1, &msr);
        }
        dx_MatrixTranslate(&msc, sc.x, sc.y, sc.z);
        dx_MatrixMultiply(&m1, &m1, &msc);
    }
    else
    {
        dx_MatrixIdentity(&m1);
    }

    if (rotation)
    {
        rc = rotation_center ? *rotation_center : zero_vector;
        dx_MatrixTranslate(&mrc1, -rc.x, -rc.y, -rc.z);
        dx_MatrixMultiply(&m1, &m1, &mrc1);
        dx_MatrixRotationQuaternion(&mr, rotation);
        dx_MatrixMultiply(&m1, &m1, &mr);
        dx_MatrixTranslate(&mrc, rc.x, rc.y, rc.z);
        dx_MatrixMultiply(&m1, &m1, &mrc);
    }

    if (translation)
    {
        dx_MatrixTranslate(&mt, translation->x, translation->y, translation->z);
        dx_MatrixMultiply(out, &m1, &mt);
    }
    else
    {
        *out = m1;
    }

    return out;
}


// ---- D3DXPlaneFromPointNormal (Wine dlls/d3dx9_36/math.c) ----

dx_plane* TRT_GUEST_ABI dx_PlaneFromPointNormal(dx_plane *pout, const dx_vec3 *pvpoint, const dx_vec3 *pvnormal)
{

    pout->a = pvnormal->x;
    pout->b = pvnormal->y;
    pout->c = pvnormal->z;
    pout->d = -dx_Vec3Dot(pvpoint, pvnormal);
    return pout;
}


// ---- D3DXPlaneIntersectLine (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_PlaneIntersectLine(dx_vec3 *pout, const dx_plane *pp, const dx_vec3 *pv1, const dx_vec3 *pv2)
{
    dx_vec3 direction, normal;
    float dot, temp;


    normal.x = pp->a;
    normal.y = pp->b;
    normal.z = pp->c;
    direction.x = pv2->x - pv1->x;
    direction.y = pv2->y - pv1->y;
    direction.z = pv2->z - pv1->z;
    dot = dx_Vec3Dot(&normal, &direction);
    if ( !dot ) return NULL;
    temp = ( pp->d + dx_Vec3Dot(&normal, pv1) ) / dot;
    pout->x = pv1->x - temp * direction.x;
    pout->y = pv1->y - temp * direction.y;
    pout->z = pv1->z - temp * direction.z;
    return pout;
}


// ---- D3DXPlaneTransformArray (Wine dlls/d3dx9_36/math.c) ----

dx_plane* TRT_GUEST_ABI dx_PlaneTransformArray(dx_plane* out, u32 outstride, const dx_plane* in, u32 instride, const dx_mat* matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_PlaneTransform(
            (dx_plane*)((char*)out + outstride * i),
            (const dx_plane*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXQuaternionBaryCentric (Wine dlls/d3dx9_36/math.c) ----

dx_quat* TRT_GUEST_ABI dx_QuaternionBaryCentric(dx_quat *pout, const dx_quat *pq1, const dx_quat *pq2, const dx_quat *pq3, float f, float g)
{
    dx_quat temp1, temp2;


    dx_QuatSlerp(&temp1, pq1, pq2, f + g);
    dx_QuatSlerp(&temp2, pq1, pq3, f + g);
    dx_QuatSlerp(pout, &temp1, &temp2, g / (f + g));
    return pout;
}


// ---- D3DXQuaternionExp (Wine dlls/d3dx9_36/math.c) ----

dx_quat * TRT_GUEST_ABI dx_QuaternionExp(dx_quat *out, const dx_quat *q)
{
    float norm;


    norm = sqrtf(q->x * q->x + q->y * q->y + q->z * q->z);
    if (norm)
    {
        out->x = sinf(norm) * q->x / norm;
        out->y = sinf(norm) * q->y / norm;
        out->z = sinf(norm) * q->z / norm;
        out->w = cosf(norm);
    }
    else
    {
        out->x = 0.0f;
        out->y = 0.0f;
        out->z = 0.0f;
        out->w = 1.0f;
    }

    return out;
}


// ---- D3DXQuaternionInverse (Wine dlls/d3dx9_36/math.c) ----

dx_quat* TRT_GUEST_ABI dx_QuaternionInverse(dx_quat *pout, const dx_quat *pq)
{
    float norm;


    norm = dx_quat_lengthsq(pq);

    pout->x = -pq->x / norm;
    pout->y = -pq->y / norm;
    pout->z = -pq->z / norm;
    pout->w = pq->w / norm;
    return pout;
}


// ---- D3DXQuaternionLn (Wine dlls/d3dx9_36/math.c) ----

dx_quat * TRT_GUEST_ABI dx_QuaternionLn(dx_quat *out, const dx_quat *q)
{
    float t;


    if ((q->w >= 1.0f) || (q->w == -1.0f))
        t = 1.0f;
    else
        t = acosf(q->w) / sqrtf(1.0f - q->w * q->w);

    out->x = t * q->x;
    out->y = t * q->y;
    out->z = t * q->z;
    out->w = 0.0f;

    return out;
}


// ---- D3DXQuaternionMultiply (Wine dlls/d3dx9_36/math.c) ----

dx_quat* TRT_GUEST_ABI dx_QuaternionMultiply(dx_quat *pout, const dx_quat *pq1, const dx_quat *pq2)
{
    dx_quat out;


    out.x = pq2->w * pq1->x + pq2->x * pq1->w + pq2->y * pq1->z - pq2->z * pq1->y;
    out.y = pq2->w * pq1->y - pq2->x * pq1->z + pq2->y * pq1->w + pq2->z * pq1->x;
    out.z = pq2->w * pq1->z + pq2->x * pq1->y - pq2->y * pq1->x + pq2->z * pq1->w;
    out.w = pq2->w * pq1->w - pq2->x * pq1->x - pq2->y * pq1->y - pq2->z * pq1->z;
    *pout = out;
    return pout;
}


// ---- D3DXQuaternionNormalize (Wine dlls/d3dx9_36/math.c) ----

dx_quat * TRT_GUEST_ABI dx_QuaternionNormalize(dx_quat *out, const dx_quat *q)
{
    float norm;


    norm = dx_quat_length(q);

    out->x = q->x / norm;
    out->y = q->y / norm;
    out->z = q->z / norm;
    out->w = q->w / norm;

    return out;
}


// ---- D3DXQuaternionRotationAxis (Wine dlls/d3dx9_36/math.c) ----

dx_quat * TRT_GUEST_ABI dx_QuaternionRotationAxis(dx_quat *out, const dx_vec3 *v, float angle)
{
    dx_vec3 temp;


    dx_Vec3Normalize(&temp, v);

    out->x = sinf(angle / 2.0f) * temp.x;
    out->y = sinf(angle / 2.0f) * temp.y;
    out->z = sinf(angle / 2.0f) * temp.z;
    out->w = cosf(angle / 2.0f);

    return out;
}


// ---- D3DXQuaternionRotationYawPitchRoll (Wine dlls/d3dx9_36/math.c) ----

dx_quat * TRT_GUEST_ABI dx_QuaternionRotationYawPitchRoll(dx_quat *out, float yaw, float pitch, float roll)
{
    float syaw, cyaw, spitch, cpitch, sroll, croll;


    syaw = sinf(yaw / 2.0f);
    cyaw = cosf(yaw / 2.0f);
    spitch = sinf(pitch / 2.0f);
    cpitch = cosf(pitch / 2.0f);
    sroll = sinf(roll / 2.0f);
    croll = cosf(roll / 2.0f);

    out->x = syaw * cpitch * sroll + cyaw * spitch * croll;
    out->y = syaw * cpitch * croll - cyaw * spitch * sroll;
    out->z = cyaw * cpitch * sroll - syaw * spitch * croll;
    out->w = cyaw * cpitch * croll + syaw * spitch * sroll;

    return out;
}


// ---- D3DXQuaternionSquad (Wine dlls/d3dx9_36/math.c) ----

dx_quat* TRT_GUEST_ABI dx_QuaternionSquad(dx_quat *pout, const dx_quat *pq1, const dx_quat *pq2, const dx_quat *pq3, const dx_quat *pq4, float t)
{
    dx_quat temp1, temp2;


    dx_QuatSlerp(&temp1, pq1, pq4, t);
    dx_QuatSlerp(&temp2, pq2, pq3, t);
    dx_QuatSlerp(pout, &temp1, &temp2, 2.0f * t * (1.0f - t));
    return pout;
}


// ---- D3DXQuaternionSquadSetup (Wine dlls/d3dx9_36/math.c) ----

void TRT_GUEST_ABI dx_QuaternionSquadSetup(dx_quat *paout, dx_quat *pbout, dx_quat *pcout, const dx_quat *pq0, const dx_quat *pq1, const dx_quat *pq2, const dx_quat *pq3)
{
    dx_quat q, temp1, temp2, temp3, zero;
    dx_quat aout, cout;


    zero.x = 0.0f;
    zero.y = 0.0f;
    zero.z = 0.0f;
    zero.w = 0.0f;

    if (dx_quat_dot(pq0, pq1) < 0.0f)
        temp2 = add_diff(&zero, pq0, -1.0f);
    else
        temp2 = *pq0;

    if (dx_quat_dot(pq1, pq2) < 0.0f)
        cout = add_diff(&zero, pq2, -1.0f);
    else
        cout = *pq2;

    if (dx_quat_dot(&cout, pq3) < 0.0f)
        temp3 = add_diff(&zero, pq3, -1.0f);
    else
        temp3 = *pq3;

    dx_QuaternionInverse(&temp1, pq1);
    dx_QuaternionMultiply(&temp2, &temp1, &temp2);
    dx_QuaternionLn(&temp2, &temp2);
    dx_QuaternionMultiply(&q, &temp1, &cout);
    dx_QuaternionLn(&q, &q);
    temp1 = add_diff(&temp2, &q, 1.0f);
    temp1.x *= -0.25f;
    temp1.y *= -0.25f;
    temp1.z *= -0.25f;
    temp1.w *= -0.25f;
    dx_QuaternionExp(&temp1, &temp1);
    dx_QuaternionMultiply(&aout, pq1, &temp1);

    dx_QuaternionInverse(&temp1, &cout);
    dx_QuaternionMultiply(&temp2, &temp1, pq1);
    dx_QuaternionLn(&temp2, &temp2);
    dx_QuaternionMultiply(&q, &temp1, &temp3);
    dx_QuaternionLn(&q, &q);
    temp1 = add_diff(&temp2, &q, 1.0f);
    temp1.x *= -0.25f;
    temp1.y *= -0.25f;
    temp1.z *= -0.25f;
    temp1.w *= -0.25f;
    dx_QuaternionExp(&temp1, &temp1);
    dx_QuaternionMultiply(pbout, &cout, &temp1);
    *paout = aout;
    *pcout = cout;
}


// ---- D3DXQuaternionToAxisAngle (Wine dlls/d3dx9_36/math.c) ----

void TRT_GUEST_ABI dx_QuaternionToAxisAngle(const dx_quat *pq, dx_vec3 *paxis, float *pangle)
{

    if (paxis)
    {
        paxis->x = pq->x;
        paxis->y = pq->y;
        paxis->z = pq->z;
    }
    if (pangle)
        *pangle = 2.0f * acosf(pq->w);
}


// ---- D3DXVec2BaryCentric (Wine dlls/d3dx9_36/math.c) ----

dx_vec2* TRT_GUEST_ABI dx_Vec2BaryCentric(dx_vec2 *pout, const dx_vec2 *pv1, const dx_vec2 *pv2, const dx_vec2 *pv3, float f, float g)
{

    pout->x = (1.0f-f-g) * (pv1->x) + f * (pv2->x) + g * (pv3->x);
    pout->y = (1.0f-f-g) * (pv1->y) + f * (pv2->y) + g * (pv3->y);
    return pout;
}


// ---- D3DXVec2CatmullRom (Wine dlls/d3dx9_36/math.c) ----

dx_vec2* TRT_GUEST_ABI dx_Vec2CatmullRom(dx_vec2 *pout, const dx_vec2 *pv0, const dx_vec2 *pv1, const dx_vec2 *pv2, const dx_vec2 *pv3, float s)
{

    pout->x = 0.5f * (2.0f * pv1->x + (pv2->x - pv0->x) *s + (2.0f *pv0->x - 5.0f * pv1->x + 4.0f * pv2->x - pv3->x) * s * s + (pv3->x -3.0f * pv2->x + 3.0f * pv1->x - pv0->x) * s * s * s);
    pout->y = 0.5f * (2.0f * pv1->y + (pv2->y - pv0->y) *s + (2.0f *pv0->y - 5.0f * pv1->y + 4.0f * pv2->y - pv3->y) * s * s + (pv3->y -3.0f * pv2->y + 3.0f * pv1->y - pv0->y) * s * s * s);
    return pout;
}


// ---- D3DXVec2Hermite (Wine dlls/d3dx9_36/math.c) ----

dx_vec2* TRT_GUEST_ABI dx_Vec2Hermite(dx_vec2 *pout, const dx_vec2 *pv1, const dx_vec2 *pt1, const dx_vec2 *pv2, const dx_vec2 *pt2, float s)
{
    float h1, h2, h3, h4;


    h1 = 2.0f * s * s * s - 3.0f * s * s + 1.0f;
    h2 = s * s * s - 2.0f * s * s + s;
    h3 = -2.0f * s * s * s + 3.0f * s * s;
    h4 = s * s * s - s * s;

    pout->x = h1 * (pv1->x) + h2 * (pt1->x) + h3 * (pv2->x) + h4 * (pt2->x);
    pout->y = h1 * (pv1->y) + h2 * (pt1->y) + h3 * (pv2->y) + h4 * (pt2->y);
    return pout;
}


// ---- D3DXVec2Normalize (Wine dlls/d3dx9_36/math.c) ----

dx_vec2* TRT_GUEST_ABI dx_Vec2Normalize(dx_vec2 *pout, const dx_vec2 *pv)
{
    float norm;


    norm = dx_vec2_length(pv);
    if ( !norm )
    {
        pout->x = 0.0f;
        pout->y = 0.0f;
    }
    else
    {
        pout->x = pv->x / norm;
        pout->y = pv->y / norm;
    }

    return pout;
}


// ---- D3DXVec2Transform (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec2Transform(dx_vec4 *pout, const dx_vec2 *pv, const dx_mat *pm)
{
    dx_vec4 out;


    out.x = pm->m[0][0] * pv->x + pm->m[1][0] * pv->y  + pm->m[3][0];
    out.y = pm->m[0][1] * pv->x + pm->m[1][1] * pv->y  + pm->m[3][1];
    out.z = pm->m[0][2] * pv->x + pm->m[1][2] * pv->y  + pm->m[3][2];
    out.w = pm->m[0][3] * pv->x + pm->m[1][3] * pv->y  + pm->m[3][3];
    *pout = out;
    return pout;
}


// ---- D3DXVec2TransformArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec2TransformArray(dx_vec4* out, u32 outstride, const dx_vec2* in, u32 instride, const dx_mat* matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec2Transform(
            (dx_vec4*)((char*)out + outstride * i),
            (const dx_vec2*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXVec2TransformCoordArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec2* TRT_GUEST_ABI dx_Vec2TransformCoordArray(dx_vec2* out, u32 outstride, const dx_vec2* in, u32 instride, const dx_mat* matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec2TransformCoord(
            (dx_vec2*)((char*)out + outstride * i),
            (const dx_vec2*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXVec2TransformNormal (Wine dlls/d3dx9_36/math.c) ----

dx_vec2* TRT_GUEST_ABI dx_Vec2TransformNormal(dx_vec2 *pout, const dx_vec2 *pv, const dx_mat *pm)
{
    const dx_vec2 v = *pv;


    pout->x = pm->m[0][0] * v.x + pm->m[1][0] * v.y;
    pout->y = pm->m[0][1] * v.x + pm->m[1][1] * v.y;
    return pout;
}


// ---- D3DXVec2TransformNormalArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec2* TRT_GUEST_ABI dx_Vec2TransformNormalArray(dx_vec2* out, u32 outstride, const dx_vec2 *in, u32 instride, const dx_mat *matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec2TransformNormal(
            (dx_vec2*)((char*)out + outstride * i),
            (const dx_vec2*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXVec3BaryCentric (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3BaryCentric(dx_vec3 *pout, const dx_vec3 *pv1, const dx_vec3 *pv2, const dx_vec3 *pv3, float f, float g)
{

    pout->x = (1.0f-f-g) * (pv1->x) + f * (pv2->x) + g * (pv3->x);
    pout->y = (1.0f-f-g) * (pv1->y) + f * (pv2->y) + g * (pv3->y);
    pout->z = (1.0f-f-g) * (pv1->z) + f * (pv2->z) + g * (pv3->z);
    return pout;
}


// ---- D3DXVec3CatmullRom (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3CatmullRom( dx_vec3 *pout, const dx_vec3 *pv0, const dx_vec3 *pv1, const dx_vec3 *pv2, const dx_vec3 *pv3, float s)
{

    pout->x = 0.5f * (2.0f * pv1->x + (pv2->x - pv0->x) *s + (2.0f *pv0->x - 5.0f * pv1->x + 4.0f * pv2->x - pv3->x) * s * s + (pv3->x -3.0f * pv2->x + 3.0f * pv1->x - pv0->x) * s * s * s);
    pout->y = 0.5f * (2.0f * pv1->y + (pv2->y - pv0->y) *s + (2.0f *pv0->y - 5.0f * pv1->y + 4.0f * pv2->y - pv3->y) * s * s + (pv3->y -3.0f * pv2->y + 3.0f * pv1->y - pv0->y) * s * s * s);
    pout->z = 0.5f * (2.0f * pv1->z + (pv2->z - pv0->z) *s + (2.0f *pv0->z - 5.0f * pv1->z + 4.0f * pv2->z - pv3->z) * s * s + (pv3->z -3.0f * pv2->z + 3.0f * pv1->z - pv0->z) * s * s * s);
    return pout;
}


// ---- D3DXVec3Hermite (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3Hermite(dx_vec3 *pout, const dx_vec3 *pv1, const dx_vec3 *pt1, const dx_vec3 *pv2, const dx_vec3 *pt2, float s)
{
    float h1, h2, h3, h4;


    h1 = 2.0f * s * s * s - 3.0f * s * s + 1.0f;
    h2 = s * s * s - 2.0f * s * s + s;
    h3 = -2.0f * s * s * s + 3.0f * s * s;
    h4 = s * s * s - s * s;

    pout->x = h1 * (pv1->x) + h2 * (pt1->x) + h3 * (pv2->x) + h4 * (pt2->x);
    pout->y = h1 * (pv1->y) + h2 * (pt1->y) + h3 * (pv2->y) + h4 * (pt2->y);
    pout->z = h1 * (pv1->z) + h2 * (pt1->z) + h3 * (pv2->z) + h4 * (pt2->z);
    return pout;
}


// ---- D3DXVec3Project (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3Project(dx_vec3 *pout, const dx_vec3 *pv, const dx_viewport9 *pviewport, const dx_mat *pprojection, const dx_mat *pview, const dx_mat *pworld)
{
    dx_mat m;


    dx_MatrixIdentity(&m);
    if (pworld) dx_MatrixMultiply(&m, &m, pworld);
    if (pview) dx_MatrixMultiply(&m, &m, pview);
    if (pprojection) dx_MatrixMultiply(&m, &m, pprojection);

    dx_Vec3TransformCoord(pout, pv, &m);

    if (pviewport)
    {
        pout->x = pviewport->X +  ( 1.0f + pout->x ) * pviewport->Width / 2.0f;
        pout->y = pviewport->Y +  ( 1.0f - pout->y ) * pviewport->Height / 2.0f;
        pout->z = pviewport->MinZ + pout->z * ( pviewport->MaxZ - pviewport->MinZ );
    }
    return pout;
}


// ---- D3DXVec3ProjectArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3ProjectArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_viewport9* viewport, const dx_mat* projection, const dx_mat* view, const dx_mat* world, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec3Project(
            (dx_vec3*)((char*)out + outstride * i),
            (const dx_vec3*)((const char*)in + instride * i),
            viewport, projection, view, world);
    }
    return out;
}


// ---- D3DXVec3Transform (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec3Transform(dx_vec4 *pout, const dx_vec3 *pv, const dx_mat *pm)
{
    dx_vec4 out;


    out.x = pm->m[0][0] * pv->x + pm->m[1][0] * pv->y + pm->m[2][0] * pv->z + pm->m[3][0];
    out.y = pm->m[0][1] * pv->x + pm->m[1][1] * pv->y + pm->m[2][1] * pv->z + pm->m[3][1];
    out.z = pm->m[0][2] * pv->x + pm->m[1][2] * pv->y + pm->m[2][2] * pv->z + pm->m[3][2];
    out.w = pm->m[0][3] * pv->x + pm->m[1][3] * pv->y + pm->m[2][3] * pv->z + pm->m[3][3];
    *pout = out;
    return pout;
}


// ---- D3DXVec3TransformArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec3TransformArray(dx_vec4* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_mat* matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec3Transform(
            (dx_vec4*)((char*)out + outstride * i),
            (const dx_vec3*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXVec3TransformCoordArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3TransformCoordArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_mat* matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec3TransformCoord(
            (dx_vec3*)((char*)out + outstride * i),
            (const dx_vec3*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXVec3TransformNormalArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3TransformNormalArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_mat* matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec3TransformNormal(
            (dx_vec3*)((char*)out + outstride * i),
            (const dx_vec3*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXVec3Unproject (Wine dlls/d3dx9_36/math.c) ----

dx_vec3 * TRT_GUEST_ABI dx_Vec3Unproject(dx_vec3 *out, const dx_vec3 *v,
        const dx_viewport9 *viewport, const dx_mat *projection, const dx_mat *view,
        const dx_mat *world)
{
    dx_mat m;


    dx_MatrixIdentity(&m);
    if (world)
        dx_MatrixMultiply(&m, &m, world);
    if (view)
        dx_MatrixMultiply(&m, &m, view);
    if (projection)
        dx_MatrixMultiply(&m, &m, projection);
    dx_MatrixInverse(&m, NULL, &m);

    *out = *v;
    if (viewport)
    {
        out->x = 2.0f * (out->x - viewport->X) / viewport->Width - 1.0f;
        out->y = 1.0f - 2.0f * (out->y - viewport->Y) / viewport->Height;
        out->z = (out->z - viewport->MinZ) / (viewport->MaxZ - viewport->MinZ);
    }
    dx_Vec3TransformCoord(out, out, &m);
    return out;
}


// ---- D3DXVec3UnprojectArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec3* TRT_GUEST_ABI dx_Vec3UnprojectArray(dx_vec3* out, u32 outstride, const dx_vec3* in, u32 instride, const dx_viewport9* viewport, const dx_mat* projection, const dx_mat* view, const dx_mat* world, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec3Unproject(
            (dx_vec3*)((char*)out + outstride * i),
            (const dx_vec3*)((const char*)in + instride * i),
            viewport, projection, view, world);
    }
    return out;
}


// ---- D3DXVec4BaryCentric (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec4BaryCentric(dx_vec4 *pout, const dx_vec4 *pv1, const dx_vec4 *pv2, const dx_vec4 *pv3, float f, float g)
{

    pout->x = (1.0f-f-g) * (pv1->x) + f * (pv2->x) + g * (pv3->x);
    pout->y = (1.0f-f-g) * (pv1->y) + f * (pv2->y) + g * (pv3->y);
    pout->z = (1.0f-f-g) * (pv1->z) + f * (pv2->z) + g * (pv3->z);
    pout->w = (1.0f-f-g) * (pv1->w) + f * (pv2->w) + g * (pv3->w);
    return pout;
}


// ---- D3DXVec4CatmullRom (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec4CatmullRom(dx_vec4 *pout, const dx_vec4 *pv0, const dx_vec4 *pv1, const dx_vec4 *pv2, const dx_vec4 *pv3, float s)
{

    pout->x = 0.5f * (2.0f * pv1->x + (pv2->x - pv0->x) *s + (2.0f *pv0->x - 5.0f * pv1->x + 4.0f * pv2->x - pv3->x) * s * s + (pv3->x -3.0f * pv2->x + 3.0f * pv1->x - pv0->x) * s * s * s);
    pout->y = 0.5f * (2.0f * pv1->y + (pv2->y - pv0->y) *s + (2.0f *pv0->y - 5.0f * pv1->y + 4.0f * pv2->y - pv3->y) * s * s + (pv3->y -3.0f * pv2->y + 3.0f * pv1->y - pv0->y) * s * s * s);
    pout->z = 0.5f * (2.0f * pv1->z + (pv2->z - pv0->z) *s + (2.0f *pv0->z - 5.0f * pv1->z + 4.0f * pv2->z - pv3->z) * s * s + (pv3->z -3.0f * pv2->z + 3.0f * pv1->z - pv0->z) * s * s * s);
    pout->w = 0.5f * (2.0f * pv1->w + (pv2->w - pv0->w) *s + (2.0f *pv0->w - 5.0f * pv1->w + 4.0f * pv2->w - pv3->w) * s * s + (pv3->w -3.0f * pv2->w + 3.0f * pv1->w - pv0->w) * s * s * s);
    return pout;
}


// ---- D3DXVec4Cross (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec4Cross(dx_vec4 *pout, const dx_vec4 *pv1, const dx_vec4 *pv2, const dx_vec4 *pv3)
{
    dx_vec4 out;


    out.x = pv1->y * (pv2->z * pv3->w - pv3->z * pv2->w) - pv1->z * (pv2->y * pv3->w - pv3->y * pv2->w) + pv1->w * (pv2->y * pv3->z - pv2->z *pv3->y);
    out.y = -(pv1->x * (pv2->z * pv3->w - pv3->z * pv2->w) - pv1->z * (pv2->x * pv3->w - pv3->x * pv2->w) + pv1->w * (pv2->x * pv3->z - pv3->x * pv2->z));
    out.z = pv1->x * (pv2->y * pv3->w - pv3->y * pv2->w) - pv1->y * (pv2->x *pv3->w - pv3->x * pv2->w) + pv1->w * (pv2->x * pv3->y - pv3->x * pv2->y);
    out.w = -(pv1->x * (pv2->y * pv3->z - pv3->y * pv2->z) - pv1->y * (pv2->x * pv3->z - pv3->x *pv2->z) + pv1->z * (pv2->x * pv3->y - pv3->x * pv2->y));
    *pout = out;
    return pout;
}


// ---- D3DXVec4Hermite (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec4Hermite(dx_vec4 *pout, const dx_vec4 *pv1, const dx_vec4 *pt1, const dx_vec4 *pv2, const dx_vec4 *pt2, float s)
{
    float h1, h2, h3, h4;


    h1 = 2.0f * s * s * s - 3.0f * s * s + 1.0f;
    h2 = s * s * s - 2.0f * s * s + s;
    h3 = -2.0f * s * s * s + 3.0f * s * s;
    h4 = s * s * s - s * s;

    pout->x = h1 * (pv1->x) + h2 * (pt1->x) + h3 * (pv2->x) + h4 * (pt2->x);
    pout->y = h1 * (pv1->y) + h2 * (pt1->y) + h3 * (pv2->y) + h4 * (pt2->y);
    pout->z = h1 * (pv1->z) + h2 * (pt1->z) + h3 * (pv2->z) + h4 * (pt2->z);
    pout->w = h1 * (pv1->w) + h2 * (pt1->w) + h3 * (pv2->w) + h4 * (pt2->w);
    return pout;
}


// ---- D3DXVec4TransformArray (Wine dlls/d3dx9_36/math.c) ----

dx_vec4* TRT_GUEST_ABI dx_Vec4TransformArray(dx_vec4* out, u32 outstride, const dx_vec4* in, u32 instride, const dx_mat* matrix, u32 elements)
{
    u32 i;


    for (i = 0; i < elements; ++i) {
        dx_Vec4Transform(
            (dx_vec4*)((char*)out + outstride * i),
            (const dx_vec4*)((const char*)in + instride * i),
            matrix);
    }
    return out;
}


// ---- D3DXFloat32To16Array (Wine dlls/d3dx9_36/math.c) ----

dx_f16 *TRT_GUEST_ABI dx_Float32To16Array(dx_f16 *pout, const float *pin, u32 n)
{
    unsigned int i;


    for (i = 0; i < n; ++i)
    {
        pout[i].value = float_32_to_16(pin[i]);
    }

    return pout;
}


// ---- D3DXFloat16To32Array (Wine dlls/d3dx9_36/math.c) ----

float *TRT_GUEST_ABI dx_Float16To32Array(float *pout, const dx_f16 *pin, u32 n)
{
    unsigned int i;


    for (i = 0; i < n; ++i)
    {
        pout[i] = float_16_to_32(pin[i].value);
    }

    return pout;
}


// ---- D3DXFresnelTerm (Wine dlls/d3dx9_36/math.c) ----

float TRT_GUEST_ABI dx_FresnelTerm(float costheta, float refractionindex)
{
    float a, d, g, result;


    g = sqrtf(refractionindex * refractionindex + costheta * costheta - 1.0f);
    a = g + costheta;
    d = g - costheta;
    result = (costheta * a - 1.0f) * (costheta * a - 1.0f) / ((costheta * d + 1.0f) * (costheta * d + 1.0f)) + 1.0f;
    result *= 0.5f * d * d / (a * a);

    return result;
}


// ---- D3DXSHAdd (Wine dlls/d3dx9_36/math.c) ----

float* TRT_GUEST_ABI dx_SHAdd(float *out, u32 order, const float *a, const float *b)
{
    u32 i;


    for (i = 0; i < order * order; i++)
        out[i] = a[i] + b[i];

    return out;
}


// ---- D3DXSHDot (Wine dlls/d3dx9_36/math.c) ----

float TRT_GUEST_ABI dx_SHDot(u32 order, const float *a, const float *b)
{
    float s;
    u32 i;


    s = a[0] * b[0];
    for (i = 1; i < order * order; i++)
        s += a[i] * b[i];

    return s;
}


// ---- D3DXSHEvalConeLight (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_SHEvalConeLight(u32 order, const dx_vec3 *dir, float radius,
    float Rintensity, float Gintensity, float Bintensity, float *rout, float *gout, float *bout)
{
    float cap[6], clamped_angle, norm, scale, temp;
    u32 i, index, j;


    if (radius <= 0.0f)
        return dx_SHEvalDirectionalLight(order, dir, Rintensity, Gintensity, Bintensity, rout, gout, bout);

    clamped_angle = (radius > 3.14159265358979323846f / 2.0f) ? (3.14159265358979323846f / 2.0f) : radius;
    norm = sinf(clamped_angle) * sinf(clamped_angle);

    if (order > 6)
    {
        order = 6;
    }

    weightedcapintegrale(cap, order, radius);
    dx_SHEvalDirection(rout, order, dir);

    for (i = 0; i < order; i++)
    {
        scale = cap[i] / norm;

        for (j = 0; j < 2 * i + 1; j++)
        {
            index = i * i + j;
            temp = rout[index] * scale;

            rout[index] = temp * Rintensity;
            if (gout)
                gout[index] = temp * Gintensity;
            if (bout)
                bout[index] = temp * Bintensity;
        }
    }

    return 0;
}


// ---- D3DXSHEvalDirection (Wine dlls/d3dx9_36/math.c) ----

float* TRT_GUEST_ABI dx_SHEvalDirection(float *out, u32 order, const dx_vec3 *dir)
{
    const float dirxx = dir->x * dir->x;
    const float dirxy = dir->x * dir->y;
    const float dirxz = dir->x * dir->z;
    const float diryy = dir->y * dir->y;
    const float diryz = dir->y * dir->z;
    const float dirzz = dir->z * dir->z;
    const float dirxxxx = dirxx * dirxx;
    const float diryyyy = diryy * diryy;
    const float dirzzzz = dirzz * dirzz;
    const float dirxyxy = dirxy * dirxy;


    if ((order < 2) || (order > 6))
        return out;

    out[0] = 0.5f / sqrtf(3.14159265358979323846f);
    out[1] = -0.5f / sqrtf(3.14159265358979323846f / 3.0f) * dir->y;
    out[2] = 0.5f / sqrtf(3.14159265358979323846f / 3.0f) * dir->z;
    out[3] = -0.5f / sqrtf(3.14159265358979323846f / 3.0f) * dir->x;
    if (order == 2)
        return out;

    out[4] = 0.5f / sqrtf(3.14159265358979323846f / 15.0f) * dirxy;
    out[5] = -0.5f / sqrtf(3.14159265358979323846f / 15.0f) * diryz;
    out[6] = 0.25f / sqrtf(3.14159265358979323846f / 5.0f) * (3.0f * dirzz - 1.0f);
    out[7] = -0.5f / sqrtf(3.14159265358979323846f / 15.0f) * dirxz;
    out[8] = 0.25f / sqrtf(3.14159265358979323846f / 15.0f) * (dirxx - diryy);
    if (order == 3)
        return out;

    out[9] = -sqrtf(70.0f / 3.14159265358979323846f) / 8.0f * dir->y * (3.0f * dirxx - diryy);
    out[10] = sqrtf(105.0f / 3.14159265358979323846f) / 2.0f * dirxy * dir->z;
    out[11] = -sqrtf(42.0f / 3.14159265358979323846f) / 8.0f * dir->y * (-1.0f + 5.0f * dirzz);
    out[12] = sqrtf(7.0f / 3.14159265358979323846f) / 4.0f * dir->z * (5.0f * dirzz - 3.0f);
    out[13] = sqrtf(42.0f / 3.14159265358979323846f) / 8.0f * dir->x * (1.0f - 5.0f * dirzz);
    out[14] = sqrtf(105.0f / 3.14159265358979323846f) / 4.0f * dir->z * (dirxx - diryy);
    out[15] = -sqrtf(70.0f / 3.14159265358979323846f) / 8.0f * dir->x * (dirxx - 3.0f * diryy);
    if (order == 4)
        return out;

    out[16] = 0.75f * sqrtf(35.0f / 3.14159265358979323846f) * dirxy * (dirxx - diryy);
    out[17] = 3.0f * dir->z * out[9];
    out[18] = 0.75f * sqrtf(5.0f / 3.14159265358979323846f) * dirxy * (7.0f * dirzz - 1.0f);
    out[19] = 0.375f * sqrtf(10.0f / 3.14159265358979323846f) * diryz * (3.0f - 7.0f * dirzz);
    out[20] = 3.0f / (16.0f * sqrtf(3.14159265358979323846f)) * (35.0f * dirzzzz - 30.f * dirzz + 3.0f);
    out[21] = 0.375f * sqrtf(10.0f / 3.14159265358979323846f) * dirxz * (3.0f - 7.0f * dirzz);
    out[22] = 0.375f * sqrtf(5.0f / 3.14159265358979323846f) * (dirxx - diryy) * (7.0f * dirzz - 1.0f);
    out[23] = 3.0f * dir->z * out[15];
    out[24] = 3.0f / 16.0f * sqrtf(35.0f / 3.14159265358979323846f) * (dirxxxx - 6.0f * dirxyxy + diryyyy);
    if (order == 5)
        return out;

    out[25] = -3.0f/ 32.0f * sqrtf(154.0f / 3.14159265358979323846f) * dir->y * (5.0f * dirxxxx - 10.0f * dirxyxy + diryyyy);
    out[26] = 0.75f * sqrtf(385.0f / 3.14159265358979323846f) * dirxy * dir->z * (dirxx - diryy);
    out[27] = sqrtf(770.0f / 3.14159265358979323846f) / 32.0f * dir->y * (3.0f * dirxx - diryy) * (1.0f - 9.0f * dirzz);
    out[28] = sqrtf(1155.0f / 3.14159265358979323846f) / 4.0f * dirxy * dir->z * (3.0f * dirzz - 1.0f);
    out[29] = sqrtf(165.0f / 3.14159265358979323846f) / 16.0f * dir->y * (14.0f * dirzz - 21.0f * dirzzzz - 1.0f);
    out[30] = sqrtf(11.0f / 3.14159265358979323846f) / 16.0f * dir->z * (63.0f * dirzzzz - 70.0f * dirzz + 15.0f);
    out[31] = sqrtf(165.0f / 3.14159265358979323846f) / 16.0f * dir->x * (14.0f * dirzz - 21.0f * dirzzzz - 1.0f);
    out[32] = sqrtf(1155.0f / 3.14159265358979323846f) / 8.0f * dir->z * (dirxx - diryy) * (3.0f * dirzz - 1.0f);
    out[33] = sqrtf(770.0f / 3.14159265358979323846f) / 32.0f * dir->x * (dirxx - 3.0f * diryy) * (1.0f - 9.0f * dirzz);
    out[34] = 3.0f / 16.0f * sqrtf(385.0f / 3.14159265358979323846f) * dir->z * (dirxxxx - 6.0f * dirxyxy + diryyyy);
    out[35] = -3.0f/ 32.0f * sqrtf(154.0f / 3.14159265358979323846f) * dir->x * (dirxxxx - 10.0f * dirxyxy + 5.0f * diryyyy);

    return out;
}


// ---- D3DXSHEvalDirectionalLight (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_SHEvalDirectionalLight(u32 order, const dx_vec3 *dir, float Rintensity, float Gintensity, float Bintensity, float *Rout, float *Gout, float *Bout)
{
    float s, temp;
    u32 j;


    s = 0.75f;
    if ( order > 2 )
        s += 5.0f / 16.0f;
    if ( order > 4 )
        s -= 3.0f / 32.0f;
    s /= 3.14159265358979323846f;

    dx_SHEvalDirection(Rout, order, dir);
    for (j = 0; j < order * order; j++)
    {
        temp = Rout[j] / s;

        Rout[j] = Rintensity * temp;
        if ( Gout )
            Gout[j] = Gintensity * temp;
        if ( Bout )
            Bout[j] = Bintensity * temp;
    }

    return 0;
}


// ---- D3DXSHEvalHemisphereLight (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_SHEvalHemisphereLight(u32 order, const dx_vec3 *dir, dx_color top, dx_color bottom,
    float *rout, float *gout, float *bout)
{
    float a[2], temp[4];
    u32 i, j;


    dx_SHEvalDirection(temp, 2, dir);

    a[0] = (top.r + bottom.r) * 3.0f * 3.14159265358979323846f;
    a[1] = (top.r - bottom.r) * 3.14159265358979323846f;
    for (i = 0; i < order; i++)
        for (j = 0; j < 2 * i + 1; j++)
            if (i < 2)
                rout[i * i + j] = temp[i * i + j] * a[i];
            else
                rout[i * i + j] = 0.0f;

    if (gout)
    {
        a[0] = (top.g + bottom.g) * 3.0f * 3.14159265358979323846f;
        a[1] = (top.g - bottom.g) * 3.14159265358979323846f;
        for (i = 0; i < order; i++)
            for (j = 0; j < 2 * i + 1; j++)
                if (i < 2)
                    gout[i * i + j] = temp[i * i + j] * a[i];
                else
                    gout[i * i + j] = 0.0f;
    }

    if (bout)
    {
        a[0] = (top.b + bottom.b) * 3.0f * 3.14159265358979323846f;
        a[1] = (top.b - bottom.b) * 3.14159265358979323846f;
        for (i = 0; i < order; i++)
            for (j = 0; j < 2 * i + 1; j++)
                if (i < 2)
                    bout[i * i + j] = temp[i * i + j] * a[i];
                else
                    bout[i * i + j] = 0.0f;
    }

    return 0;
}


// ---- D3DXSHEvalSphericalLight (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_SHEvalSphericalLight(u32 order, const dx_vec3 *dir, float radius,
    float Rintensity, float Gintensity, float Bintensity, float *rout, float *gout, float *bout)
{
    dx_vec3 normal;
    float cap[6], clamped_angle, dist, temp;
    u32 i, index, j;


    if (order > 6)
    {
        order = 6;
    }

    if (radius < 0.0f)
        radius = -radius;

    dist = dx_Vec3Length(dir);
    clamped_angle = (dist <= radius) ? 3.14159265358979323846f / 2.0f : asinf(radius / dist);

    weightedcapintegrale(cap, order, clamped_angle);
    dx_Vec3Normalize(&normal, dir);
    dx_SHEvalDirection(rout, order, &normal);

    for (i = 0; i < order; i++)
        for (j = 0; j < 2 * i + 1; j++)
        {
            index = i * i + j;
            temp = rout[index] * cap[i];

            rout[index] = temp * Rintensity;
            if (gout)
                gout[index] = temp * Gintensity;
            if (bout)
                bout[index] = temp * Bintensity;
        }

    return 0;
}


// ---- D3DXSHMultiply2 (Wine dlls/d3dx9_36/math.c) ----

float * TRT_GUEST_ABI dx_SHMultiply2(float *out, const float *a, const float *b)
{
    float ta, tb;


    ta = 0.28209479f * a[0];
    tb = 0.28209479f * b[0];

    out[0] = 0.28209479f * dx_SHDot(2, a, b);
    out[1] = ta * b[1] + tb * a[1];
    out[2] = ta * b[2] + tb * a[2];
    out[3] = ta * b[3] + tb * a[3];

    return out;
}


// ---- D3DXSHMultiply3 (Wine dlls/d3dx9_36/math.c) ----

float * TRT_GUEST_ABI dx_SHMultiply3(float *out, const float *a, const float *b)
{
    float t, ta, tb;


    out[0] = 0.28209479f * a[0] * b[0];

    ta = 0.28209479f * a[0] - 0.12615663f * a[6] - 0.21850969f * a[8];
    tb = 0.28209479f * b[0] - 0.12615663f * b[6] - 0.21850969f * b[8];
    out[1] = ta * b[1] + tb * a[1];
    t = a[1] * b[1];
    out[0] += 0.28209479f * t;
    out[6] = -0.12615663f * t;
    out[8] = -0.21850969f * t;

    ta = 0.21850969f * a[5];
    tb = 0.21850969f * b[5];
    out[1] += ta * b[2] + tb * a[2];
    out[2] = ta * b[1] + tb * a[1];
    t = a[1] * b[2] +a[2] * b[1];
    out[5] = 0.21850969f * t;

    ta = 0.21850969f * a[4];
    tb = 0.21850969f * b[4];
    out[1] += ta * b[3] + tb * a[3];
    out[3]  = ta * b[1] + tb * a[1];
    t = a[1] * b[3] + a[3] * b[1];
    out[4] = 0.21850969f * t;

    ta = 0.28209480f * a[0] + 0.25231326f * a[6];
    tb = 0.28209480f * b[0] + 0.25231326f * b[6];
    out[2] += ta * b[2] + tb * a[2];
    t = a[2] * b[2];
    out[0] += 0.28209480f * t;
    out[6] += 0.25231326f * t;

    ta = 0.21850969f * a[7];
    tb = 0.21850969f * b[7];
    out[2] += ta * b[3] + tb * a[3];
    out[3] += ta * b[2] + tb * a[2];
    t = a[2] * b[3] + a[3] * b[2];
    out[7] = 0.21850969f * t;

    ta = 0.28209479f * a[0] - 0.12615663f * a[6] + 0.21850969f * a[8];
    tb = 0.28209479f * b[0] - 0.12615663f * b[6] + 0.21850969f * b[8];
    out[3] += ta * b[3] + tb * a[3];
    t = a[3] * b[3];
    out[0] += 0.28209479f * t;
    out[6] -= 0.12615663f * t;
    out[8] += 0.21850969f * t;

    ta = 0.28209479f * a[0] - 0.18022375f * a[6];
    tb = 0.28209479f * b[0] - 0.18022375f * b[6];
    out[4] += ta * b[4] + tb * a[4];
    t = a[4] * b[4];
    out[0] += 0.28209479f * t;
    out[6] -= 0.18022375f * t;

    ta = 0.15607835f * a[7];
    tb = 0.15607835f * b[7];
    out[4] += ta * b[5] + tb * a[5];
    out[5] += ta * b[4] + tb * a[4];
    t = a[4] * b[5] + a[5] * b[4];
    out[7] += 0.15607835f * t;

    ta = 0.28209479f * a[0] + 0.09011188f * a[6] - 0.15607835f * a[8];
    tb = 0.28209479f * b[0] + 0.09011188f * b[6] - 0.15607835f * b[8];
    out[5] += ta * b[5] + tb * a[5];
    t = a[5] * b[5];
    out[0] += 0.28209479f * t;
    out[6] += 0.09011188f * t;
    out[8] -= 0.15607835f * t;

    ta = 0.28209480f * a[0];
    tb = 0.28209480f * b[0];
    out[6] += ta * b[6] + tb * a[6];
    t = a[6] * b[6];
    out[0] += 0.28209480f * t;
    out[6] += 0.18022376f * t;

    ta = 0.28209479f * a[0] + 0.09011188f * a[6] + 0.15607835f * a[8];
    tb = 0.28209479f * b[0] + 0.09011188f * b[6] + 0.15607835f * b[8];
    out[7] += ta * b[7] + tb * a[7];
    t = a[7] * b[7];
    out[0] += 0.28209479f * t;
    out[6] += 0.09011188f * t;
    out[8] += 0.15607835f * t;

    ta = 0.28209479f * a[0] - 0.18022375f * a[6];
    tb = 0.28209479f * b[0] - 0.18022375f * b[6];
    out[8] += ta * b[8] + tb * a[8];
    t = a[8] * b[8];
    out[0] += 0.28209479f * t;
    out[6] -= 0.18022375f * t;

    return out;
}


// ---- D3DXSHMultiply4 (Wine dlls/d3dx9_36/math.c) ----

float * TRT_GUEST_ABI dx_SHMultiply4(float *out, const float *a, const float *b)
{
    float ta, tb, t;


    out[0] = 0.28209479f * a[0] * b[0];

    ta = 0.28209479f * a[0] - 0.12615663f * a[6] - 0.21850969f * a[8];
    tb = 0.28209479f * b[0] - 0.12615663f * b[6] - 0.21850969f * b[8];
    out[1] = ta * b[1] + tb * a[1];
    t = a[1] * b[1];
    out[0] += 0.28209479f * t;
    out[6] = -0.12615663f * t;
    out[8] = -0.21850969f * t;

    ta = 0.21850969f * a[3] - 0.05839917f * a[13] - 0.22617901f * a[15];
    tb = 0.21850969f * b[3] - 0.05839917f * b[13] - 0.22617901f * b[15];
    out[1] += ta * b[4] + tb * a[4];
    out[4] = ta * b[1] + tb * a[1];
    t = a[1] * b[4] + a[4] * b[1];
    out[3] = 0.21850969f * t;
    out[13] = -0.05839917f * t;
    out[15] = -0.22617901f * t;

    ta = 0.21850969f * a[2] - 0.14304817f * a[12] - 0.18467439f * a[14];
    tb = 0.21850969f * b[2] - 0.14304817f * b[12] - 0.18467439f * b[14];
    out[1] += ta * b[5] + tb * a[5];
    out[5] = ta * b[1] + tb * a[1];
    t = a[1] * b[5] + a[5] * b[1];
    out[2] = 0.21850969f * t;
    out[12] = -0.14304817f * t;
    out[14] = -0.18467439f * t;

    ta = 0.20230066f * a[11];
    tb = 0.20230066f * b[11];
    out[1] += ta * b[6] + tb * a[6];
    out[6] += ta * b[1] + tb * a[1];
    t = a[1] * b[6] + a[6] * b[1];
    out[11] = 0.20230066f * t;

    ta = 0.22617901f * a[9] + 0.05839917f * a[11];
    tb = 0.22617901f * b[9] + 0.05839917f * b[11];
    out[1] += ta * b[8] + tb * a[8];
    out[8] += ta * b[1] + tb * a[1];
    t = a[1] * b[8] + a[8] * b[1];
    out[9] = 0.22617901f * t;
    out[11] += 0.05839917f * t;

    ta = 0.28209480f * a[0] + 0.25231326f * a[6];
    tb = 0.28209480f * b[0] + 0.25231326f * b[6];
    out[2] += ta * b[2] + tb * a[2];
    t = a[2] * b[2];
    out[0] += 0.28209480f * t;
    out[6] += 0.25231326f * t;

    ta = 0.24776671f * a[12];
    tb = 0.24776671f * b[12];
    out[2] += ta * b[6] + tb * a[6];
    out[6] += ta * b[2] + tb * a[2];
    t = a[2] * b[6] + a[6] * b[2];
    out[12] += 0.24776671f * t;

    ta = 0.28209480f * a[0] - 0.12615663f * a[6] + 0.21850969f * a[8];
    tb = 0.28209480f * b[0] - 0.12615663f * b[6] + 0.21850969f * b[8];
    out[3] += ta * b[3] + tb * a[3];
    t = a[3] * b[3];
    out[0] += 0.28209480f * t;
    out[6] -= 0.12615663f * t;
    out[8] += 0.21850969f * t;

    ta = 0.20230066f * a[13];
    tb = 0.20230066f * b[13];
    out[3] += ta * b[6] + tb * a[6];
    out[6] += ta * b[3] + tb * a[3];
    t = a[3] * b[6] + a[6] * b[3];
    out[13] += 0.20230066f * t;

    ta = 0.21850969f * a[2] - 0.14304817f * a[12] + 0.18467439f * a[14];
    tb = 0.21850969f * b[2] - 0.14304817f * b[12] + 0.18467439f * b[14];
    out[3] += ta * b[7] + tb * a[7];
    out[7] = ta * b[3] + tb * a[3];
    t = a[3] * b[7] + a[7] * b[3];
    out[2] += 0.21850969f * t;
    out[12] -= 0.14304817f * t;
    out[14] += 0.18467439f * t;

    ta = -0.05839917f * a[13] + 0.22617901f * a[15];
    tb = -0.05839917f * b[13] + 0.22617901f * b[15];
    out[3] += ta * b[8] + tb * a[8];
    out[8] += ta * b[3] + tb * a[3];
    t = a[3] * b[8] + a[8] * b[3];
    out[13] -= 0.05839917f * t;
    out[15] += 0.22617901f * t;

    ta = 0.28209479f * a[0] - 0.18022375f * a[6];
    tb = 0.28209479f * b[0] - 0.18022375f * b[6];
    out[4] += ta * b[4] + tb * a[4];
    t = a[4] * b[4];
    out[0] += 0.28209479f * t;
    out[6] -= 0.18022375f * t;

    ta = 0.15607835f * a[7];
    tb = 0.15607835f * b[7];
    out[4] += ta * b[5] + tb * a[5];
    out[5] += ta * b[4] + tb * a[4];
    t = a[4] * b[5] + a[5] * b[4];
    out[7] += 0.15607835f * t;

    ta = 0.22617901f * a[3] - 0.09403160f * a[13];
    tb = 0.22617901f * b[3] - 0.09403160f * b[13];
    out[4] += ta * b[9] + tb * a[9];
    out[9] += ta * b[4] + tb * a[4];
    t = a[4] * b[9] + a[9] * b[4];
    out[3] += 0.22617901f * t;
    out[13] -= 0.09403160f * t;

    ta = 0.18467439f * a[2] - 0.18806319f * a[12];
    tb = 0.18467439f * b[2] - 0.18806319f * b[12];
    out[4] += ta * b[10] + tb * a [10];
    out[10] = ta * b[4] + tb * a[4];
    t = a[4] * b[10] + a[10] * b[4];
    out[2] += 0.18467439f * t;
    out[12] -= 0.18806319f * t;

    ta = -0.05839917f * a[3] + 0.14567312f * a[13] + 0.09403160f * a[15];
    tb = -0.05839917f * b[3] + 0.14567312f * b[13] + 0.09403160f * b[15];
    out[4] += ta * b[11] + tb * a[11];
    out[11] += ta * b[4] + tb * a[4];
    t = a[4] * b[11] + a[11] * b[4];
    out[3] -= 0.05839917f * t;
    out[13] += 0.14567312f * t;
    out[15] += 0.09403160f * t;

    ta = 0.28209479f * a[0] + 0.09011186f * a[6] - 0.15607835f * a[8];
    tb = 0.28209479f * b[0] + 0.09011186f * b[6] - 0.15607835f * b[8];
    out[5] += ta * b[5] + tb * a[5];
    t = a[5] * b[5];
    out[0] += 0.28209479f * t;
    out[6] += 0.09011186f * t;
    out[8] -= 0.15607835f * t;

    ta = 0.14867701f * a[14];
    tb = 0.14867701f * b[14];
    out[5] += ta * b[9] + tb * a[9];
    out[9] += ta * b[5] + tb * a[5];
    t = a[5] * b[9] + a[9] * b[5];
    out[14] += 0.14867701f * t;

    ta = 0.18467439f * a[3] + 0.11516472f * a[13] - 0.14867701f * a[15];
    tb = 0.18467439f * b[3] + 0.11516472f * b[13] - 0.14867701f * b[15];
    out[5] += ta * b[10] + tb * a[10];
    out[10] += ta * b[5] + tb * a[5];
    t = a[5] * b[10] + a[10] * b[5];
    out[3] += 0.18467439f * t;
    out[13] += 0.11516472f * t;
    out[15] -= 0.14867701f * t;

    ta = 0.23359668f * a[2] + 0.05947080f * a[12] - 0.11516472f * a[14];
    tb = 0.23359668f * b[2] + 0.05947080f * b[12] - 0.11516472f * b[14];
    out[5] += ta * b[11] + tb * a[11];
    out[11] += ta * b[5] + tb * a[5];
    t = a[5] * b[11] + a[11] * b[5];
    out[2] += 0.23359668f * t;
    out[12] += 0.05947080f * t;
    out[14] -= 0.11516472f * t;

    ta = 0.28209479f * a[0];
    tb = 0.28209479f * b[0];
    out[6] += ta * b[6] + tb * a[6];
    t = a[6] * b[6];
    out[0] += 0.28209479f * t;
    out[6] += 0.18022376f * t;

    ta = 0.09011186f * a[6] + 0.28209479f * a[0] + 0.15607835f * a[8];
    tb = 0.09011186f * b[6] + 0.28209479f * b[0] + 0.15607835f * b[8];
    out[7] += ta * b[7] + tb * a[7];
    t = a[7] * b[7];
    out[6] += 0.09011186f * t;
    out[0] += 0.28209479f * t;
    out[8] += 0.15607835f * t;

    ta = 0.14867701f * a[9] + 0.18467439f * a[1] + 0.11516472f * a[11];
    tb = 0.14867701f * b[9] + 0.18467439f * b[1] + 0.11516472f * b[11];
    out[7] += ta * b[10] + tb * a[10];
    out[10] += ta * b[7] + tb * a[7];
    t = a[7] * b[10] + a[10] * b[7];
    out[9] += 0.14867701f * t;
    out[1] += 0.18467439f * t;
    out[11] += 0.11516472f * t;

    ta = 0.05947080f * a[12] + 0.23359668f * a[2] + 0.11516472f * a[14];
    tb = 0.05947080f * b[12] + 0.23359668f * b[2] + 0.11516472f * b[14];
    out[7] += ta * b[13] + tb * a[13];
    out[13] += ta * b[7]+ tb * a[7];
    t = a[7] * b[13] + a[13] * b[7];
    out[12] += 0.05947080f * t;
    out[2] += 0.23359668f * t;
    out[14] += 0.11516472f * t;

    ta = 0.14867701f * a[15];
    tb = 0.14867701f * b[15];
    out[7] += ta * b[14] + tb * a[14];
    out[14] += ta * b[7] + tb * a[7];
    t = a[7] * b[14] + a[14] * b[7];
    out[15] += 0.14867701f * t;

    ta = 0.28209479f * a[0] - 0.18022375f * a[6];
    tb = 0.28209479f * b[0] - 0.18022375f * b[6];
    out[8] += ta * b[8] + tb * a[8];
    t = a[8] * b[8];
    out[0] += 0.28209479f * t;
    out[6] -= 0.18022375f * t;

    ta = -0.09403160f * a[11];
    tb = -0.09403160f * b[11];
    out[8] += ta * b[9] + tb * a[9];
    out[9] += ta * b[8] + tb * a[8];
    t = a[8] * b[9] + a[9] * b[8];
    out[11] -= 0.09403160f * t;

    ta = -0.09403160f * a[15];
    tb = -0.09403160f * b[15];
    out[8] += ta * b[13] + tb * a[13];
    out[13] += ta * b[8] + tb * a[8];
    t = a[8] * b[13] + a[13] * b[8];
    out[15] -= 0.09403160f * t;

    ta = 0.18467439f * a[2] - 0.18806319f * a[12];
    tb = 0.18467439f * b[2] - 0.18806319f * b[12];
    out[8] += ta * b[14] + tb * a[14];
    out[14] += ta * b[8] + tb * a[8];
    t = a[8] * b[14] + a[14] * b[8];
    out[2] += 0.18467439f * t;
    out[12] -= 0.18806319f * t;

    ta = -0.21026104f * a[6] + 0.28209479f * a[0];
    tb = -0.21026104f * b[6] + 0.28209479f * b[0];
    out[9] += ta * b[9] + tb * a[9];
    t = a[9] * b[9];
    out[6] -= 0.21026104f * t;
    out[0] += 0.28209479f * t;

    ta = 0.28209479f * a[0];
    tb = 0.28209479f * b[0];
    out[10] += ta * b[10] + tb * a[10];
    t = a[10] * b[10];
    out[0] += 0.28209479f * t;

    ta = 0.28209479f * a[0] + 0.12615663f * a[6] - 0.14567312f * a[8];
    tb = 0.28209479f * b[0] + 0.12615663f * b[6] - 0.14567312f * b[8];
    out[11] += ta * b[11] + tb * a[11];
    t = a[11] * b[11];
    out[0] += 0.28209479f * t;
    out[6] += 0.12615663f * t;
    out[8] -= 0.14567312f * t;

    ta = 0.28209479f * a[0] + 0.16820885f * a[6];
    tb = 0.28209479f * b[0] + 0.16820885f * b[6];
    out[12] += ta * b[12] + tb * a[12];
    t = a[12] * b[12];
    out[0] += 0.28209479f * t;
    out[6] += 0.16820885f * t;

    ta =0.28209479f * a[0] + 0.14567312f * a[8] + 0.12615663f * a[6];
    tb =0.28209479f * b[0] + 0.14567312f * b[8] + 0.12615663f * b[6];
    out[13] += ta * b[13] + tb * a[13];
    t = a[13] * b[13];
    out[0] += 0.28209479f * t;
    out[8] += 0.14567312f * t;
    out[6] += 0.12615663f * t;

    ta = 0.28209479f * a[0];
    tb = 0.28209479f * b[0];
    out[14] += ta * b[14] + tb * a[14];
    t = a[14] * b[14];
    out[0] += 0.28209479f * t;

    ta = 0.28209479f * a[0] - 0.21026104f * a[6];
    tb = 0.28209479f * b[0] - 0.21026104f * b[6];
    out[15] += ta * b[15] + tb * a[15];
    t = a[15] * b[15];
    out[0] += 0.28209479f * t;
    out[6] -= 0.21026104f * t;

    return out;
}


// ---- D3DXSHRotate (Wine dlls/d3dx9_36/math.c) ----

float* TRT_GUEST_ABI dx_SHRotate(float *out, u32 order, const dx_mat *matrix, const float *in)
{
    float alpha, beta, gamma, sinb, temp[36], temp1[36];


    out[0] = in[0];

    if ((order > 6) || (order < 2))
        return out;

    if (order <= 3)
    {
        out[1] = matrix->m[1][1] * in[1] - matrix->m[2][1] * in[2] + matrix->m[0][1] * in[3];
        out[2] = -matrix->m[1][2] * in[1] + matrix->m[2][2] * in[2] - matrix->m[0][2] * in[3];
        out[3] = matrix->m[1][0] * in[1] - matrix->m[2][0] * in[2] + matrix->m[0][0] * in[3];

        if (order == 3)
        {
            float coeff[] =
            {
                matrix->m[1][0] * matrix->m[0][0], matrix->m[1][1] * matrix->m[0][1],
                matrix->m[1][1] * matrix->m[2][1], matrix->m[1][0] * matrix->m[2][0],
                matrix->m[2][0] * matrix->m[2][0], matrix->m[2][1] * matrix->m[2][1],
                matrix->m[0][0] * matrix->m[2][0], matrix->m[0][1] * matrix->m[2][1],
                matrix->m[0][1] * matrix->m[0][1], matrix->m[1][0] * matrix->m[1][0],
                matrix->m[1][1] * matrix->m[1][1], matrix->m[0][0] * matrix->m[0][0],
            };

            out[4] = (matrix->m[1][1] * matrix->m[0][0] + matrix->m[0][1] * matrix->m[1][0]) * in[4];
            out[4] -= (matrix->m[1][0] * matrix->m[2][1] + matrix->m[1][1] * matrix->m[2][0]) * in[5];
            out[4] += 1.7320508076f * matrix->m[2][0] * matrix->m[2][1] * in[6];
            out[4] -= (matrix->m[0][1] * matrix->m[2][0] + matrix->m[0][0] * matrix->m[2][1]) * in[7];
            out[4] += (matrix->m[0][0] * matrix->m[0][1] - matrix->m[1][0] * matrix->m[1][1]) * in[8];

            out[5] = (matrix->m[1][1] * matrix->m[2][2] + matrix->m[1][2] * matrix->m[2][1]) * in[5];
            out[5] -= (matrix->m[1][1] * matrix->m[0][2] + matrix->m[1][2] * matrix->m[0][1]) * in[4];
            out[5] -= 1.7320508076f * matrix->m[2][2] * matrix->m[2][1] * in[6];
            out[5] += (matrix->m[0][2] * matrix->m[2][1] + matrix->m[0][1] * matrix->m[2][2]) * in[7];
            out[5] -= (matrix->m[0][1] * matrix->m[0][2] - matrix->m[1][1] * matrix->m[1][2]) * in[8];

            out[6] = (matrix->m[2][2] * matrix->m[2][2] - 0.5f * (coeff[4] + coeff[5])) * in[6];
            out[6] -= (0.5773502692f * (coeff[0] + coeff[1]) - 1.1547005384f * matrix->m[1][2] * matrix->m[0][2]) * in[4];
            out[6] += (0.5773502692f * (coeff[2] + coeff[3]) - 1.1547005384f * matrix->m[1][2] * matrix->m[2][2]) * in[5];
            out[6] += (0.5773502692f * (coeff[6] + coeff[7]) - 1.1547005384f * matrix->m[0][2] * matrix->m[2][2]) * in[7];
            out[6] += (0.2886751347f * (coeff[9] - coeff[8] + coeff[10] - coeff[11]) - 0.5773502692f *
                  (matrix->m[1][2] * matrix->m[1][2] - matrix->m[0][2] * matrix->m[0][2])) * in[8];

            out[7] = (matrix->m[0][0] * matrix->m[2][2] + matrix->m[0][2] * matrix->m[2][0]) * in[7];
            out[7] -= (matrix->m[1][0] * matrix->m[0][2] + matrix->m[1][2] * matrix->m[0][0]) * in[4];
            out[7] += (matrix->m[1][0] * matrix->m[2][2] + matrix->m[1][2] * matrix->m[2][0]) * in[5];
            out[7] -= 1.7320508076f * matrix->m[2][2] * matrix->m[2][0] * in[6];
            out[7] -= (matrix->m[0][0] * matrix->m[0][2] - matrix->m[1][0] * matrix->m[1][2]) * in[8];

            out[8] = 0.5f * (coeff[11] - coeff[8] - coeff[9] + coeff[10]) * in[8];
            out[8] += (coeff[0] - coeff[1]) * in[4];
            out[8] += (coeff[2] - coeff[3]) * in[5];
            out[8] += 0.86602540f * (coeff[4] - coeff[5]) * in[6];
            out[8] += (coeff[7] - coeff[6]) * in[7];
        }

        return out;
    }

    if (fabsf(matrix->m[2][2]) != 1.0f)
    {
        sinb = sqrtf(1.0f - matrix->m[2][2] * matrix->m[2][2]);
        alpha = atan2f(matrix->m[2][1] / sinb, matrix->m[2][0] / sinb);
        beta = atan2f(sinb, matrix->m[2][2]);
        gamma = atan2f(matrix->m[1][2] / sinb, -matrix->m[0][2] / sinb);
    }
    else
    {
        alpha = atan2f(matrix->m[0][1], matrix->m[0][0]);
        beta = 0.0f;
        gamma = 0.0f;
    }

    dx_SHRotateZ(temp, order, gamma, in);
    dx_sh_rotate_x(temp1, order, 1.0f, temp);
    dx_SHRotateZ(temp, order, beta, temp1);
    dx_sh_rotate_x(temp1, order, -1.0f, temp);
    dx_SHRotateZ(out, order, alpha, temp1);

    return out;
}


// ---- D3DXSHRotateZ (Wine dlls/d3dx9_36/math.c) ----

float * TRT_GUEST_ABI dx_SHRotateZ(float *out, u32 order, float angle, const float *in)
{
    u32 i, sum = 0;
    float c[5], s[5];


    order = (order < 2 ? 2 : (order > 6 ? 6 : order));

    out[0] = in[0];

    for (i = 1; i < order; i++)
    {
        u32 j;

        c[i - 1] = cosf(i * angle);
        s[i - 1] = sinf(i * angle);
        sum += i * 2;

        out[sum - i] = c[i - 1] * in[sum - i];
        out[sum - i] += s[i - 1] * in[sum + i];
        for (j = i - 1; j > 0; j--)
        {
            out[sum - j] = 0.0f;
            out[sum - j] = c[j - 1] * in[sum - j];
            out[sum - j] += s[j - 1] * in[sum + j];
        }

        if (in == out)
            out[sum] = 0.0f;
        else
            out[sum] = in[sum];

        for (j = 1; j < i; j++)
        {
            out[sum + j] = 0.0f;
            out[sum + j] = -s[j - 1] * in[sum - j];
            out[sum + j] += c[j - 1] * in[sum + j];
        }
        out[sum + i] = -s[i - 1] * in[sum - i];
        out[sum + i] += c[i - 1] * in[sum + i];
    }

    return out;
}


// ---- D3DXSHScale (Wine dlls/d3dx9_36/math.c) ----

float* TRT_GUEST_ABI dx_SHScale(float *out, u32 order, const float *a, const float scale)
{
    u32 i;


    for (i = 0; i < order * order; i++)
        out[i] = a[i] * scale;

    return out;
}


// ---- D3DXIntersectTri (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_IntersectTri(const dx_vec3 *p0, const dx_vec3 *p1, const dx_vec3 *p2,
        const dx_vec3 *praypos, const dx_vec3 *praydir, float *pu, float *pv, float *pdist)
{
    dx_mat m;
    dx_vec4 vec;


    m.m[0][0] = p1->x - p0->x;
    m.m[1][0] = p2->x - p0->x;
    m.m[2][0] = -praydir->x;
    m.m[3][0] = 0.0f;
    m.m[0][1] = p1->y - p0->y;
    m.m[1][1] = p2->y - p0->y;
    m.m[2][1] = -praydir->y;
    m.m[3][1] = 0.0f;
    m.m[0][2] = p1->z - p0->z;
    m.m[1][2] = p2->z - p0->z;
    m.m[2][2] = -praydir->z;
    m.m[3][2] = 0.0f;
    m.m[0][3] = 0.0f;
    m.m[1][3] = 0.0f;
    m.m[2][3] = 0.0f;
    m.m[3][3] = 1.0f;

    vec.x = praypos->x - p0->x;
    vec.y = praypos->y - p0->y;
    vec.z = praypos->z - p0->z;
    vec.w = 0.0f;

    if ( dx_mat_inverse_checked(&m, NULL, &m) )
    {
        dx_Vec4Transform(&vec, &vec, &m);
        if ( (vec.x >= 0.0f) && (vec.y >= 0.0f) && (vec.x + vec.y <= 1.0f) && (vec.z >= 0.0f) )
        {
            if (pu) *pu = vec.x;
            if (pv) *pv = vec.y;
            if (pdist) *pdist = fabsf( vec.z );
            return 1;
        }
    }

    return 0;
}


// ---- D3DXSphereBoundProbe (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_SphereBoundProbe(const dx_vec3 *center, float radius,
        const dx_vec3 *ray_position, const dx_vec3 *ray_direction)
{
    dx_vec3 difference = {};
    float a, b, c, d;

    dx_vec3_subtract(&difference, ray_position, center);
    c = dx_vec3_lengthsq(&difference) - radius * radius;
    if (c < 0.0f)
        return 1;
    a = dx_vec3_lengthsq(ray_direction);
    b = dx_Vec3Dot(&difference, ray_direction);
    d = b * b - a * c;

    return d >= 0.0f && (b <= 0.0f || d > b * b);
}


// ---- D3DXBoxBoundProbe (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_BoxBoundProbe(const dx_vec3 *pmin, const dx_vec3 *pmax,
        const dx_vec3 *prayposition, const dx_vec3 *praydirection)
{
    float div, tmin, tmax, tymin, tymax, tzmin, tzmax;

    div = 1.0f / praydirection->x;
    if ( div >= 0.0f )
    {
        tmin = ( pmin->x - prayposition->x ) * div;
        tmax = ( pmax->x - prayposition->x ) * div;
    }
    else
    {
        tmin = ( pmax->x - prayposition->x ) * div;
        tmax = ( pmin->x - prayposition->x ) * div;
    }

    if ( tmax < 0.0f ) return 0;

    div = 1.0f / praydirection->y;
    if ( div >= 0.0f )
    {
        tymin = ( pmin->y - prayposition->y ) * div;
        tymax = ( pmax->y - prayposition->y ) * div;
    }
    else
    {
        tymin = ( pmax->y - prayposition->y ) * div;
        tymax = ( pmin->y - prayposition->y ) * div;
    }

    if ( ( tymax < 0.0f ) || ( tmin > tymax ) || ( tymin > tmax ) ) return 0;

    if ( tymin > tmin ) tmin = tymin;
    if ( tymax < tmax ) tmax = tymax;

    div = 1.0f / praydirection->z;
    if ( div >= 0.0f )
    {
        tzmin = ( pmin->z - prayposition->z ) * div;
        tzmax = ( pmax->z - prayposition->z ) * div;
    }
    else
    {
        tzmin = ( pmax->z - prayposition->z ) * div;
        tzmax = ( pmin->z - prayposition->z ) * div;
    }

    if ( (tzmax < 0.0f ) || ( tmin > tzmax ) || ( tzmin > tmax ) ) return 0;

    return 1;
}


// ---- D3DXComputeBoundingBox (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_ComputeBoundingBox(const dx_vec3 *pfirstposition,
        u32 numvertices, u32 dwstride, dx_vec3 *pmin, dx_vec3 *pmax)
{
    dx_vec3 vec;
    unsigned int i;

    if( !pfirstposition || !pmin || !pmax ) return (int)0x8876086cu;

    *pmin = *pfirstposition;
    *pmax = *pmin;

    for(i=0; i<numvertices; i++)
    {
        vec = *( (const dx_vec3*)((const char*)pfirstposition + dwstride * i) );

        if ( vec.x < pmin->x ) pmin->x = vec.x;
        if ( vec.x > pmax->x ) pmax->x = vec.x;

        if ( vec.y < pmin->y ) pmin->y = vec.y;
        if ( vec.y > pmax->y ) pmax->y = vec.y;

        if ( vec.z < pmin->z ) pmin->z = vec.z;
        if ( vec.z > pmax->z ) pmax->z = vec.z;
    }

    return 0;
}


// ---- D3DXComputeBoundingSphere (Wine dlls/d3dx9_36/math.c) ----

int TRT_GUEST_ABI dx_ComputeBoundingSphere(const dx_vec3 *pfirstposition,
        u32 numvertices, u32 dwstride, dx_vec3 *pcenter, float *pradius)
{
    dx_vec3 temp;
    float d;
    unsigned int i;

    if( !pfirstposition || !pcenter || !pradius ) return (int)0x8876086cu;

    temp.x = 0.0f;
    temp.y = 0.0f;
    temp.z = 0.0f;
    *pradius = 0.0f;

    for(i=0; i<numvertices; i++)
        dx_vec3_add(&temp, &temp, (const dx_vec3*)((const char*)pfirstposition + dwstride * i));

    dx_vec3_scale(pcenter, &temp, 1.0f / numvertices);

    for(i=0; i<numvertices; i++)
    {
        d = dx_Vec3Length(dx_vec3_subtract(&temp, (const dx_vec3*)((const char*)pfirstposition + dwstride * i), pcenter));
        if ( d > *pradius ) *pradius = d;
    }
    return 0;
}



}  // extern "C"
