// bridge_d3dx9_mesh.cpp -- D3DX9 mesh / skinning / X-file / animation.
//
// Ported/adapted from Wine 12.0-rc1 (commit 42c95e6,
// https://github.com/wine-mirror/wine)
//   dlls/d3dx9_36/mesh.c      (ID3DXMesh, shapes, normals/tangents,
//                               optimize/weld/clean/valid/intersect, .x load)
//   dlls/d3dx9_36/skin.c      (ID3DXSkinInfo)
//   dlls/d3dx9_36/xfile.c     (ID3DXFile family; Wine delegates parsing to
//                               d3dxof, Tiramisu parses text+binary .x here)
//   dlls/d3dx9_36/animation.c (keyframed sets, animation controller,
//                               mesh hierarchy loading)
//   include/d3dx9mesh.h, d3dx9anim.h, d3dx9xof.h, d3dx9shape.h (layouts,
//                               SDK vtable order, signatures, error codes)
//
// Tiramisu adaptation: meshes are CPU-backed (real vertex/index/attribute
// arrays in the exact FVF/declaration layout the guest asked for) and are
// uploaded through the guest device's own COM vtable
// (CreateVertexBuffer/CreateIndexBuffer/Lock/DrawIndexedPrimitive) the
// first time a buffer or a draw is requested, so the d3d9 bridge and its
// host hooks see ordinary D3D9 work. File reads go through the bridge VFS
// helpers, resources through the .rsrc surface, ID3DXBuffer uses the shared
// g_dxbuf_vtbl layout from bridge_d3dx9.cpp.
//
// Honest limitations (documented, never faked):
//  - Compressed .x (tzip/bzip) is rejected with D3DXERR_INVALIDDATA; text
//    and uncompressed binary .x are parsed for real.
//  - D3DXCreateTeapot: Wine's is a sphere placeholder. This generates real
//    teapot geometry (lathe body/lid + swept spout/handle tubes), but it is
//    not the SDK's exact Utah Bezier-patch tessellation, so vertex counts
//    differ from native d3dx9_43.
//  - ID3DXKeyframedAnimationSet::Compress writes a lossless serialization
//    of the keys; the SDK compressed format is undocumented and
//    D3DXCreateCompressedAnimationSet is not in this family.
//  - ID3DXFile save objects write text .x with raw data as DWORD lists
//    (template member names are not reconstructed).
//  - Tangent-frame partial/singular/normal edge thresholds are accepted
//    but not used for SDK-style chart splitting; tangents are averaged
//    per existing vertex. Hierarchy user-data callbacks are not invoked,
//    effect-instance defaults are not parsed, and skin
//    GetMaxFaceInfluences assumes a 16-bit index buffer.
//
// SPDX-License-Identifier: LGPL-2.1-or-later (Wine portions)

#include "trt.h"
#include "bridge_res.h"
#include "bridge_d3d9.h"
#include "bridge_d3dx9_mesh.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

extern "C" {
extern const void* g_dxbuf_vtbl[5];
u8* read_guest_file_utf8(const char* path, u32* size);
u8* read_guest_file_utf16(const u16* path, u32* size);
}  // extern "C"

namespace {

constexpr int S_OK_ = 0;
constexpr int E_FAIL_ = (int)0x80004005u;
constexpr int E_INVALIDARG_ = (int)0x80070057u;
constexpr int E_OUTOFMEMORY_ = (int)0x8007000eu;
constexpr int E_NOINTERFACE_ = (int)0x80004002u;
constexpr int D3DERR_INVALIDCALL_ = (int)0x8876086cu;
constexpr int D3DXERR_INVALIDDATA_ = (int)0x88760b59u;
constexpr int D3DXERR_INVALIDMESH_ = (int)0x88760b5cu;
constexpr u32 UNUSED32_ = 0xffffffffu;
constexpr double PI_ = 3.14159265358979323846;

// D3DXMESH options / D3DXMESHOPT
constexpr u32 MESH_32BIT = 0x001;
constexpr u32 MESH_MANAGED = 0x220;
constexpr u32 OPT_COMPACT = 0x01000000u;
constexpr u32 OPT_ATTRSORT = 0x02000000u;
constexpr u32 OPT_VERTEXCACHE = 0x04000000u;
constexpr u32 OPT_STRIPREORDER = 0x08000000u;
constexpr u32 OPT_IGNOREVERTS = 0x10000000u;

// D3DDECLUSAGE
constexpr u8 USG_POSITION = 0, USG_BLENDWEIGHT = 1, USG_BLENDINDICES = 2,
             USG_NORMAL = 3, USG_PSIZE = 4, USG_TEXCOORD = 5,
             USG_TANGENT = 6, USG_BINORMAL = 7, USG_TESSFACTOR = 8,
             USG_POSITIONT = 9, USG_COLOR = 10;
// D3DDECLTYPE
constexpr u8 TY_FLOAT1 = 0, TY_FLOAT2 = 1, TY_FLOAT3 = 2, TY_FLOAT4 = 3,
             TY_D3DCOLOR = 4, TY_UBYTE4 = 5, TY_UNUSED = 17;

struct Guid {
  u32 d1;
  u16 d2, d3;
  u8 d4[8];
};
bool guid_eq(const void* a, const Guid& b) {
  return a && memcmp(a, &b, 16) == 0;
}
const Guid kIUnknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
const Guid kBaseMesh = {0x7ed943dd, 0x52e8, 0x40b5,
                        {0xa8, 0xd8, 0x76, 0x68, 0x5c, 0x40, 0x63, 0x30}};
const Guid kMesh = {0x4020e5c2, 0x1403, 0x4929,
                    {0x88, 0x3f, 0xe2, 0xe8, 0x49, 0xfa, 0xc1, 0x95}};
const Guid kSkin = {0x11eaa540, 0xf9a6, 0x4d49,
                    {0xae, 0x6a, 0xe1, 0x92, 0x21, 0xf7, 0x0c, 0xc4}};
const Guid kAnimSet = {0x698cfb3f, 0x9289, 0x4d95,
                       {0x9a, 0x57, 0x33, 0xa9, 0x4b, 0x5a, 0x65, 0xf9}};
const Guid kKeySet = {0xfa4e8e3a, 0x9786, 0x407d,
                      {0x8b, 0x4c, 0x59, 0x95, 0x89, 0x37, 0x64, 0xaf}};
const Guid kController = {0xac8948ec, 0xf86d, 0x43e2,
                          {0x96, 0xde, 0x31, 0xfc, 0x35, 0xf9, 0x6d, 0x9e}};

// D3DVERTEXELEMENT9 (8 bytes)
struct DeclElem {
  u16 stream, offset;
  u8 type, method, usage, usage_index;
};
struct AttrRange {  // D3DXATTRIBUTERANGE
  u32 attrib_id, face_start, face_count, vertex_start, vertex_count;
};
struct Vec3 {
  float x, y, z;
};
struct Quat {
  float x, y, z, w;
};

Vec3 v3(float x, float y, float z) { return Vec3{x, y, z}; }
Vec3 vadd(Vec3 a, Vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
Vec3 vsub(Vec3 a, Vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
Vec3 vmul(Vec3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
float vdot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 vcross(Vec3 a, Vec3 b) {
  return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z,
            a.x * b.y - a.y * b.x);
}
float vlen(Vec3 a) { return sqrtf(vdot(a, a)); }
Vec3 vnorm(Vec3 a) {
  float l = vlen(a);
  return l > 1e-20f ? vmul(a, 1.0f / l) : v3(0, 0, 0);
}

// ID3DXBuffer: shared layout from bridge_d3dx9.cpp (vtbl, ref, bytes, data)
void* make_buffer(const void* data, u32 bytes) {
  u8* b = (u8*)malloc(16 + (bytes ? bytes : 1));
  if (!b) return nullptr;
  *(const void**)b = g_dxbuf_vtbl;
  *(u32*)(b + 8) = 1;
  *(u32*)(b + 12) = bytes;
  if (bytes) {
    if (data)
      memcpy(b + 16, data, bytes);
    else
      memset(b + 16, 0, bytes);
  }
  return b;
}
u8* buffer_data(void* b) { return (u8*)b + 16; }

u32 decl_type_size(u8 t) {
  switch (t) {
    case 0: return 4;            // FLOAT1
    case 1: return 8;            // FLOAT2
    case 2: return 12;           // FLOAT3
    case 3: return 16;           // FLOAT4
    case 4: case 5: return 4;    // D3DCOLOR / UBYTE4
    case 6: return 4;            // SHORT2
    case 7: return 8;            // SHORT4
    case 8: return 4;            // UBYTE4N
    case 9: case 11: return 4;   // SHORT2N / USHORT2N
    case 10: case 12: return 8;  // SHORT4N / USHORT4N
    case 13: case 14: return 4;  // UDEC3 / DEC3N
    case 15: return 4;           // FLOAT16_2
    case 16: return 8;           // FLOAT16_4
    default: return 0;
  }
}

// FVF -> declaration (Wine d3dx_helpers / D3DXDeclaratorFromFVF order:
// position, blend weights/indices, normal, psize, diffuse, specular,
// texcoords). Returns false for an FVF with no position / bad tex count.
bool decl_from_fvf(u32 fvf, std::vector<DeclElem>* out) {
  out->clear();
  u32 off = 0;
  auto push = [&](u8 type, u8 usage, u8 idx) {
    DeclElem e{0, (u16)off, type, 0, usage, idx};
    out->push_back(e);
    off += decl_type_size(type);
  };
  const u32 pos = fvf & 0x400eu;
  int betas = 0;
  if (pos == 0x0002) {
    push(TY_FLOAT3, USG_POSITION, 0);
  } else if (pos == 0x4002) {
    push(TY_FLOAT4, USG_POSITION, 0);
  } else if (pos == 0x0004) {
    push(TY_FLOAT4, USG_POSITIONT, 0);
  } else if (pos >= 0x0006 && pos <= 0x000e && !(pos & 1)) {
    betas = (int)((pos - 0x0006) / 2) + 1;  // XYZB1..XYZB5
    push(TY_FLOAT3, USG_POSITION, 0);
  } else {
    return false;
  }
  if (betas) {
    const bool last_idx = (fvf & 0x1000u) || (fvf & 0x8000u);
    const int weights = last_idx ? betas - 1 : betas;
    if (weights > 0) push((u8)(TY_FLOAT1 + weights - 1), USG_BLENDWEIGHT, 0);
    if (last_idx) push((fvf & 0x1000u) ? TY_UBYTE4 : TY_D3DCOLOR,
                       USG_BLENDINDICES, 0);
  }
  if (fvf & 0x0010u) push(TY_FLOAT3, USG_NORMAL, 0);
  if (fvf & 0x0020u) push(TY_FLOAT1, USG_PSIZE, 0);
  if (fvf & 0x0040u) push(TY_D3DCOLOR, USG_COLOR, 0);
  if (fvf & 0x0080u) push(TY_D3DCOLOR, USG_COLOR, 1);
  const u32 tex = (fvf & 0x0f00u) >> 8;
  if (tex > 8) return false;
  for (u32 i = 0; i < tex; ++i) {
    const u32 fmt = (fvf >> (16 + i * 2)) & 3u;
    // TEXTUREFORMAT2=0, 3=1, 4=2, 1=3
    const u8 t = fmt == 0 ? TY_FLOAT2 : fmt == 1 ? TY_FLOAT3
                                        : fmt == 2 ? TY_FLOAT4 : TY_FLOAT1;
    push(t, USG_TEXCOORD, (u8)i);
  }
  return true;
}

// Declaration -> FVF when representable, else 0 (D3DXFVFFromDeclarator).
u32 fvf_from_decl(const std::vector<DeclElem>& d) {
  u32 fvf = 0;
  u32 tex = 0;
  int betas = 0;
  bool last_ubyte = false, last_color = false;
  for (const DeclElem& e : d) {
    if (e.stream != 0) return 0;
    switch (e.usage) {
      case USG_POSITION:
        fvf |= e.type == TY_FLOAT4 ? 0x4002u : 0x0002u;
        break;
      case USG_POSITIONT: fvf |= 0x0004u; break;
      case USG_BLENDWEIGHT: betas += (int)e.type + 1; break;
      case USG_BLENDINDICES:
        betas += 1;
        if (e.type == TY_UBYTE4) last_ubyte = true; else last_color = true;
        break;
      case USG_NORMAL: fvf |= 0x0010u; break;
      case USG_PSIZE: fvf |= 0x0020u; break;
      case USG_COLOR: fvf |= e.usage_index ? 0x0080u : 0x0040u; break;
      case USG_TEXCOORD: {
        if (e.usage_index >= 8) return 0;
        if (tex < (u32)e.usage_index + 1) tex = e.usage_index + 1;
        const u32 fmt = e.type == TY_FLOAT2 ? 0 : e.type == TY_FLOAT3 ? 1
                                                  : e.type == TY_FLOAT4 ? 2 : 3;
        fvf |= fmt << (16 + e.usage_index * 2);
        break;
      }
      default: return 0;  // tangent/binormal/... have no FVF form
    }
  }
  if (betas) {
    if (betas > 5 || (fvf & 0x400eu) != 0x0002u) return 0;
    fvf = (fvf & ~0x400eu) | (u32)(0x0006 + (betas - 1) * 2);
    if (last_ubyte) fvf |= 0x1000u;
    if (last_color) fvf |= 0x8000u;
  }
  fvf |= tex << 8;
  return fvf;
}

u32 decl_stride(const std::vector<DeclElem>& d) {
  u32 s = 0;
  for (const DeclElem& e : d)
    if (e.stream == 0) {
      const u32 end = e.offset + decl_type_size(e.type);
      if (end > s) s = end;
    }
  return s;
}
const DeclElem* find_elem(const std::vector<DeclElem>& d, u8 usage, u8 idx) {
  for (const DeclElem& e : d)
    if (e.usage == usage && e.usage_index == idx) return &e;
  return nullptr;
}
bool parse_decl(const void* p, std::vector<DeclElem>* out) {
  if (!p) return false;
  out->clear();
  const DeclElem* e = (const DeclElem*)p;
  for (int i = 0; i < 64; ++i, ++e) {
    if (e->stream == 0xff && e->type == TY_UNUSED) return !out->empty();
    if (decl_type_size(e->type) == 0) return false;
    out->push_back(*e);
  }
  return false;
}
void write_decl(const std::vector<DeclElem>& d, void* p) {
  DeclElem* e = (DeclElem*)p;
  for (size_t i = 0; i < d.size(); ++i) e[i] = d[i];
  e[d.size()] = DeclElem{0xff, 0, TY_UNUSED, 0, 0, 0};
}

// ------------------------------------------------------------------ mesh --
struct Mesh {
  const void* vtbl;
  u32 ref = 1;
  u32 magic = 0x4d455348u;  // 'MESH'
  void* device = nullptr;
  u32 options = 0;
  u32 fvf = 0;
  std::vector<DeclElem> decl;
  u32 stride = 0;
  u32 nverts = 0, nfaces = 0;
  std::vector<u8> verts;    // nverts * stride
  std::vector<u8> indices;  // nfaces*3 * (32BIT?4:2)
  std::vector<u32> attrs;   // nfaces
  std::vector<AttrRange> table;
  bool table_set = false;
  void* vb = nullptr;   // device buffers, created lazily
  void* ib = nullptr;
  void* vdecl = nullptr;
  bool dirty = true;
};
extern const void* g_mesh_vtbl[29];

Mesh* as_mesh(void* p) {
  Mesh* m = (Mesh*)p;
  return (m && m->magic == 0x4d455348u) ? m : nullptr;
}
u32 midx(const Mesh* m, u32 i) {
  if (m->options & MESH_32BIT) {
    u32 v;
    memcpy(&v, m->indices.data() + (size_t)i * 4, 4);
    return v;
  }
  u16 v;
  memcpy(&v, m->indices.data() + (size_t)i * 2, 2);
  return v;
}
void msetidx(Mesh* m, u32 i, u32 v) {
  if (m->options & MESH_32BIT)
    memcpy(m->indices.data() + (size_t)i * 4, &v, 4);
  else {
    u16 w = (u16)v;
    memcpy(m->indices.data() + (size_t)i * 2, &w, 2);
  }
  m->dirty = true;
}
u8* mvert(Mesh* m, u32 i) { return m->verts.data() + (size_t)i * m->stride; }
const u8* mvertc(const Mesh* m, u32 i) {
  return m->verts.data() + (size_t)i * m->stride;
}
bool mesh_pos_off(const Mesh* m, u32* off) {
  const DeclElem* e = find_elem(m->decl, USG_POSITION, 0);
  if (!e) e = find_elem(m->decl, USG_POSITIONT, 0);
  if (!e) return false;
  *off = e->offset;
  return true;
}
Vec3 mesh_pos(const Mesh* m, u32 i) {
  u32 off = 0;
  mesh_pos_off(m, &off);
  Vec3 v{0, 0, 0};
  memcpy(&v, mvertc(m, i) + off, 12);
  return v;
}

Mesh* mesh_new(void* device, u32 options, u32 fvf,
               const std::vector<DeclElem>& decl, u32 nfaces, u32 nverts) {
  if (nverts > 0x7fffffffu || nfaces > 0x3fffffffu) return nullptr;
  if (!(options & MESH_32BIT) && nverts > 65535) options |= MESH_32BIT;
  Mesh* m = new Mesh();
  m->vtbl = g_mesh_vtbl;
  m->device = device;
  m->options = options;
  m->decl = decl;
  m->fvf = fvf ? fvf : fvf_from_decl(decl);
  m->stride = decl_stride(decl);
  m->nverts = nverts;
  m->nfaces = nfaces;
  m->verts.assign((size_t)nverts * m->stride, 0);
  m->indices.assign((size_t)nfaces * 3 * ((options & MESH_32BIT) ? 4 : 2), 0);
  m->attrs.assign(nfaces, 0);
  return m;
}
Mesh* mesh_clone_layout(const Mesh* src, u32 options,
                        const std::vector<DeclElem>& decl, u32 fvf,
                        void* device) {
  Mesh* m = mesh_new(device ? device : src->device, options, fvf, decl,
                     src->nfaces, src->nverts);
  if (!m) return nullptr;
  // copy every element present in both layouts (by usage/index, clamped
  // to the smaller element size); new elements stay zero, as in Wine.
  for (const DeclElem& de : decl) {
    const DeclElem* se = find_elem(src->decl, de.usage, de.usage_index);
    if (!se) continue;
    const u32 n = std::min(decl_type_size(de.type), decl_type_size(se->type));
    for (u32 i = 0; i < src->nverts; ++i)
      memcpy(mvert(m, i) + de.offset, mvertc(src, i) + se->offset, n);
  }
  for (u32 i = 0; i < src->nfaces * 3; ++i) msetidx(m, i, midx(src, i));
  m->attrs = src->attrs;
  return m;
}
Mesh* mesh_copy(const Mesh* src) {
  return mesh_clone_layout(src, src->options, src->decl, src->fvf, nullptr);
}

// Adjacency: for each face edge (v[e], v[(e+1)%3]) the neighbouring face
// sharing the reversed edge, or UNUSED32. Point reps let distinct vertices
// at one position count as one (Wine mesh_generate_adjacency).
void compute_adjacency(const Mesh* m, const u32* point_reps, u32* adj) {
  auto rep = [&](u32 v) { return point_reps ? point_reps[v] : v; };
  std::map<std::pair<u32, u32>, u32> edges;  // directed edge -> face
  for (u32 f = 0; f < m->nfaces; ++f)
    for (u32 e = 0; e < 3; ++e) {
      u32 a = rep(midx(m, f * 3 + e)), b = rep(midx(m, f * 3 + (e + 1) % 3));
      if (a != b) edges.emplace(std::make_pair(a, b), f);
    }
  for (u32 f = 0; f < m->nfaces; ++f)
    for (u32 e = 0; e < 3; ++e) {
      u32 a = rep(midx(m, f * 3 + e)), b = rep(midx(m, f * 3 + (e + 1) % 3));
      auto it = edges.find(std::make_pair(b, a));
      adj[f * 3 + e] =
          (it != edges.end() && it->second != f) ? it->second : UNUSED32_;
    }
}
std::vector<u32> position_point_reps(const Mesh* m, float epsilon) {
  std::vector<u32> reps(m->nverts);
  for (u32 i = 0; i < m->nverts; ++i) reps[i] = i;
  // sort by x so the epsilon scan stays local
  std::vector<u32> order(m->nverts);
  for (u32 i = 0; i < m->nverts; ++i) order[i] = i;
  std::sort(order.begin(), order.end(), [&](u32 a, u32 b) {
    return mesh_pos(m, a).x < mesh_pos(m, b).x;
  });
  for (size_t i = 0; i < order.size(); ++i) {
    if (reps[order[i]] != order[i]) continue;
    const Vec3 p = mesh_pos(m, order[i]);
    for (size_t j = i + 1; j < order.size(); ++j) {
      const Vec3 q = mesh_pos(m, order[j]);
      if (q.x - p.x > epsilon) break;
      if (reps[order[j]] == order[j] && fabsf(q.y - p.y) <= epsilon &&
          fabsf(q.z - p.z) <= epsilon)
        reps[order[j]] = order[i];
    }
  }
  return reps;
}
std::vector<AttrRange> build_attr_table(const Mesh* m) {
  std::vector<AttrRange> t;
  for (u32 f = 0; f < m->nfaces;) {
    u32 g = f;
    while (g < m->nfaces && m->attrs[g] == m->attrs[f]) ++g;
    u32 vmin = UNUSED32_, vmax = 0;
    for (u32 i = f * 3; i < g * 3; ++i) {
      vmin = std::min(vmin, midx(m, i));
      vmax = std::max(vmax, midx(m, i));
    }
    t.push_back(AttrRange{m->attrs[f], f, g - f, vmin == UNUSED32_ ? 0 : vmin,
                          vmin == UNUSED32_ ? 0 : vmax - vmin + 1});
    f = g;
  }
  return t;
}

// ---- device COM calls (IDirect3DDevice9 slots, bridge_d3d9.cpp) ----
// 26 CreateVertexBuffer 27 CreateIndexBuffer 82 DrawIndexedPrimitive
// 86 CreateVertexDeclaration 87 SetVertexDeclaration 89 SetFVF
// 100 SetStreamSource 104 SetIndices ; buffer Lock=11 Unlock=12
bool device_usable(void* d) { return (uintptr_t)d > 0x10000u; }
void** vtbl_of(void* o) { return *(void***)o; }
template <typename F>
F com_fn(void* o, int slot) {
  return (F)vtbl_of(o)[slot];
}
void com_addref(void* o) {
  if (device_usable(o))
    com_fn<u32 (TRT_GUEST_ABI*)(void*)>(o, 1)(o);
}
void com_release(void* o) {
  if (device_usable(o))
    com_fn<u32 (TRT_GUEST_ABI*)(void*)>(o, 2)(o);
}
int mesh_upload(Mesh* m) {
  if (!device_usable(m->device)) return D3DERR_INVALIDCALL_;
  void* d = m->device;
  if (!m->vb) {
    auto fn = com_fn<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, void**,
                                           void**)>(d, 26);
    int hr = fn(d, m->nverts * m->stride, 0, m->fvf, 1 /*MANAGED*/, &m->vb,
                nullptr);
    if (hr < 0 || !m->vb) return hr < 0 ? hr : E_FAIL_;
    m->dirty = true;
  }
  if (!m->ib) {
    auto fn = com_fn<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, void**,
                                           void**)>(d, 27);
    const u32 fmt = (m->options & MESH_32BIT) ? 102u : 101u;  // INDEX32/16
    int hr = fn(d, (u32)m->indices.size(), 0, fmt, 1, &m->ib, nullptr);
    if (hr < 0 || !m->ib) return hr < 0 ? hr : E_FAIL_;
    m->dirty = true;
  }
  if (m->dirty) {
    for (int which = 0; which < 2; ++which) {
      void* buf = which ? m->ib : m->vb;
      const u8* src = which ? m->indices.data() : m->verts.data();
      const size_t n = which ? m->indices.size() : m->verts.size();
      void* p = nullptr;
      auto lock =
          com_fn<int (TRT_GUEST_ABI*)(void*, u32, u32, void**, u32)>(buf, 11);
      if (lock(buf, 0, 0, &p, 0) < 0 || !p) return E_FAIL_;
      memcpy(p, src, n);
      com_fn<int (TRT_GUEST_ABI*)(void*)>(buf, 12)(buf);
    }
    m->dirty = false;
  }
  return S_OK_;
}

// Vertex-cache face order (real greedy cache walk; Wine's D3DXOptimizeFaces
// is a reverse-order semi-stub). Returns order[new] = old face. When attrs
// is given, faces stay grouped by attribute in ascending attribute order.
std::vector<u32> cache_face_order(const std::vector<u32>& idx, u32 nfaces,
                                  u32 nverts, const u32* attrs) {
  std::vector<std::vector<u32>> vert_faces(nverts);
  for (u32 f = 0; f < nfaces; ++f)
    for (u32 e = 0; e < 3; ++e)
      if (idx[f * 3 + e] < nverts) vert_faces[idx[f * 3 + e]].push_back(f);
  std::vector<u32> groups;
  if (attrs) {
    groups.assign(attrs, attrs + nfaces);
    std::sort(groups.begin(), groups.end());
    groups.erase(std::unique(groups.begin(), groups.end()), groups.end());
  } else {
    groups.push_back(0);
  }
  std::vector<char> done(nfaces, 0);
  std::vector<u32> order;
  order.reserve(nfaces);
  const u32 kCache = 32;
  for (u32 g : groups) {
    std::vector<u32> cache;  // FIFO of recent vertices
    std::vector<int> in_cache(nverts, 0);
    u32 remaining = 0;
    for (u32 f = 0; f < nfaces; ++f)
      if (!attrs || attrs[f] == g) ++remaining;
    while (remaining) {
      u32 best = UNUSED32_;
      int best_score = -1;
      // candidates: faces touching the cache, else first remaining face
      auto consider = [&](u32 f) {
        if (done[f] || (attrs && attrs[f] != g)) return;
        int score = 0;
        for (u32 e = 0; e < 3; ++e)
          if (idx[f * 3 + e] < nverts && in_cache[idx[f * 3 + e]]) ++score;
        if (score > best_score || (score == best_score && f < best)) {
          best_score = score;
          best = f;
        }
      };
      for (u32 v : cache)
        for (u32 f : vert_faces[v]) consider(f);
      if (best == UNUSED32_)
        for (u32 f = 0; f < nfaces && best == UNUSED32_; ++f)
          if (!done[f] && (!attrs || attrs[f] == g)) best = f;
      done[best] = 1;
      --remaining;
      order.push_back(best);
      for (u32 e = 0; e < 3; ++e) {
        const u32 v = idx[best * 3 + e];
        if (v >= nverts || in_cache[v]) continue;
        cache.push_back(v);
        in_cache[v] = 1;
        if (cache.size() > kCache) {
          in_cache[cache[0]] = 0;
          cache.erase(cache.begin());
        }
      }
    }
  }
  return order;
}
// order[new] = old vertex, by first use; unused vertices keep order at end
std::vector<u32> first_use_vertex_order(const std::vector<u32>& idx,
                                        u32 nverts) {
  std::vector<char> seen(nverts, 0);
  std::vector<u32> order;
  for (u32 v : idx)
    if (v < nverts && !seen[v]) {
      seen[v] = 1;
      order.push_back(v);
    }
  for (u32 v = 0; v < nverts; ++v)
    if (!seen[v]) order.push_back(v);
  return order;
}
std::vector<u32> mesh_indices_u32(const Mesh* m) {
  std::vector<u32> v(m->nfaces * 3);
  for (size_t i = 0; i < v.size(); ++i) v[i] = midx(m, (u32)i);
  return v;
}
// Apply face/vertex orders in place; optionally drop unused vertices.
void mesh_reorder(Mesh* m, const std::vector<u32>& face_order,
                  const std::vector<u32>& vert_order, bool compact,
                  std::vector<u32>* vert_remap_out) {
  const std::vector<u32> old_idx = mesh_indices_u32(m);
  const std::vector<u32> old_attrs = m->attrs;
  const std::vector<u8> old_verts = m->verts;
  std::vector<char> used(m->nverts, 0);
  for (u32 v : old_idx)
    if (v < m->nverts) used[v] = 1;
  std::vector<u32> kept;
  for (u32 v : vert_order)
    if (!compact || used[v]) kept.push_back(v);
  if (kept.empty() && m->nverts) kept.push_back(vert_order[0]);
  std::vector<u32> new_of(m->nverts, UNUSED32_);
  for (u32 i = 0; i < kept.size(); ++i) new_of[kept[i]] = i;
  m->nverts = (u32)kept.size();
  m->verts.assign((size_t)m->nverts * m->stride, 0);
  for (u32 i = 0; i < m->nverts; ++i)
    memcpy(mvert(m, i), old_verts.data() + (size_t)kept[i] * m->stride,
           m->stride);
  for (u32 f = 0; f < m->nfaces; ++f) {
    const u32 of = face_order[f];
    m->attrs[f] = old_attrs[of];
    for (u32 e = 0; e < 3; ++e) {
      const u32 ov = old_idx[of * 3 + e];
      msetidx(m, f * 3 + e, ov < new_of.size() && new_of[ov] != UNUSED32_
                                ? new_of[ov]
                                : 0);
    }
  }
  m->table_set = false;
  m->dirty = true;
  if (vert_remap_out) *vert_remap_out = kept;
}
int mesh_optimize_common(Mesh* m, u32 flags, const u32* /*adj_in*/,
                         u32* adj_out, u32* face_remap, void** vertex_remap) {
  const std::vector<u32> idx = mesh_indices_u32(m);
  std::vector<u32> face_order(m->nfaces);
  for (u32 i = 0; i < m->nfaces; ++i) face_order[i] = i;
  if (flags & (OPT_ATTRSORT | OPT_VERTEXCACHE | OPT_STRIPREORDER)) {
    if (flags & (OPT_VERTEXCACHE | OPT_STRIPREORDER)) {
      face_order = cache_face_order(
          idx, m->nfaces, m->nverts,
          (flags & OPT_ATTRSORT) ? m->attrs.data() : nullptr);
    } else {
      std::stable_sort(face_order.begin(), face_order.end(),
                       [&](u32 a, u32 b) { return m->attrs[a] < m->attrs[b]; });
    }
  }
  std::vector<u32> vert_order(m->nverts);
  for (u32 i = 0; i < m->nverts; ++i) vert_order[i] = i;
  if ((flags & (OPT_VERTEXCACHE | OPT_STRIPREORDER)) &&
      !(flags & OPT_IGNOREVERTS)) {
    std::vector<u32> reordered;
    for (u32 f : face_order)
      for (u32 e = 0; e < 3; ++e) reordered.push_back(idx[f * 3 + e]);
    vert_order = first_use_vertex_order(reordered, m->nverts);
  }
  std::vector<u32> kept;
  mesh_reorder(m, face_order, vert_order, (flags & OPT_COMPACT) != 0, &kept);
  if (face_remap)
    for (u32 i = 0; i < m->nfaces; ++i) face_remap[i] = face_order[i];
  if (vertex_remap) {
    *vertex_remap = make_buffer(kept.data(), (u32)kept.size() * 4);
    if (!*vertex_remap) return E_OUTOFMEMORY_;
  }
  if (adj_out) compute_adjacency(m, nullptr, adj_out);
  return S_OK_;
}

// ---- ID3DXMesh vtable (SDK order, 29 slots) ----
int TRT_GUEST_ABI mesh_QI(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!guid_eq(iid, kIUnknown) && !guid_eq(iid, kBaseMesh) &&
      !guid_eq(iid, kMesh))
    return E_NOINTERFACE_;
  ++((Mesh*)self)->ref;
  *out = self;
  return S_OK_;
}
u32 TRT_GUEST_ABI mesh_AR(void* self) { return ++((Mesh*)self)->ref; }
u32 TRT_GUEST_ABI mesh_Rel(void* self) {
  Mesh* m = (Mesh*)self;
  if (--m->ref) return m->ref;
  com_release(m->vb);
  com_release(m->ib);
  com_release(m->vdecl);
  delete m;
  return 0;
}
int TRT_GUEST_ABI mesh_DrawSubset(void* self, u32 attrib_id) {
  Mesh* m = (Mesh*)self;
  const int hr = mesh_upload(m);
  if (hr < 0) return hr;
  void* d = m->device;
  if (m->fvf) {
    com_fn<int (TRT_GUEST_ABI*)(void*, u32)>(d, 89)(d, m->fvf);
  } else {
    if (!m->vdecl) {
      std::vector<DeclElem> dcl = m->decl;
      dcl.push_back(DeclElem{0xff, 0, TY_UNUSED, 0, 0, 0});
      auto fn = com_fn<int (TRT_GUEST_ABI*)(void*, const void*, void**)>(d, 86);
      if (fn(d, dcl.data(), &m->vdecl) < 0 || !m->vdecl) return E_FAIL_;
    }
    com_fn<int (TRT_GUEST_ABI*)(void*, void*)>(d, 87)(d, m->vdecl);
  }
  com_fn<int (TRT_GUEST_ABI*)(void*, u32, void*, u32, u32)>(d, 100)(
      d, 0, m->vb, 0, m->stride);
  com_fn<int (TRT_GUEST_ABI*)(void*, void*)>(d, 104)(d, m->ib);
  auto draw = com_fn<int (TRT_GUEST_ABI*)(void*, u32, int, u32, u32, u32,
                                          u32)>(d, 82);
  bool any = false;
  for (u32 f = 0; f < m->nfaces;) {
    if (m->attrs[f] != attrib_id) {
      ++f;
      continue;
    }
    u32 g = f;
    while (g < m->nfaces && m->attrs[g] == attrib_id) ++g;
    const int dhr = draw(d, 4 /*TRIANGLELIST*/, 0, 0, m->nverts, f * 3, g - f);
    if (dhr < 0) return dhr;
    any = true;
    f = g;
  }
  return any ? S_OK_ : D3DERR_INVALIDCALL_;
}
u32 TRT_GUEST_ABI mesh_GetNumFaces(void* s) { return ((Mesh*)s)->nfaces; }
u32 TRT_GUEST_ABI mesh_GetNumVertices(void* s) { return ((Mesh*)s)->nverts; }
u32 TRT_GUEST_ABI mesh_GetFVF(void* s) { return ((Mesh*)s)->fvf; }
int TRT_GUEST_ABI mesh_GetDeclaration(void* s, void* decl) {
  if (!decl) return D3DERR_INVALIDCALL_;
  write_decl(((Mesh*)s)->decl, decl);
  return S_OK_;
}
u32 TRT_GUEST_ABI mesh_GetNumBytesPerVertex(void* s) {
  return ((Mesh*)s)->stride;
}
u32 TRT_GUEST_ABI mesh_GetOptions(void* s) { return ((Mesh*)s)->options; }
int TRT_GUEST_ABI mesh_GetDevice(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = ((Mesh*)s)->device;
  com_addref(*out);
  return S_OK_;
}
int TRT_GUEST_ABI mesh_CloneMeshFVF(void* s, u32 options, u32 fvf, void* dev,
                                    void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  std::vector<DeclElem> decl;
  if (!decl_from_fvf(fvf, &decl)) return D3DERR_INVALIDCALL_;
  Mesh* m = mesh_clone_layout((Mesh*)s, options, decl, fvf, dev);
  if (!m) return E_OUTOFMEMORY_;
  *out = m;
  return S_OK_;
}
int TRT_GUEST_ABI mesh_CloneMesh(void* s, u32 options, const void* decl_p,
                                 void* dev, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  std::vector<DeclElem> decl;
  if (!parse_decl(decl_p, &decl)) return D3DERR_INVALIDCALL_;
  Mesh* m = mesh_clone_layout((Mesh*)s, options, decl, 0, dev);
  if (!m) return E_OUTOFMEMORY_;
  *out = m;
  return S_OK_;
}
int TRT_GUEST_ABI mesh_GetVertexBuffer(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  Mesh* m = (Mesh*)s;
  const int hr = mesh_upload(m);
  if (hr < 0) return hr;
  *out = m->vb;
  com_addref(*out);
  return S_OK_;
}
int TRT_GUEST_ABI mesh_GetIndexBuffer(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  Mesh* m = (Mesh*)s;
  const int hr = mesh_upload(m);
  if (hr < 0) return hr;
  *out = m->ib;
  com_addref(*out);
  return S_OK_;
}
int TRT_GUEST_ABI mesh_LockVertexBuffer(void* s, u32, void** data) {
  if (!data) return D3DERR_INVALIDCALL_;
  Mesh* m = (Mesh*)s;
  *data = m->verts.empty() ? nullptr : m->verts.data();
  m->dirty = true;  // guest may write; re-upload on next draw
  return S_OK_;
}
int TRT_GUEST_ABI mesh_UnlockVertexBuffer(void*) { return S_OK_; }
int TRT_GUEST_ABI mesh_LockIndexBuffer(void* s, u32, void** data) {
  if (!data) return D3DERR_INVALIDCALL_;
  Mesh* m = (Mesh*)s;
  *data = m->indices.empty() ? nullptr : m->indices.data();
  m->dirty = true;
  return S_OK_;
}
int TRT_GUEST_ABI mesh_UnlockIndexBuffer(void*) { return S_OK_; }
int TRT_GUEST_ABI mesh_GetAttributeTable(void* s, void* table, u32* size) {
  Mesh* m = (Mesh*)s;
  const std::vector<AttrRange> t =
      m->table_set ? m->table : build_attr_table(m);
  if (size) {
    if (table && *size < t.size()) return D3DERR_INVALIDCALL_;
    *size = (u32)t.size();
  }
  if (table && !t.empty()) memcpy(table, t.data(), t.size() * sizeof(AttrRange));
  return S_OK_;
}
int TRT_GUEST_ABI mesh_PointRepsToAdjacency(void* s, const u32* reps,
                                            u32* adj) {
  if (!adj) return D3DERR_INVALIDCALL_;
  compute_adjacency((Mesh*)s, reps, adj);
  return S_OK_;
}
int TRT_GUEST_ABI mesh_AdjacencyToPointReps(void* s, const u32* adj,
                                            u32* reps) {
  Mesh* m = (Mesh*)s;
  if (!adj || !reps) return D3DERR_INVALIDCALL_;
  for (u32 i = 0; i < m->nverts; ++i) reps[i] = i;
  // union vertices joined by an adjacency edge at the same position
  auto root = [&](u32 v) {
    while (reps[v] != v) v = reps[v];
    return v;
  };
  for (u32 f = 0; f < m->nfaces; ++f)
    for (u32 e = 0; e < 3; ++e) {
      const u32 g = adj[f * 3 + e];
      if (g >= m->nfaces) continue;
      for (u32 a = 0; a < 3; ++a)
        for (u32 b = 0; b < 3; ++b) {
          const u32 va = midx(m, f * 3 + a), vb = midx(m, g * 3 + b);
          if (va < m->nverts && vb < m->nverts) {
            const Vec3 pa = mesh_pos(m, va), pb = mesh_pos(m, vb);
            if (pa.x == pb.x && pa.y == pb.y && pa.z == pb.z) {
              const u32 ra = root(va), rb = root(vb);
              if (ra != rb) reps[std::max(ra, rb)] = std::min(ra, rb);
            }
          }
        }
    }
  for (u32 i = 0; i < m->nverts; ++i) reps[i] = root(i);
  return S_OK_;
}
int TRT_GUEST_ABI mesh_GenerateAdjacency(void* s, float epsilon, u32* adj) {
  if (!adj) return D3DERR_INVALIDCALL_;
  Mesh* m = (Mesh*)s;
  const std::vector<u32> reps = position_point_reps(m, epsilon);
  compute_adjacency(m, reps.data(), adj);
  return S_OK_;
}
int TRT_GUEST_ABI mesh_UpdateSemantics(void* s, void* decl_p) {
  Mesh* m = (Mesh*)s;
  std::vector<DeclElem> decl;
  if (!parse_decl(decl_p, &decl) || decl.size() != m->decl.size())
    return D3DERR_INVALIDCALL_;
  for (size_t i = 0; i < decl.size(); ++i)
    if (decl[i].offset != m->decl[i].offset || decl[i].type != m->decl[i].type)
      return D3DERR_INVALIDCALL_;
  m->decl = decl;
  m->fvf = fvf_from_decl(decl);
  return S_OK_;
}
int TRT_GUEST_ABI mesh_LockAttributeBuffer(void* s, u32, u32** data) {
  if (!data) return D3DERR_INVALIDCALL_;
  Mesh* m = (Mesh*)s;
  *data = m->attrs.empty() ? nullptr : m->attrs.data();
  m->table_set = false;
  return S_OK_;
}
int TRT_GUEST_ABI mesh_UnlockAttributeBuffer(void*) { return S_OK_; }
int TRT_GUEST_ABI mesh_Optimize(void* s, u32 flags, const u32* adj_in,
                                u32* adj_out, u32* face_remap,
                                void** vertex_remap, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  Mesh* m = mesh_copy((Mesh*)s);
  if (!m) return E_OUTOFMEMORY_;
  const int hr = mesh_optimize_common(m, flags, adj_in, adj_out, face_remap,
                                      vertex_remap);
  if (hr < 0) {
    delete m;
    return hr;
  }
  *out = m;
  return S_OK_;
}
int TRT_GUEST_ABI mesh_OptimizeInplace(void* s, u32 flags, const u32* adj_in,
                                       u32* adj_out, u32* face_remap,
                                       void** vertex_remap) {
  return mesh_optimize_common((Mesh*)s, flags, adj_in, adj_out, face_remap,
                              vertex_remap);
}
int TRT_GUEST_ABI mesh_SetAttributeTable(void* s, const void* table, u32 size) {
  Mesh* m = (Mesh*)s;
  if (!table || !size) return D3DERR_INVALIDCALL_;
  m->table.assign((const AttrRange*)table, (const AttrRange*)table + size);
  m->table_set = true;
  for (const AttrRange& r : m->table)
    for (u32 f = r.face_start; f < r.face_start + r.face_count && f < m->nfaces;
         ++f)
      m->attrs[f] = r.attrib_id;
  return S_OK_;
}
const void* g_mesh_vtbl[29] = {
    (const void*)&mesh_QI, (const void*)&mesh_AR, (const void*)&mesh_Rel,
    (const void*)&mesh_DrawSubset, (const void*)&mesh_GetNumFaces,
    (const void*)&mesh_GetNumVertices, (const void*)&mesh_GetFVF,
    (const void*)&mesh_GetDeclaration, (const void*)&mesh_GetNumBytesPerVertex,
    (const void*)&mesh_GetOptions, (const void*)&mesh_GetDevice,
    (const void*)&mesh_CloneMeshFVF, (const void*)&mesh_CloneMesh,
    (const void*)&mesh_GetVertexBuffer, (const void*)&mesh_GetIndexBuffer,
    (const void*)&mesh_LockVertexBuffer, (const void*)&mesh_UnlockVertexBuffer,
    (const void*)&mesh_LockIndexBuffer, (const void*)&mesh_UnlockIndexBuffer,
    (const void*)&mesh_GetAttributeTable,
    (const void*)&mesh_PointRepsToAdjacency,
    (const void*)&mesh_AdjacencyToPointReps,
    (const void*)&mesh_GenerateAdjacency, (const void*)&mesh_UpdateSemantics,
    (const void*)&mesh_LockAttributeBuffer,
    (const void*)&mesh_UnlockAttributeBuffer, (const void*)&mesh_Optimize,
    (const void*)&mesh_OptimizeInplace, (const void*)&mesh_SetAttributeTable,
};

// ---------------------------------------------------------------- shapes --
// SDK shapes are D3DFVF_XYZ | D3DFVF_NORMAL, managed, one attribute.
struct ShapeBuilder {
  std::vector<Vec3> pos, nrm;
  std::vector<u32> idx;
  u32 vert(Vec3 p, Vec3 n) {
    pos.push_back(p);
    nrm.push_back(vnorm(n));
    return (u32)pos.size() - 1;
  }
  void tri(u32 a, u32 b, u32 c) {
    idx.push_back(a);
    idx.push_back(b);
    idx.push_back(c);
  }
  void quad(u32 a, u32 b, u32 c, u32 d) {  // a-b-c-d around
    tri(a, b, c);
    tri(a, c, d);
  }
  // grid of rings; ring points may repeat the seam vertex
  void grid(const std::vector<std::vector<u32>>& rings, bool flip) {
    for (size_t r = 0; r + 1 < rings.size(); ++r)
      for (size_t i = 0; i + 1 < rings[r].size(); ++i) {
        if (flip)
          quad(rings[r][i], rings[r + 1][i], rings[r + 1][i + 1],
               rings[r][i + 1]);
        else
          quad(rings[r][i], rings[r][i + 1], rings[r + 1][i + 1],
               rings[r + 1][i]);
      }
  }
};
int shape_finish(void* device, ShapeBuilder& b, void** mesh_out,
                 void** adjacency_out) {
  std::vector<DeclElem> decl;
  decl_from_fvf(0x0012u, &decl);  // XYZ | NORMAL
  Mesh* m = mesh_new(device, MESH_MANAGED, 0x0012u, decl,
                     (u32)b.idx.size() / 3, (u32)b.pos.size());
  if (!m) return E_OUTOFMEMORY_;
  for (u32 i = 0; i < m->nverts; ++i) {
    memcpy(mvert(m, i), &b.pos[i], 12);
    memcpy(mvert(m, i) + 12, &b.nrm[i], 12);
  }
  for (u32 i = 0; i < b.idx.size(); ++i) msetidx(m, i, b.idx[i]);
  if (adjacency_out) {
    std::vector<u32> adj(m->nfaces * 3);
    const std::vector<u32> reps = position_point_reps(m, 1e-6f);
    compute_adjacency(m, reps.data(), adj.data());
    *adjacency_out = make_buffer(adj.data(), (u32)adj.size() * 4);
  }
  *mesh_out = m;
  return S_OK_;
}
// Surface of revolution about Y. Profile is (radius, y) bottom-to-top;
// normals come from the profile tangent, exactly like a lathe.
void lathe(ShapeBuilder& b, const std::vector<std::pair<float, float>>& prof,
           u32 slices, Vec3 center) {
  std::vector<std::vector<u32>> rings;
  for (size_t i = 0; i < prof.size(); ++i) {
    const size_t ip = i ? i - 1 : i, in = i + 1 < prof.size() ? i + 1 : i;
    float dr = prof[in].first - prof[ip].first;
    float dy = prof[in].second - prof[ip].second;
    const float l = sqrtf(dr * dr + dy * dy);
    if (l > 0) { dr /= l; dy /= l; }
    std::vector<u32> ring;
    for (u32 s = 0; s <= slices; ++s) {
      const double a = 2.0 * PI_ * s / slices;
      const float c = (float)cos(a), sn = (float)sin(a);
      ring.push_back(b.vert(
          v3(center.x + prof[i].first * c, center.y + prof[i].second,
             center.z + prof[i].first * sn),
          v3(dy * c, -dr, dy * sn)));
    }
    rings.push_back(ring);
  }
  b.grid(rings, false);
}
// Tube swept along a planar (x,y) centreline with per-point radius.
void tube(ShapeBuilder& b, const std::vector<Vec3>& line,
          const std::vector<float>& radius, u32 slices) {
  std::vector<std::vector<u32>> rings;
  for (size_t i = 0; i < line.size(); ++i) {
    const Vec3 t = vnorm(vsub(line[std::min(i + 1, line.size() - 1)],
                              line[i ? i - 1 : 0]));
    Vec3 side = vcross(t, v3(0, 0, 1));
    if (vlen(side) < 1e-6f) side = v3(1, 0, 0);
    side = vnorm(side);
    const Vec3 up = vnorm(vcross(side, t));
    std::vector<u32> ring;
    for (u32 s = 0; s <= slices; ++s) {
      const double a = 2.0 * PI_ * s / slices;
      const Vec3 n = vadd(vmul(side, (float)cos(a)), vmul(up, (float)sin(a)));
      ring.push_back(b.vert(vadd(line[i], vmul(n, radius[i])), n));
    }
    rings.push_back(ring);
  }
  b.grid(rings, true);
}

// ---------------------------------------------------------- geometry ops --
Vec3 face_normal(const Mesh* m, u32 f) {
  const Vec3 a = mesh_pos(m, midx(m, f * 3));
  const Vec3 b = mesh_pos(m, midx(m, f * 3 + 1));
  const Vec3 c = mesh_pos(m, midx(m, f * 3 + 2));
  return vcross(vsub(b, a), vsub(c, a));  // area-weighted
}
int compute_normals(Mesh* m, const u32* adjacency) {
  const DeclElem* ne = find_elem(m->decl, USG_NORMAL, 0);
  if (!ne) return D3DERR_INVALIDCALL_;
  std::vector<Vec3> acc(m->nverts, v3(0, 0, 0));
  (void)adjacency;  // per-vertex averaging already respects split vertices
  for (u32 f = 0; f < m->nfaces; ++f) {
    const Vec3 n = face_normal(m, f);
    for (u32 e = 0; e < 3; ++e) {
      const u32 v = midx(m, f * 3 + e);
      if (v < m->nverts) acc[v] = vadd(acc[v], n);
    }
  }
  for (u32 i = 0; i < m->nverts; ++i) {
    Vec3 n = vnorm(acc[i]);
    if (vlen(n) == 0) n = v3(0, 1, 0);
    memcpy(mvert(m, i) + ne->offset, &n, 12);
  }
  m->dirty = true;
  return S_OK_;
}
// Barycentric vertex interpolation across a whole declaration.
void interp_vertex(const Mesh* m, u32 a, u32 b, u32 c, float wa, float wb,
                   float wc, u8* dst) {
  memcpy(dst, mvertc(m, a), m->stride);
  for (const DeclElem& e : m->decl) {
    if (e.type <= TY_FLOAT4) {
      const u32 n = e.type + 1;
      for (u32 i = 0; i < n; ++i) {
        float x, y, z;
        memcpy(&x, mvertc(m, a) + e.offset + i * 4, 4);
        memcpy(&y, mvertc(m, b) + e.offset + i * 4, 4);
        memcpy(&z, mvertc(m, c) + e.offset + i * 4, 4);
        const float r = x * wa + y * wb + z * wc;
        memcpy(dst + e.offset + i * 4, &r, 4);
      }
    } else if (e.type == TY_D3DCOLOR || e.type == TY_UBYTE4) {
      for (u32 i = 0; i < 4; ++i) {
        const float r = mvertc(m, a)[e.offset + i] * wa +
                        mvertc(m, b)[e.offset + i] * wb +
                        mvertc(m, c)[e.offset + i] * wc;
        dst[e.offset + i] = (u8)std::max(0.0f, std::min(255.0f, r + 0.5f));
      }
    }
  }
}
bool ray_tri(Vec3 o, Vec3 d, Vec3 a, Vec3 b, Vec3 c, float* u, float* v,
             float* dist) {
  // Moeller-Trumbore, two-sided (D3DXIntersectTri behaviour)
  const Vec3 e1 = vsub(b, a), e2 = vsub(c, a);
  const Vec3 p = vcross(d, e2);
  const float det = vdot(e1, p);
  if (fabsf(det) < 1e-12f) return false;
  const float inv = 1.0f / det;
  const Vec3 t = vsub(o, a);
  *u = vdot(t, p) * inv;
  if (*u < 0 || *u > 1) return false;
  const Vec3 q = vcross(t, e1);
  *v = vdot(d, q) * inv;
  if (*v < 0 || *u + *v > 1) return false;
  *dist = vdot(e2, q) * inv;
  return *dist >= 0;
}
struct IntersectInfo {  // D3DXINTERSECTINFO
  u32 face;
  float u, v, dist;
};
int intersect_common(Mesh* m, bool subset, u32 attrib, const float* ray_pos,
                     const float* ray_dir, int* hit, u32* face_idx, float* u,
                     float* v, float* distance, void** hits,
                     u32* hit_count) {
  if (!m || !ray_pos || !ray_dir || !hit) return D3DERR_INVALIDCALL_;
  *hit = 0;
  if (hits) *hits = nullptr;
  if (hit_count) *hit_count = 0;
  const Vec3 o = v3(ray_pos[0], ray_pos[1], ray_pos[2]);
  const Vec3 d = v3(ray_dir[0], ray_dir[1], ray_dir[2]);
  std::vector<IntersectInfo> all;
  for (u32 f = 0; f < m->nfaces; ++f) {
    if (subset && m->attrs[f] != attrib) continue;
    float fu, fv, fd;
    if (midx(m, f * 3) < m->nverts && midx(m, f * 3 + 1) < m->nverts &&
        midx(m, f * 3 + 2) < m->nverts &&
        ray_tri(o, d, mesh_pos(m, midx(m, f * 3)),
                mesh_pos(m, midx(m, f * 3 + 1)), mesh_pos(m, midx(m, f * 3 + 2)),
                &fu, &fv, &fd))
      all.push_back(IntersectInfo{f, fu, fv, fd});
  }
  std::sort(all.begin(), all.end(),
            [](const IntersectInfo& a, const IntersectInfo& b) {
              return a.dist < b.dist;
            });
  if (!all.empty()) {
    *hit = 1;
    if (face_idx) *face_idx = all[0].face;
    if (u) *u = all[0].u;
    if (v) *v = all[0].v;
    if (distance) *distance = all[0].dist;
  }
  if (hits) {
    *hits = make_buffer(all.empty() ? nullptr : all.data(),
                        (u32)all.size() * sizeof(IntersectInfo));
    if (!*hits) return E_OUTOFMEMORY_;
  }
  if (hit_count) *hit_count = (u32)all.size();
  return S_OK_;
}
// Greedy triangle strip over one subset, degenerate stitches between
// strips, so the result is a single D3DPT_TRIANGLESTRIP draw.
std::vector<u32> single_strip(const Mesh* m, u32 attrib) {
  std::vector<u32> faces;
  for (u32 f = 0; f < m->nfaces; ++f)
    if (m->attrs[f] == attrib) faces.push_back(f);
  std::vector<char> used(m->nfaces, 0);
  std::map<std::pair<u32, u32>, std::vector<u32>> edge_faces;
  for (u32 f : faces)
    for (u32 e = 0; e < 3; ++e) {
      u32 a = midx(m, f * 3 + e), b = midx(m, f * 3 + (e + 1) % 3);
      edge_faces[std::make_pair(std::min(a, b), std::max(a, b))].push_back(f);
    }
  std::vector<u32> strip;
  for (u32 start : faces) {
    if (used[start]) continue;
    std::vector<u32> s = {midx(m, start * 3), midx(m, start * 3 + 1),
                          midx(m, start * 3 + 2)};
    used[start] = 1;
    for (;;) {
      const u32 a = s[s.size() - 2], b = s[s.size() - 1];
      u32 next = UNUSED32_, third = 0;
      auto it = edge_faces.find(std::make_pair(std::min(a, b), std::max(a, b)));
      if (it != edge_faces.end())
        for (u32 f : it->second)
          if (!used[f]) {
            for (u32 e = 0; e < 3; ++e) {
              const u32 v = midx(m, f * 3 + e);
              if (v != a && v != b) third = v;
            }
            next = f;
            break;
          }
      if (next == UNUSED32_) break;
      used[next] = 1;
      s.push_back(third);
    }
    if (!strip.empty()) {  // stitch: repeat last + first (2 degenerates)
      strip.push_back(strip.back());
      strip.push_back(s[0]);
    }
    strip.insert(strip.end(), s.begin(), s.end());
  }
  return strip;
}

struct MeshProblems {
  u32 bad_index = 0, degenerate = 0, backfacing = 0, nonmanifold = 0,
      bowtie = 0;
};
MeshProblems analyse_mesh(const Mesh* m) {
  MeshProblems p;
  std::map<std::pair<u32, u32>, u32> directed;
  std::map<std::vector<u32>, u32> seen;
  for (u32 f = 0; f < m->nfaces; ++f) {
    u32 v[3] = {midx(m, f * 3), midx(m, f * 3 + 1), midx(m, f * 3 + 2)};
    if (v[0] >= m->nverts || v[1] >= m->nverts || v[2] >= m->nverts) {
      ++p.bad_index;
      continue;
    }
    if (v[0] == v[1] || v[1] == v[2] || v[0] == v[2] ||
        vlen(face_normal(m, f)) == 0)
      ++p.degenerate;
    std::vector<u32> key(v, v + 3);
    std::sort(key.begin(), key.end());
    if (++seen[key] > 1) ++p.backfacing;  // same 3 verts again
    for (u32 e = 0; e < 3; ++e)
      if (++directed[std::make_pair(v[e], v[(e + 1) % 3])] > 1)
        ++p.nonmanifold;
  }
  // bowtie: incident faces of a vertex in >1 edge-connected fan
  std::vector<std::vector<u32>> vf(m->nverts);
  for (u32 f = 0; f < m->nfaces; ++f)
    for (u32 e = 0; e < 3; ++e)
      if (midx(m, f * 3 + e) < m->nverts) vf[midx(m, f * 3 + e)].push_back(f);
  for (u32 v = 0; v < m->nverts; ++v) {
    if (vf[v].size() < 2) continue;
    std::vector<char> done(vf[v].size(), 0);
    u32 fans = 0;
    for (size_t i = 0; i < vf[v].size(); ++i) {
      if (done[i]) continue;
      ++fans;
      std::vector<size_t> stack = {i};
      done[i] = 1;
      while (!stack.empty()) {
        const size_t cur = stack.back();
        stack.pop_back();
        for (size_t j = 0; j < vf[v].size(); ++j) {
          if (done[j]) continue;
          int shared = 0;
          for (u32 a = 0; a < 3; ++a)
            for (u32 b = 0; b < 3; ++b)
              if (midx(m, vf[v][cur] * 3 + a) == midx(m, vf[v][j] * 3 + b))
                ++shared;
          if (shared >= 2) {
            done[j] = 1;
            stack.push_back(j);
          }
        }
      }
    }
    if (fans > 1) ++p.bowtie;
  }
  return p;
}
void* problems_buffer(const MeshProblems& p) {
  char text[512];
  snprintf(text, sizeof(text),
           "D3DX mesh validation: %u out-of-range indices, %u degenerate "
           "faces, %u duplicate/backfacing faces, %u non-manifold directed "
           "edges, %u bowtie vertices\n",
           p.bad_index, p.degenerate, p.backfacing, p.nonmanifold, p.bowtie);
  return make_buffer(text, (u32)strlen(text) + 1);
}
// Remove faces, keep order; returns kept old face ids.
std::vector<u32> mesh_filter_faces(Mesh* m, const std::vector<char>& keep) {
  const std::vector<u32> idx = mesh_indices_u32(m);
  const std::vector<u32> attrs = m->attrs;
  std::vector<u32> kept;
  for (u32 f = 0; f < m->nfaces; ++f)
    if (keep[f]) kept.push_back(f);
  m->nfaces = (u32)kept.size();
  m->indices.assign((size_t)m->nfaces * 3 * ((m->options & MESH_32BIT) ? 4 : 2),
                    0);
  m->attrs.assign(m->nfaces, 0);
  for (u32 f = 0; f < m->nfaces; ++f) {
    m->attrs[f] = attrs[kept[f]];
    for (u32 e = 0; e < 3; ++e) msetidx(m, f * 3 + e, idx[kept[f] * 3 + e]);
  }
  m->table_set = false;
  m->dirty = true;
  return kept;
}
void split_bowties(Mesh* m) {
  for (u32 v = 0; v < m->nverts; ++v) {
    std::vector<u32> faces;
    for (u32 f = 0; f < m->nfaces; ++f)
      for (u32 e = 0; e < 3; ++e)
        if (midx(m, f * 3 + e) == v) faces.push_back(f);
    if (faces.size() < 2) continue;
    std::vector<int> fan(faces.size(), -1);
    int fans = 0;
    for (size_t i = 0; i < faces.size(); ++i) {
      if (fan[i] >= 0) continue;
      std::vector<size_t> stack = {i};
      fan[i] = fans;
      while (!stack.empty()) {
        const size_t cur = stack.back();
        stack.pop_back();
        for (size_t j = 0; j < faces.size(); ++j) {
          if (fan[j] >= 0) continue;
          int shared = 0;
          for (u32 a = 0; a < 3; ++a)
            for (u32 b = 0; b < 3; ++b)
              if (midx(m, faces[cur] * 3 + a) == midx(m, faces[j] * 3 + b))
                ++shared;
          if (shared >= 2) {
            fan[j] = fans;
            stack.push_back(j);
          }
        }
      }
      ++fans;
    }
    for (int k = 1; k < fans; ++k) {  // duplicate the vertex per extra fan
      const u32 nv = m->nverts++;
      m->verts.resize((size_t)m->nverts * m->stride);
      memcpy(mvert(m, nv), mvert(m, v), m->stride);
      for (size_t i = 0; i < faces.size(); ++i)
        if (fan[i] == k)
          for (u32 e = 0; e < 3; ++e)
            if (midx(m, faces[i] * 3 + e) == v)
              msetidx(m, faces[i] * 3 + e, nv);
    }
  }
}
float epsilon_for(const float* eps, const DeclElem& e) {
  // D3DXWELDEPSILONS: Position, BlendWeights, Normals, PSize, Specular,
  // Diffuse, Texcoords[8], Tangent, Binormal, TessFactor
  switch (e.usage) {
    case USG_POSITION: case USG_POSITIONT: return eps[0];
    case USG_BLENDWEIGHT: case USG_BLENDINDICES: return eps[1];
    case USG_NORMAL: return eps[2];
    case USG_PSIZE: return eps[3];
    case USG_COLOR: return e.usage_index ? eps[4] : eps[5];
    case USG_TEXCOORD: return eps[6 + std::min<u8>(e.usage_index, 7)];
    case USG_TANGENT: return eps[14];
    case USG_BINORMAL: return eps[15];
    case USG_TESSFACTOR: default: return eps[16];
  }
}
bool verts_match(const Mesh* m, u32 a, u32 b, const float* eps,
                 bool position_only) {
  for (const DeclElem& e : m->decl) {
    if (position_only && e.usage != USG_POSITION && e.usage != USG_POSITIONT)
      continue;
    const float lim = epsilon_for(eps, e);
    if (e.type <= TY_FLOAT4) {
      for (u32 i = 0; i <= e.type; ++i) {
        float x, y;
        memcpy(&x, mvertc(m, a) + e.offset + i * 4, 4);
        memcpy(&y, mvertc(m, b) + e.offset + i * 4, 4);
        if (fabsf(x - y) > lim) return false;
      }
    } else if (memcmp(mvertc(m, a) + e.offset, mvertc(m, b) + e.offset,
                      decl_type_size(e.type)) != 0) {
      if (lim < 1.0f) return false;  // packed data: exact unless eps >= 1
    }
  }
  return true;
}

// ------------------------------------------------------------------ skin --
struct Bone {
  std::string name;
  float offset[16];
  std::vector<u32> vertices;
  std::vector<float> weights;
  Bone() {
    memset(offset, 0, sizeof(offset));
    offset[0] = offset[5] = offset[10] = offset[15] = 1.0f;
  }
};
struct Skin {
  const void* vtbl;
  u32 ref = 1;
  u32 magic = 0x534b494eu;  // 'SKIN'
  u32 nverts = 0;
  u32 fvf = 0;
  std::vector<DeclElem> decl;
  std::vector<Bone> bones;
  float min_influence = 0.0f;
};
extern const void* g_skin_vtbl[27];
Skin* skin_new(u32 nverts, u32 fvf, const std::vector<DeclElem>& decl,
               u32 nbones) {
  Skin* s = new Skin();
  s->vtbl = g_skin_vtbl;
  s->nverts = nverts;
  s->decl = decl;
  s->fvf = fvf ? fvf : fvf_from_decl(decl);
  s->bones.resize(nbones);
  return s;
}
// per-vertex (bone, weight) lists, heaviest first, min influence applied
std::vector<std::vector<std::pair<u32, float>>> skin_vertex_influences(
    const Skin* s, u32 nverts) {
  std::vector<std::vector<std::pair<u32, float>>> out(nverts);
  for (u32 b = 0; b < s->bones.size(); ++b)
    for (size_t i = 0; i < s->bones[b].vertices.size(); ++i) {
      const u32 v = s->bones[b].vertices[i];
      if (v < nverts && s->bones[b].weights[i] > s->min_influence)
        out[v].push_back(std::make_pair(b, s->bones[b].weights[i]));
    }
  for (auto& l : out)
    std::sort(l.begin(), l.end(),
              [](const std::pair<u32, float>& a,
                 const std::pair<u32, float>& b) { return a.second > b.second; });
  return out;
}
Vec3 xform_point(const float* m, Vec3 p) {  // row-vector D3DXMATRIX
  return v3(p.x * m[0] + p.y * m[4] + p.z * m[8] + m[12],
            p.x * m[1] + p.y * m[5] + p.z * m[9] + m[13],
            p.x * m[2] + p.y * m[6] + p.z * m[10] + m[14]);
}
Vec3 xform_dir(const float* m, Vec3 p) {
  return v3(p.x * m[0] + p.y * m[4] + p.z * m[8],
            p.x * m[1] + p.y * m[5] + p.z * m[9],
            p.x * m[2] + p.y * m[6] + p.z * m[10]);
}
// ConvertToBlendedMesh / ConvertToIndexedBlendedMesh core: faces grouped
// into subsets whose bone union fits the palette (indexed) or 4 bones
// (non-indexed), vertices duplicated per subset, blend weights (and
// UBYTE4 indices for indexed) inserted after position, and a real
// D3DXBONECOMBINATION table.
int skin_convert(Skin* s, Mesh* in, u32 options, u32 palette, bool indexed,
                 const u32* /*adj_in*/, u32* adj_out, u32* face_remap,
                 void** vertex_remap, u32* max_face_infl,
                 u32* num_combinations, void** combination_table,
                 void** mesh_out) {
  if (!in || !mesh_out) return D3DERR_INVALIDCALL_;
  *mesh_out = nullptr;
  const u32 limit = indexed ? std::max<u32>(palette, 1) : 4;
  auto infl = skin_vertex_influences(s, in->nverts);
  for (auto& l : infl)
    if (l.size() > 4) l.resize(4);
  struct Subset {
    std::vector<u32> bones, faces;
    u32 attrib = 0;
  };
  std::vector<Subset> subsets;
  u32 max_infl = 0;
  for (u32 f = 0; f < in->nfaces; ++f) {
    std::vector<u32> fb;
    for (u32 e = 0; e < 3; ++e)
      for (auto& bw : infl[midx(in, f * 3 + e)])
        if (std::find(fb.begin(), fb.end(), bw.first) == fb.end())
          fb.push_back(bw.first);
    max_infl = std::max(max_infl, (u32)fb.size());
    if (fb.size() > limit && !indexed) fb.resize(limit);
    Subset* home = nullptr;
    for (Subset& sub : subsets) {
      if (sub.attrib != in->attrs[f]) continue;
      std::vector<u32> uni = sub.bones;
      for (u32 b : fb)
        if (std::find(uni.begin(), uni.end(), b) == uni.end()) uni.push_back(b);
      if (uni.size() <= limit || (indexed && fb.size() > limit && uni.size() == fb.size())) {
        sub.bones = uni;
        home = &sub;
        break;
      }
    }
    if (!home) {
      subsets.push_back(Subset{fb, {}, in->attrs[f]});
      home = &subsets.back();
    }
    home->faces.push_back(f);
  }
  // output declaration: position, blendweights FLOAT3 (4th implied) or
  // FLOAT4 when indexed, [blendindices], then the rest of the input
  std::vector<DeclElem> decl;
  u32 off = 0;
  auto push = [&](u8 type, u8 usage, u8 idx) {
    decl.push_back(DeclElem{0, (u16)off, type, 0, usage, idx});
    off += decl_type_size(type);
  };
  const DeclElem* pe = find_elem(in->decl, USG_POSITION, 0);
  if (!pe) return D3DERR_INVALIDCALL_;
  push(pe->type, USG_POSITION, 0);
  push(indexed ? TY_FLOAT4 : TY_FLOAT3, USG_BLENDWEIGHT, 0);
  if (indexed) push(TY_UBYTE4, USG_BLENDINDICES, 0);
  for (const DeclElem& e : in->decl)
    if (e.usage != USG_POSITION && e.usage != USG_BLENDWEIGHT &&
        e.usage != USG_BLENDINDICES)
      push(e.type, e.usage, e.usage_index);
  // count duplicated vertices
  std::vector<std::map<u32, u32>> vmaps(subsets.size());
  u32 total_verts = 0;
  for (size_t i = 0; i < subsets.size(); ++i) {
    for (u32 f : subsets[i].faces)
      for (u32 e = 0; e < 3; ++e) {
        const u32 v = midx(in, f * 3 + e);
        if (!vmaps[i].count(v)) vmaps[i][v] = total_verts++;
      }
  }
  Mesh* m = mesh_new(in->device, options ? options : in->options, 0, decl,
                     in->nfaces, total_verts);
  if (!m) return E_OUTOFMEMORY_;
  std::vector<u32> vremap(total_verts, 0), fremap(in->nfaces, 0);
  struct Combo {
    u32 attrib, face_start, face_count, vertex_start, vertex_count;
    u32* bone_id;
  };
  std::vector<Combo> combos;
  u32 face_at = 0;
  const DeclElem* bw_e = find_elem(decl, USG_BLENDWEIGHT, 0);
  const DeclElem* bi_e = find_elem(decl, USG_BLENDINDICES, 0);
  for (size_t i = 0; i < subsets.size(); ++i) {
    Subset& sub = subsets[i];
    u32 vstart = UNUSED32_, vend = 0;
    for (auto& kv : vmaps[i]) {
      const u32 ov = kv.first, nv = kv.second;
      vremap[nv] = ov;
      vstart = std::min(vstart, nv);
      vend = std::max(vend, nv + 1);
      for (const DeclElem& de : decl) {
        const DeclElem* se = find_elem(in->decl, de.usage, de.usage_index);
        if (se && de.usage != USG_BLENDWEIGHT && de.usage != USG_BLENDINDICES)
          memcpy(mvert(m, nv) + de.offset, mvertc(in, ov) + se->offset,
                 std::min(decl_type_size(de.type), decl_type_size(se->type)));
      }
      float w[4] = {0, 0, 0, 0};
      u8 bi[4] = {0, 0, 0, 0};
      float sum = 0;
      u32 slot = 0;
      for (auto& bw : infl[ov]) {
        auto it = std::find(sub.bones.begin(), sub.bones.end(), bw.first);
        if (it == sub.bones.end() || slot >= 4) continue;
        if (indexed) {
          bi[slot] = (u8)(it - sub.bones.begin());
          w[slot++] = bw.second;
        } else {
          const u32 k = (u32)(it - sub.bones.begin());
          if (k < 4) w[k] = bw.second;
        }
        sum += bw.second;
      }
      if (sum > 0)
        for (float& x : w) x /= sum;
      else
        w[0] = 1.0f;
      memcpy(mvert(m, nv) + bw_e->offset, w, indexed ? 16 : 12);
      if (bi_e) memcpy(mvert(m, nv) + bi_e->offset, bi, 4);
    }
    combos.push_back(Combo{(u32)i, face_at, (u32)sub.faces.size(),
                           vstart == UNUSED32_ ? 0 : vstart,
                           vstart == UNUSED32_ ? 0 : vend - vstart, nullptr});
    for (u32 f : sub.faces) {
      fremap[face_at] = f;
      m->attrs[face_at] = (u32)i;
      for (u32 e = 0; e < 3; ++e)
        msetidx(m, face_at * 3 + e, vmaps[i][midx(in, f * 3 + e)]);
      ++face_at;
    }
  }
  if (face_remap) memcpy(face_remap, fremap.data(), fremap.size() * 4);
  if (vertex_remap)
    *vertex_remap = make_buffer(vremap.data(), (u32)vremap.size() * 4);
  if (max_face_infl) *max_face_infl = max_infl;
  if (num_combinations) *num_combinations = (u32)combos.size();
  if (combination_table) {
    u32 bones_total = 0;
    for (auto& sub : subsets) bones_total += (u32)sub.bones.size();
    const u32 bytes = (u32)combos.size() * sizeof(Combo) + bones_total * 4;
    void* buf = make_buffer(nullptr, bytes);
    if (!buf) {
      delete m;
      return E_OUTOFMEMORY_;
    }
    Combo* dst = (Combo*)buffer_data(buf);
    u32* ids = (u32*)((u8*)dst + combos.size() * sizeof(Combo));
    for (size_t i = 0; i < combos.size(); ++i) {
      dst[i] = combos[i];
      dst[i].bone_id = ids;
      for (u32 b : subsets[i].bones) *ids++ = b;
    }
    *combination_table = buf;
  }
  if (adj_out) compute_adjacency(m, nullptr, adj_out);
  *mesh_out = m;
  return S_OK_;
}

int TRT_GUEST_ABI skin_QI(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!guid_eq(iid, kIUnknown) && !guid_eq(iid, kSkin)) return E_NOINTERFACE_;
  ++((Skin*)self)->ref;
  *out = self;
  return S_OK_;
}
u32 TRT_GUEST_ABI skin_AR(void* s) { return ++((Skin*)s)->ref; }
u32 TRT_GUEST_ABI skin_Rel(void* s) {
  Skin* k = (Skin*)s;
  if (--k->ref) return k->ref;
  delete k;
  return 0;
}
int TRT_GUEST_ABI skin_SetBoneInfluence(void* s, u32 bone, u32 n,
                                        const u32* vertices,
                                        const float* weights) {
  Skin* k = (Skin*)s;
  if (bone >= k->bones.size() || (n && (!vertices || !weights)))
    return D3DERR_INVALIDCALL_;
  k->bones[bone].vertices.assign(vertices, vertices + n);
  k->bones[bone].weights.assign(weights, weights + n);
  return S_OK_;
}
int TRT_GUEST_ABI skin_SetBoneVertexInfluence(void* s, u32 bone, u32 infl,
                                              float weight) {
  Skin* k = (Skin*)s;
  if (bone >= k->bones.size() || infl >= k->bones[bone].weights.size())
    return D3DERR_INVALIDCALL_;
  k->bones[bone].weights[infl] = weight;
  return S_OK_;
}
u32 TRT_GUEST_ABI skin_GetNumBoneInfluences(void* s, u32 bone) {
  Skin* k = (Skin*)s;
  return bone < k->bones.size() ? (u32)k->bones[bone].vertices.size() : 0;
}
int TRT_GUEST_ABI skin_GetBoneInfluence(void* s, u32 bone, u32* vertices,
                                        float* weights) {
  Skin* k = (Skin*)s;
  if (bone >= k->bones.size()) return D3DERR_INVALIDCALL_;
  if (vertices && !k->bones[bone].vertices.empty())
    memcpy(vertices, k->bones[bone].vertices.data(),
           k->bones[bone].vertices.size() * 4);
  if (weights && !k->bones[bone].weights.empty())
    memcpy(weights, k->bones[bone].weights.data(),
           k->bones[bone].weights.size() * 4);
  return S_OK_;
}
int TRT_GUEST_ABI skin_GetBoneVertexInfluence(void* s, u32 bone, u32 infl,
                                              float* weight, u32* vertex) {
  Skin* k = (Skin*)s;
  if (bone >= k->bones.size() || infl >= k->bones[bone].vertices.size())
    return D3DERR_INVALIDCALL_;
  if (weight) *weight = k->bones[bone].weights[infl];
  if (vertex) *vertex = k->bones[bone].vertices[infl];
  return S_OK_;
}
int TRT_GUEST_ABI skin_GetMaxVertexInfluences(void* s, u32* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  Skin* k = (Skin*)s;
  *out = 0;
  for (auto& l : skin_vertex_influences(k, k->nverts))
    *out = std::max(*out, (u32)l.size());
  return S_OK_;
}
u32 TRT_GUEST_ABI skin_GetNumBones(void* s) {
  return (u32)((Skin*)s)->bones.size();
}
int TRT_GUEST_ABI skin_FindBoneVertexInfluenceIndex(void* s, u32 bone,
                                                    u32 vertex, u32* out) {
  Skin* k = (Skin*)s;
  if (bone >= k->bones.size() || !out) return D3DERR_INVALIDCALL_;
  for (u32 i = 0; i < k->bones[bone].vertices.size(); ++i)
    if (k->bones[bone].vertices[i] == vertex) {
      *out = i;
      return S_OK_;
    }
  return D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI skin_GetMaxFaceInfluences(void* s, void* ib, u32 nfaces,
                                            u32* out) {
  Skin* k = (Skin*)s;
  if (!ib || !out) return D3DERR_INVALIDCALL_;
  void* p = nullptr;
  auto lock = com_fn<int (TRT_GUEST_ABI*)(void*, u32, u32, void**, u32)>(ib, 11);
  if (lock(ib, 0, 0, &p, 0) < 0 || !p) return E_FAIL_;
  auto infl = skin_vertex_influences(k, k->nverts);
  *out = 0;
  const u16* idx = (const u16*)p;  // D3D9 index buffers here are 16-bit
  for (u32 f = 0; f < nfaces; ++f) {
    std::vector<u32> bones;
    for (u32 e = 0; e < 3; ++e)
      if (idx[f * 3 + e] < k->nverts)
        for (auto& bw : infl[idx[f * 3 + e]])
          if (std::find(bones.begin(), bones.end(), bw.first) == bones.end())
            bones.push_back(bw.first);
    *out = std::max(*out, (u32)bones.size());
  }
  com_fn<int (TRT_GUEST_ABI*)(void*)>(ib, 12)(ib);
  return S_OK_;
}
int TRT_GUEST_ABI skin_SetMinBoneInfluence(void* s, float v) {
  ((Skin*)s)->min_influence = v;
  return S_OK_;
}
float TRT_GUEST_ABI skin_GetMinBoneInfluence(void* s) {
  return ((Skin*)s)->min_influence;
}
int TRT_GUEST_ABI skin_SetBoneName(void* s, u32 bone, const char* name) {
  Skin* k = (Skin*)s;
  if (bone >= k->bones.size() || !name) return D3DERR_INVALIDCALL_;
  k->bones[bone].name = name;
  return S_OK_;
}
const char* TRT_GUEST_ABI skin_GetBoneName(void* s, u32 bone) {
  Skin* k = (Skin*)s;
  return bone < k->bones.size() ? k->bones[bone].name.c_str() : nullptr;
}
int TRT_GUEST_ABI skin_SetBoneOffsetMatrix(void* s, u32 bone, const float* m) {
  Skin* k = (Skin*)s;
  if (bone >= k->bones.size() || !m) return D3DERR_INVALIDCALL_;
  memcpy(k->bones[bone].offset, m, 64);
  return S_OK_;
}
float* TRT_GUEST_ABI skin_GetBoneOffsetMatrix(void* s, u32 bone) {
  Skin* k = (Skin*)s;
  return bone < k->bones.size() ? k->bones[bone].offset : nullptr;
}
int TRT_GUEST_ABI skin_Clone(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  Skin* k = (Skin*)s;
  Skin* c = skin_new(k->nverts, k->fvf, k->decl, (u32)k->bones.size());
  c->bones = k->bones;
  c->min_influence = k->min_influence;
  *out = c;
  return S_OK_;
}
int TRT_GUEST_ABI skin_Remap(void* s, u32 nverts, u32* vertex_remap) {
  Skin* k = (Skin*)s;
  if (!vertex_remap) return D3DERR_INVALIDCALL_;
  // vertex_remap[new] = old
  std::vector<u32> new_of(k->nverts, UNUSED32_);
  for (u32 i = 0; i < nverts; ++i)
    if (vertex_remap[i] < k->nverts && new_of[vertex_remap[i]] == UNUSED32_)
      new_of[vertex_remap[i]] = i;
  for (Bone& b : k->bones) {
    std::vector<u32> v;
    std::vector<float> w;
    for (size_t i = 0; i < b.vertices.size(); ++i)
      if (b.vertices[i] < k->nverts && new_of[b.vertices[i]] != UNUSED32_) {
        v.push_back(new_of[b.vertices[i]]);
        w.push_back(b.weights[i]);
      }
    b.vertices = v;
    b.weights = w;
  }
  k->nverts = nverts;
  return S_OK_;
}
int TRT_GUEST_ABI skin_SetFVF(void* s, u32 fvf) {
  Skin* k = (Skin*)s;
  std::vector<DeclElem> decl;
  if (!decl_from_fvf(fvf, &decl)) return D3DERR_INVALIDCALL_;
  k->fvf = fvf;
  k->decl = decl;
  return S_OK_;
}
int TRT_GUEST_ABI skin_SetDeclaration(void* s, const void* p) {
  Skin* k = (Skin*)s;
  if (!parse_decl(p, &k->decl)) return D3DERR_INVALIDCALL_;
  k->fvf = fvf_from_decl(k->decl);
  return S_OK_;
}
u32 TRT_GUEST_ABI skin_GetFVF(void* s) { return ((Skin*)s)->fvf; }
int TRT_GUEST_ABI skin_GetDeclaration(void* s, void* p) {
  if (!p) return D3DERR_INVALIDCALL_;
  write_decl(((Skin*)s)->decl, p);
  return S_OK_;
}
int TRT_GUEST_ABI skin_UpdateSkinnedMesh(void* s, const float* bone_mats,
                                         const float* bone_inv_transpose,
                                         const void* src, void* dst) {
  Skin* k = (Skin*)s;
  if (!bone_mats || !src || !dst) return D3DERR_INVALIDCALL_;
  const u32 stride = decl_stride(k->decl);
  const DeclElem* pe = find_elem(k->decl, USG_POSITION, 0);
  const DeclElem* ne = find_elem(k->decl, USG_NORMAL, 0);
  if (!pe || !stride) return D3DERR_INVALIDCALL_;
  memcpy(dst, src, (size_t)k->nverts * stride);
  auto infl = skin_vertex_influences(k, k->nverts);
  for (u32 i = 0; i < k->nverts; ++i) {
    if (infl[i].empty()) continue;
    Vec3 p, n{0, 0, 0};
    memcpy(&p, (const u8*)src + (size_t)i * stride + pe->offset, 12);
    if (ne) memcpy(&n, (const u8*)src + (size_t)i * stride + ne->offset, 12);
    Vec3 op{0, 0, 0}, on{0, 0, 0};
    float sum = 0;
    for (auto& bw : infl[i]) sum += bw.second;
    if (sum <= 0) continue;
    for (auto& bw : infl[i]) {
      const float w = bw.second / sum;
      op = vadd(op, vmul(xform_point(bone_mats + bw.first * 16, p), w));
      const float* nm =
          bone_inv_transpose ? bone_inv_transpose + bw.first * 16
                             : bone_mats + bw.first * 16;
      on = vadd(on, vmul(xform_dir(nm, n), w));
    }
    memcpy((u8*)dst + (size_t)i * stride + pe->offset, &op, 12);
    if (ne) {
      on = vnorm(on);
      memcpy((u8*)dst + (size_t)i * stride + ne->offset, &on, 12);
    }
  }
  return S_OK_;
}
int TRT_GUEST_ABI skin_ConvertToBlendedMesh(
    void* s, void* mesh_in, u32 options, const u32* adj_in, u32* adj_out,
    u32* face_remap, void** vertex_remap, u32* max_face_infl,
    u32* num_combinations, void** table, void** mesh_out) {
  return skin_convert((Skin*)s, as_mesh(mesh_in), options, 4, false, adj_in,
                      adj_out, face_remap, vertex_remap, max_face_infl,
                      num_combinations, table, mesh_out);
}
int TRT_GUEST_ABI skin_ConvertToIndexedBlendedMesh(
    void* s, void* mesh_in, u32 options, u32 palette, const u32* adj_in,
    u32* adj_out, u32* face_remap, void** vertex_remap, u32* max_face_infl,
    u32* num_combinations, void** table, void** mesh_out) {
  return skin_convert((Skin*)s, as_mesh(mesh_in), options, palette, true,
                      adj_in, adj_out, face_remap, vertex_remap, max_face_infl,
                      num_combinations, table, mesh_out);
}
const void* g_skin_vtbl[27] = {
    (const void*)&skin_QI, (const void*)&skin_AR, (const void*)&skin_Rel,
    (const void*)&skin_SetBoneInfluence,
    (const void*)&skin_SetBoneVertexInfluence,
    (const void*)&skin_GetNumBoneInfluences,
    (const void*)&skin_GetBoneInfluence,
    (const void*)&skin_GetBoneVertexInfluence,
    (const void*)&skin_GetMaxVertexInfluences, (const void*)&skin_GetNumBones,
    (const void*)&skin_FindBoneVertexInfluenceIndex,
    (const void*)&skin_GetMaxFaceInfluences,
    (const void*)&skin_SetMinBoneInfluence,
    (const void*)&skin_GetMinBoneInfluence, (const void*)&skin_SetBoneName,
    (const void*)&skin_GetBoneName, (const void*)&skin_SetBoneOffsetMatrix,
    (const void*)&skin_GetBoneOffsetMatrix, (const void*)&skin_Clone,
    (const void*)&skin_Remap, (const void*)&skin_SetFVF,
    (const void*)&skin_SetDeclaration, (const void*)&skin_GetFVF,
    (const void*)&skin_GetDeclaration, (const void*)&skin_UpdateSkinnedMesh,
    (const void*)&skin_ConvertToBlendedMesh,
    (const void*)&skin_ConvertToIndexedBlendedMesh,
};

// ----------------------------------------------------------------- .x -----
struct XVal {
  int kind = 0;  // 0 int, 1 float, 2 string
  double num = 0;
  std::string str;
};
struct XNode {
  std::string type, name;
  bool is_ref = false;
  std::vector<XVal> vals;
  std::vector<XNode*> children;
  ~XNode() {
    for (XNode* c : children) delete c;
  }
  XNode* child(const char* t) const {
    for (XNode* c : children)
      if (c->type == t) return c;
    return nullptr;
  }
};
struct XDoc {
  u32 ref = 1;
  std::vector<XNode*> roots;
  std::map<std::string, Guid> templates;
  ~XDoc() {
    for (XNode* r : roots) delete r;
  }
};
void xdoc_release(XDoc* d) {
  if (d && --d->ref == 0) delete d;
}
XNode* xfind_named(XNode* n, const std::string& name) {
  if (n->name == name && !n->is_ref) return n;
  for (XNode* c : n->children)
    if (XNode* r = xfind_named(c, name)) return r;
  return nullptr;
}
XNode* xdoc_named(XDoc* d, const std::string& name) {
  for (XNode* r : d->roots)
    if (XNode* n = xfind_named(r, name)) return n;
  return nullptr;
}
struct XTok {
  int kind;  // 0 name 1 string 2 number 3 punct 4 guid-text
  std::string s;
  double num = 0;
  bool is_float = false;
  char p = 0;
};
bool parse_guid_text(const std::string& s, Guid* g) {
  unsigned a, b, c, d[8];
  if (sscanf(s.c_str(), "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x", &a, &b, &c,
             &d[0], &d[1], &d[2], &d[3], &d[4], &d[5], &d[6], &d[7]) != 11)
    return false;
  g->d1 = a;
  g->d2 = (u16)b;
  g->d3 = (u16)c;
  for (int i = 0; i < 8; ++i) g->d4[i] = (u8)d[i];
  return true;
}
bool x_tokenize_text(const u8* d, size_t n, std::vector<XTok>* out) {
  size_t i = 0;
  if (n >= 4 && memcmp(d, "xof ", 4) == 0) {  // skip 16-byte header line
    i = 16;
    while (i < n && (d[i] == '\r' || d[i] == '\n')) ++i;
  }
  while (i < n) {
    const char c = (char)d[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
    if (c == '#' || (c == '/' && i + 1 < n && d[i + 1] == '/')) {
      while (i < n && d[i] != '\n') ++i;
      continue;
    }
    if (strchr("{};,[]()", c)) {
      out->push_back(XTok{3, "", 0, false, c});
      ++i;
      continue;
    }
    if (c == '<') {
      size_t j = i + 1;
      while (j < n && d[j] != '>') ++j;
      out->push_back(XTok{4, std::string((const char*)d + i + 1, j - i - 1),
                          0, false, 0});
      i = j + 1;
      continue;
    }
    if (c == '"') {
      std::string s;
      ++i;
      while (i < n && d[i] != '"') {
        if (d[i] == '\\' && i + 1 < n) ++i;
        s.push_back((char)d[i++]);
      }
      ++i;
      out->push_back(XTok{1, s, 0, false, 0});
      continue;
    }
    if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.') {
      size_t j = i;
      bool fl = false;
      if (d[j] == '-' || d[j] == '+') ++j;
      bool any = false;
      while (j < n && ((d[j] >= '0' && d[j] <= '9') || d[j] == '.')) {
        if (d[j] == '.') fl = true; else any = true;
        ++j;
      }
      if (!any) return false;
      if (j < n && (d[j] == 'e' || d[j] == 'E')) {
        fl = true;
        ++j;
        if (j < n && (d[j] == '-' || d[j] == '+')) ++j;
        while (j < n && d[j] >= '0' && d[j] <= '9') ++j;
      }
      const std::string s((const char*)d + i, j - i);
      out->push_back(XTok{2, s, strtod(s.c_str(), nullptr), fl, 0});
      i = j;
      continue;
    }
    size_t j = i;
    while (j < n && !strchr(" \t\r\n{};,[]()\"<>#", (char)d[j])) ++j;
    if (j == i) return false;
    out->push_back(XTok{0, std::string((const char*)d + i, j - i), 0, false, 0});
    i = j;
  }
  return true;
}
// Uncompressed binary .x token stream (dxfile TOKEN_* records).
bool x_tokenize_binary(const u8* d, size_t n, bool float64,
                       std::vector<XTok>* out) {
  size_t i = 16;
  auto rd16 = [&](u16* v) {
    if (i + 2 > n) return false;
    memcpy(v, d + i, 2);
    i += 2;
    return true;
  };
  auto rd32 = [&](u32* v) {
    if (i + 4 > n) return false;
    memcpy(v, d + i, 4);
    i += 4;
    return true;
  };
  static const char* kKeywords[] = {"template", "WORD", "DWORD", "FLOAT",
                                    "DOUBLE",   "CHAR", "UCHAR", "BYTE",
                                    "STRING",   "CSTRING", "UNICODE", "array"};
  while (i < n) {
    u16 tok;
    if (!rd16(&tok)) break;
    if (tok == 0) continue;
    if (tok == 1 || tok == 2) {  // NAME / STRING
      u32 len;
      if (!rd32(&len) || i + len > n) return false;
      out->push_back(XTok{tok == 1 ? 0 : 1,
                          std::string((const char*)d + i, len), 0, false, 0});
      i += len;
    } else if (tok == 3) {  // INTEGER
      u32 v;
      if (!rd32(&v)) return false;
      out->push_back(XTok{2, "", (double)(int)v, false, 0});
    } else if (tok == 5) {  // GUID
      if (i + 16 > n) return false;
      Guid g;
      memcpy(&g, d + i, 16);
      i += 16;
      char buf[64];
      snprintf(buf, sizeof(buf),
               "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g.d1, g.d2,
               g.d3, g.d4[0], g.d4[1], g.d4[2], g.d4[3], g.d4[4], g.d4[5],
               g.d4[6], g.d4[7]);
      out->push_back(XTok{4, buf, 0, false, 0});
    } else if (tok == 6 || tok == 7) {  // INTEGER_LIST / FLOAT_LIST
      u32 count;
      if (!rd32(&count)) return false;
      for (u32 k = 0; k < count; ++k) {
        if (tok == 6) {
          u32 v;
          if (!rd32(&v)) return false;
          out->push_back(XTok{2, "", (double)(int)v, false, 0});
        } else if (float64) {
          double v;
          if (i + 8 > n) return false;
          memcpy(&v, d + i, 8);
          i += 8;
          out->push_back(XTok{2, "", v, true, 0});
        } else {
          float v;
          if (i + 4 > n) return false;
          memcpy(&v, d + i, 4);
          i += 4;
          out->push_back(XTok{2, "", v, true, 0});
        }
      }
    } else if (tok >= 10 && tok <= 20) {
      const char* puncts = "{}()[]<>.,;";
      if (tok == 16 || tok == 17) continue;  // angle brackets around GUID
      out->push_back(XTok{3, "", 0, false, puncts[tok - 10]});
    } else if (tok >= 21 && tok <= 32) {
      out->push_back(XTok{0, kKeywords[tok - 21], 0, false, 0});
    } else {
      return false;
    }
  }
  return true;
}
struct XParser {
  const std::vector<XTok>& t;
  size_t i = 0;
  XDoc* doc;
  bool ok = true;
  const XTok* peek() const { return i < t.size() ? &t[i] : nullptr; }
  bool is_punct(char c) const {
    const XTok* p = peek();
    return p && p->kind == 3 && p->p == c;
  }
  bool eat_punct(char c) {
    if (!is_punct(c)) return false;
    ++i;
    return true;
  }
  void skip_template() {  // template Name { <guid> members... }
    std::string name;
    if (peek() && peek()->kind == 0) name = t[i++].s;
    if (!eat_punct('{')) { ok = false; return; }
    int depth = 1;
    while (peek() && depth) {
      const XTok& tok = t[i++];
      if (tok.kind == 4 && !name.empty()) {
        Guid g{};
        if (parse_guid_text(tok.s, &g)) doc->templates[name] = g;
      } else if (tok.kind == 3 && tok.p == '{') ++depth;
      else if (tok.kind == 3 && tok.p == '}') --depth;
    }
    if (depth) ok = false;
  }
  XNode* parse_node() {
    XNode* n = new XNode();
    n->type = t[i++].s;  // type name
    if (peek() && peek()->kind == 0) n->name = t[i++].s;
    if (!eat_punct('{')) {
      ok = false;
      return n;
    }
    while (peek() && !is_punct('}')) {
      const XTok* p = peek();
      if (p->kind == 2) {
        n->vals.push_back(XVal{p->is_float ? 1 : 0, p->num, ""});
        ++i;
      } else if (p->kind == 1) {
        n->vals.push_back(XVal{2, 0, p->s});
        ++i;
      } else if (p->kind == 3 && (p->p == ';' || p->p == ',')) {
        ++i;
      } else if (p->kind == 3 && p->p == '{') {  // { Reference }
        ++i;
        XNode* r = new XNode();
        r->is_ref = true;
        if (peek() && peek()->kind == 0) r->name = t[i++].s;
        r->type = r->name;
        if (!eat_punct('}')) ok = false;
        n->children.push_back(r);
      } else if (p->kind == 0 && p->s == "template") {
        ++i;
        skip_template();
      } else if (p->kind == 0) {
        n->children.push_back(parse_node());
      } else {
        ++i;  // guid / stray punct inside data
      }
      if (!ok) break;
    }
    if (!eat_punct('}')) ok = false;
    return n;
  }
};
XDoc* x_parse(const void* data, u32 size) {
  if (!data || size < 4) return nullptr;
  const u8* d = (const u8*)data;
  std::vector<XTok> toks;
  if (size >= 16 && memcmp(d, "xof ", 4) == 0) {
    if (memcmp(d + 8, "txt ", 4) == 0) {
      if (!x_tokenize_text(d, size, &toks)) return nullptr;
    } else if (memcmp(d + 8, "bin ", 4) == 0) {
      if (!x_tokenize_binary(d, size, memcmp(d + 12, "0064", 4) == 0, &toks))
        return nullptr;
    } else {
      return nullptr;  // tzip/bzip compressed: honest rejection
    }
  } else if (!x_tokenize_text(d, size, &toks)) {
    return nullptr;
  }
  XDoc* doc = new XDoc();
  XParser p{toks, 0, doc, true};
  while (p.peek() && p.ok) {
    if (p.peek()->kind == 0 && p.peek()->s == "template") {
      ++p.i;
      p.skip_template();
    } else if (p.peek()->kind == 0) {
      doc->roots.push_back(p.parse_node());
    } else {
      ++p.i;
    }
  }
  if (!p.ok || doc->roots.empty()) {
    delete doc;
    return nullptr;
  }
  return doc;
}
// numeric cursor over a node's values
struct XNums {
  const XNode* n;
  size_t i = 0;
  bool ok = true;
  double next() {
    while (i < n->vals.size() && n->vals[i].kind == 2) ++i;
    if (i >= n->vals.size()) {
      ok = false;
      return 0;
    }
    return n->vals[i++].num;
  }
  u32 u() { return (u32)next(); }
  float f() { return (float)next(); }
};

struct XMaterial {
  float diffuse[4] = {1, 1, 1, 1};
  float power = 0;
  float specular[3] = {0, 0, 0};
  float emissive[3] = {0, 0, 0};
  std::string texture;
  std::string effect_file;
};
XMaterial x_material(XDoc* doc, XNode* n) {
  XMaterial m;
  if (!n) return m;
  if (n->is_ref) n = xdoc_named(doc, n->name);
  if (!n) return m;
  XNums v{n};
  for (float& x : m.diffuse) x = v.f();
  m.power = v.f();
  for (float& x : m.specular) x = v.f();
  for (float& x : m.emissive) x = v.f();
  if (XNode* t = n->child("TextureFilename"))
    if (!t->vals.empty()) m.texture = t->vals[0].str;
  if (XNode* e = n->child("EffectInstance"))
    if (!e->vals.empty() && e->vals[0].kind == 2) m.effect_file = e->vals[0].str;
  return m;
}
// D3DXMATERIAL array buffer (D3DMATERIAL9 = 68 bytes + pad + char*), with
// the texture filename strings stored inside the same buffer.
void* materials_buffer(const std::vector<XMaterial>& mats) {
  u32 strings = 0;
  for (auto& m : mats) strings += (u32)m.texture.size() + 1;
  void* buf = make_buffer(nullptr, (u32)mats.size() * 80 + strings);
  if (!buf) return nullptr;
  u8* base = buffer_data(buf);
  char* sp = (char*)base + mats.size() * 80;
  for (size_t i = 0; i < mats.size(); ++i) {
    u8* e = base + i * 80;
    memcpy(e, mats[i].diffuse, 16);        // Diffuse
    memcpy(e + 16, mats[i].diffuse, 16);   // Ambient = diffuse (SDK loader)
    memcpy(e + 32, mats[i].specular, 12);  // Specular (a=0)
    memcpy(e + 48, mats[i].emissive, 12);  // Emissive
    memcpy(e + 64, &mats[i].power, 4);     // Power
    if (mats[i].texture.empty()) {
      *(char**)(e + 72) = nullptr;
      ++sp;
    } else {
      memcpy(sp, mats[i].texture.c_str(), mats[i].texture.size() + 1);
      *(char**)(e + 72) = sp;
      sp += mats[i].texture.size() + 1;
    }
  }
  return buf;
}
void* effects_buffer(const std::vector<XMaterial>& mats) {
  // D3DXEFFECTINSTANCE { char* file; DWORD num_defaults; defaults* } = 24
  u32 strings = 0;
  for (auto& m : mats) strings += (u32)m.effect_file.size() + 1;
  void* buf = make_buffer(nullptr, (u32)mats.size() * 24 + strings);
  if (!buf) return nullptr;
  u8* base = buffer_data(buf);
  char* sp = (char*)base + mats.size() * 24;
  for (size_t i = 0; i < mats.size(); ++i) {
    u8* e = base + i * 24;
    if (mats[i].effect_file.empty()) {
      *(char**)e = nullptr;
      ++sp;
    } else {
      memcpy(sp, mats[i].effect_file.c_str(), mats[i].effect_file.size() + 1);
      *(char**)e = sp;
      sp += mats[i].effect_file.size() + 1;
    }
  }
  return buf;
}
struct XMeshResult {
  Mesh* mesh = nullptr;
  std::vector<XMaterial> materials;
  Skin* skin = nullptr;
};
bool x_mesh_from_node(XDoc* doc, XNode* node, u32 flags, void* device,
                      bool want_skin, XMeshResult* res) {
  XNums v{node};
  const u32 npos = v.u();
  if (!npos || npos > 10000000) return false;
  std::vector<Vec3> pos(npos);
  for (auto& p : pos) p = v3(v.f(), v.f(), v.f());
  const u32 nfaces_in = v.u();
  std::vector<std::vector<u32>> faces;
  for (u32 f = 0; f < nfaces_in && v.ok; ++f) {
    const u32 k = v.u();
    std::vector<u32> face;
    for (u32 i = 0; i < k; ++i) face.push_back(v.u());
    if (face.size() >= 3) faces.push_back(face);
  }
  if (!v.ok || faces.empty()) return false;
  std::vector<Vec3> normals;
  std::vector<std::vector<u32>> normal_faces;
  if (XNode* nn = node->child("MeshNormals")) {
    XNums nv{nn};
    const u32 k = nv.u();
    for (u32 i = 0; i < k && nv.ok; ++i) normals.push_back(v3(nv.f(), nv.f(), nv.f()));
    const u32 nf = nv.u();
    for (u32 f = 0; f < nf && nv.ok; ++f) {
      const u32 c = nv.u();
      std::vector<u32> face;
      for (u32 i = 0; i < c; ++i) face.push_back(nv.u());
      normal_faces.push_back(face);
    }
    if (!nv.ok) { normals.clear(); normal_faces.clear(); }
  }
  std::vector<std::pair<float, float>> uvs;
  if (XNode* tn = node->child("MeshTextureCoords")) {
    XNums tv{tn};
    const u32 k = tv.u();
    for (u32 i = 0; i < k && tv.ok; ++i) {
      const float a = tv.f(), b = tv.f();
      uvs.push_back(std::make_pair(a, b));
    }
    if (!tv.ok || uvs.size() < npos) uvs.clear();
  }
  std::vector<u32> colors;
  if (XNode* cn = node->child("MeshVertexColors")) {
    XNums cv{cn};
    const u32 k = cv.u();
    colors.assign(npos, 0xffffffffu);
    for (u32 i = 0; i < k && cv.ok; ++i) {
      const u32 idx = cv.u();
      const float r = cv.f(), g = cv.f(), b = cv.f(), a = cv.f();
      auto ch = [](float x) {
        return (u32)std::max(0.0f, std::min(255.0f, x * 255.0f + 0.5f));
      };
      if (idx < npos)
        colors[idx] = (ch(a) << 24) | (ch(r) << 16) | (ch(g) << 8) | ch(b);
    }
    if (!cv.ok) colors.clear();
  }
  std::vector<u32> face_mats(faces.size(), 0);
  if (XNode* mn = node->child("MeshMaterialList")) {
    XNums mv{mn};
    const u32 nmat = mv.u();
    const u32 nfm = mv.u();
    for (u32 f = 0; f < nfm && f < faces.size(); ++f) face_mats[f] = mv.u();
    u32 mi = 0;
    for (XNode* c : mn->children) {
      if (c->type == "Material" || c->is_ref) {
        res->materials.push_back(x_material(doc, c));
        ++mi;
      }
    }
    while (res->materials.size() < nmat) res->materials.push_back(XMaterial());
    (void)mi;
  }
  if (res->materials.empty()) res->materials.push_back(XMaterial());
  // split vertices where the normal index differs from the position index
  std::map<std::pair<u32, int>, u32> vmap;
  std::vector<u32> vert_pos;
  std::vector<int> vert_nrm;
  std::vector<u32> idx, attrs;
  for (size_t f = 0; f < faces.size(); ++f) {
    std::vector<u32> corners;
    for (size_t e = 0; e < faces[f].size(); ++e) {
      const u32 p = faces[f][e];
      if (p >= npos) return false;
      int nn = -1;
      if (f < normal_faces.size() && e < normal_faces[f].size() &&
          normal_faces[f][e] < normals.size())
        nn = (int)normal_faces[f][e];
      auto key = std::make_pair(p, nn);
      auto it = vmap.find(key);
      if (it == vmap.end()) {
        it = vmap.emplace(key, (u32)vert_pos.size()).first;
        vert_pos.push_back(p);
        vert_nrm.push_back(nn);
      }
      corners.push_back(it->second);
    }
    for (size_t e = 2; e < corners.size(); ++e) {  // fan triangulate
      idx.push_back(corners[0]);
      idx.push_back(corners[e - 1]);
      idx.push_back(corners[e]);
      attrs.push_back(std::min<u32>(face_mats[f],
                                    (u32)res->materials.size() - 1));
    }
  }
  u32 fvf = 0x0012u;  // XYZ | NORMAL
  if (!colors.empty()) fvf |= 0x0040u;
  if (!uvs.empty()) fvf |= 0x0100u;
  std::vector<DeclElem> decl;
  decl_from_fvf(fvf, &decl);
  Mesh* m = mesh_new(device, flags ? flags : MESH_MANAGED, fvf, decl,
                     (u32)attrs.size(), (u32)vert_pos.size());
  if (!m) return false;
  for (u32 i = 0; i < m->nverts; ++i) {
    u8* d = mvert(m, i);
    memcpy(d, &pos[vert_pos[i]], 12);
    if (vert_nrm[i] >= 0) memcpy(d + 12, &normals[vert_nrm[i]], 12);
    u32 off = 24;
    if (!colors.empty()) {
      memcpy(d + off, &colors[vert_pos[i]], 4);
      off += 4;
    }
    if (!uvs.empty()) {
      memcpy(d + off, &uvs[vert_pos[i]].first, 4);
      memcpy(d + off + 4, &uvs[vert_pos[i]].second, 4);
    }
  }
  for (u32 i = 0; i < idx.size(); ++i) msetidx(m, i, idx[i]);
  m->attrs = attrs;
  if (normals.empty()) compute_normals(m, nullptr);
  res->mesh = m;
  if (want_skin) {
    std::vector<XNode*> weights;
    for (XNode* c : node->children)
      if (c->type == "SkinWeights") weights.push_back(c);
    if (!weights.empty()) {
      Skin* s = skin_new(m->nverts, fvf, decl, (u32)weights.size());
      for (u32 b = 0; b < weights.size(); ++b) {
        XNode* w = weights[b];
        size_t vi = 0;
        if (!w->vals.empty() && w->vals[0].kind == 2) {
          s->bones[b].name = w->vals[0].str;
          vi = 1;
        }
        XNums wv{w, vi, true};
        const u32 k = wv.u();
        std::vector<u32> src_verts;
        for (u32 i = 0; i < k; ++i) src_verts.push_back(wv.u());
        std::vector<float> src_weights;
        for (u32 i = 0; i < k; ++i) src_weights.push_back(wv.f());
        for (int i = 0; i < 16; ++i) s->bones[b].offset[i] = wv.f();
        // expand source vertices to the split output vertices
        for (size_t i = 0; i < src_verts.size(); ++i)
          for (u32 ov = 0; ov < m->nverts; ++ov)
            if (vert_pos[ov] == src_verts[i]) {
              s->bones[b].vertices.push_back(ov);
              s->bones[b].weights.push_back(src_weights[i]);
            }
      }
      res->skin = s;
    }
  }
  return true;
}
void x_collect(XNode* n, const char* type, std::vector<XNode*>* out) {
  if (n->type == type && !n->is_ref) out->push_back(n);
  for (XNode* c : n->children) x_collect(c, type, out);
}
int x_load_mesh_doc(XDoc* doc, u32 flags, void* device, void** adjacency,
                    void** materials, void** effect_instances,
                    u32* material_count, void** skin_out, void** mesh_out) {
  std::vector<XNode*> meshes;
  for (XNode* r : doc->roots) x_collect(r, "Mesh", &meshes);
  if (meshes.empty()) return D3DXERR_INVALIDDATA_;
  // SDK merges every Mesh object; merge by concatenation with material
  // offsets when layouts match, else keep the richest single layout.
  XMeshResult best;
  bool have = false;
  for (XNode* n : meshes) {
    XMeshResult r;
    if (!x_mesh_from_node(doc, n, flags, device, skin_out != nullptr, &r))
      continue;
    if (!have) {
      best = r;
      have = true;
      continue;
    }
    if (r.mesh->fvf != best.mesh->fvf) {  // clone to the wider layout
      const u32 fvf = r.mesh->fvf | best.mesh->fvf;
      std::vector<DeclElem> decl;
      decl_from_fvf(fvf, &decl);
      Mesh* a = mesh_clone_layout(best.mesh, best.mesh->options, decl, fvf,
                                  nullptr);
      Mesh* b = mesh_clone_layout(r.mesh, r.mesh->options, decl, fvf, nullptr);
      delete best.mesh;
      delete r.mesh;
      best.mesh = a;
      r.mesh = b;
    }
    Mesh* m = best.mesh;
    const u32 vbase = m->nverts, fbase = m->nfaces;
    const u32 mbase = (u32)best.materials.size();
    m->nverts += r.mesh->nverts;
    m->verts.insert(m->verts.end(), r.mesh->verts.begin(), r.mesh->verts.end());
    std::vector<u32> idx = mesh_indices_u32(m);
    m->nfaces += r.mesh->nfaces;
    m->indices.assign((size_t)m->nfaces * 3 *
                          ((m->options & MESH_32BIT) ? 4 : 2),
                      0);
    for (u32 i = 0; i < idx.size(); ++i) msetidx(m, i, idx[i]);
    for (u32 f = 0; f < r.mesh->nfaces; ++f) {
      for (u32 e = 0; e < 3; ++e)
        msetidx(m, (fbase + f) * 3 + e, vbase + midx(r.mesh, f * 3 + e));
      m->attrs.push_back(mbase + r.mesh->attrs[f]);
    }
    best.materials.insert(best.materials.end(), r.materials.begin(),
                          r.materials.end());
    if (!best.skin) best.skin = r.skin; else delete r.skin;
    delete r.mesh;
  }
  if (!have) return D3DXERR_INVALIDDATA_;
  if (adjacency) {
    std::vector<u32> adj(best.mesh->nfaces * 3);
    const std::vector<u32> reps = position_point_reps(best.mesh, 1e-6f);
    compute_adjacency(best.mesh, reps.data(), adj.data());
    *adjacency = make_buffer(adj.data(), (u32)adj.size() * 4);
  }
  if (materials) *materials = materials_buffer(best.materials);
  if (effect_instances) *effect_instances = effects_buffer(best.materials);
  if (material_count) *material_count = (u32)best.materials.size();
  if (skin_out) *skin_out = best.skin;
  *mesh_out = best.mesh;
  return S_OK_;
}
int x_load_mesh_mem(const void* data, u32 size, u32 flags, void* device,
                    void** adjacency, void** materials,
                    void** effect_instances, u32* material_count,
                    void** mesh_out) {
  if (!mesh_out) return D3DERR_INVALIDCALL_;
  *mesh_out = nullptr;
  XDoc* doc = x_parse(data, size);
  if (!doc) return D3DXERR_INVALIDDATA_;
  const int hr = x_load_mesh_doc(doc, flags, device, adjacency, materials,
                                 effect_instances, material_count, nullptr,
                                 mesh_out);
  xdoc_release(doc);
  return hr;
}
int resource_to_mem(void* module, const void* name, const void* type,
                    bool wide, u8** out, u32* len) {
  *out = nullptr;
  *len = 0;
  void* hsrc = wide ? trt_FindResourceW(module, (const u16*)name,
                                        (const u16*)type)
                    : trt_FindResourceA(module, (const char*)name,
                                        (const char*)type);
  if (!hsrc) return D3DXERR_INVALIDDATA_;
  const u32 n = trt_SizeofResource(module, hsrc);
  void* hglob = n ? trt_LoadResource(module, hsrc) : nullptr;
  const void* locked = hglob ? trt_LockResource(hglob) : nullptr;
  if (!locked) return D3DXERR_INVALIDDATA_;
  *out = (u8*)malloc(n);
  if (!*out) return E_OUTOFMEMORY_;
  memcpy(*out, locked, n);
  *len = n;
  return S_OK_;
}

// ------------------------------------------------------------- animation --
struct KeyVec {  // D3DXKEY_VECTOR3
  float time;
  Vec3 value;
};
struct KeyQuat {  // D3DXKEY_QUATERNION
  float time;
  Quat value;
};
struct KeyCallback {  // D3DXKEY_CALLBACK
  float time;
  void* data;
};
struct Anim {
  std::string name;
  std::vector<KeyVec> scale, translation;
  std::vector<KeyQuat> rotation;
};
struct AnimSet {
  const void* vtbl;
  u32 ref = 1;
  u32 magic = 0x414e494du;  // 'ANIM'
  std::string name;
  double ticks_per_second = 4800;
  u32 playback = 0;  // LOOP / ONCE / PINGPONG
  u32 max_animations = 0;
  std::vector<Anim> animations;
  std::vector<KeyCallback> callbacks;
};
extern const void* g_animset_vtbl[35];
double animset_period(const AnimSet* s) {
  double ticks = 0;
  for (const Anim& a : s->animations) {
    for (auto& k : a.scale) ticks = std::max(ticks, (double)k.time);
    for (auto& k : a.rotation) ticks = std::max(ticks, (double)k.time);
    for (auto& k : a.translation) ticks = std::max(ticks, (double)k.time);
  }
  for (auto& k : s->callbacks) ticks = std::max(ticks, (double)k.time);
  return s->ticks_per_second > 0 ? ticks / s->ticks_per_second : 0;
}
double periodic_position(const AnimSet* s, double pos) {
  const double period = animset_period(s);
  if (period <= 0) return 0;
  if (s->playback == 1) return std::max(0.0, std::min(period, pos));
  if (s->playback == 2) {
    double p = fmod(pos, period * 2);
    if (p < 0) p += period * 2;
    return p <= period ? p : period * 2 - p;
  }
  double p = fmod(pos, period);
  return p < 0 ? p + period : p;
}
Vec3 sample_keys(const std::vector<KeyVec>& keys, double tick, Vec3 dflt) {
  if (keys.empty()) return dflt;
  if (tick <= keys[0].time) return keys[0].value;
  for (size_t i = 1; i < keys.size(); ++i)
    if (tick <= keys[i].time) {
      const double span = keys[i].time - keys[i - 1].time;
      const float t = span > 0 ? (float)((tick - keys[i - 1].time) / span) : 0;
      return vadd(vmul(keys[i - 1].value, 1 - t), vmul(keys[i].value, t));
    }
  return keys.back().value;
}
Quat quat_slerp(Quat a, Quat b, float t) {
  float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
  if (d < 0) {
    b = Quat{-b.x, -b.y, -b.z, -b.w};
    d = -d;
  }
  if (d > 0.9995f) {
    Quat r{a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t,
           a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
    const float l = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
    if (l > 0) { r.x /= l; r.y /= l; r.z /= l; r.w /= l; }
    return r;
  }
  const double th = acos(std::min(1.0f, d));
  const double s = sin(th);
  const float wa = (float)(sin((1 - t) * th) / s), wb = (float)(sin(t * th) / s);
  return Quat{a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb,
              a.w * wa + b.w * wb};
}
Quat sample_quats(const std::vector<KeyQuat>& keys, double tick) {
  if (keys.empty()) return Quat{0, 0, 0, 1};
  if (tick <= keys[0].time) return keys[0].value;
  for (size_t i = 1; i < keys.size(); ++i)
    if (tick <= keys[i].time) {
      const double span = keys[i].time - keys[i - 1].time;
      return quat_slerp(keys[i - 1].value, keys[i].value,
                        span > 0 ? (float)((tick - keys[i - 1].time) / span) : 0);
    }
  return keys.back().value;
}
void srt_matrix(Vec3 s, Quat q, Vec3 t, float* m) {
  // D3DXMatrixAffineTransformation equivalent, row-vector
  const float x = q.x, y = q.y, z = q.z, w = q.w;
  float r[16] = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w),
                 2 * (x * z - y * w),     0,
                 2 * (x * y - z * w),     1 - 2 * (x * x + z * z),
                 2 * (y * z + x * w),     0,
                 2 * (x * z + y * w),     2 * (y * z - x * w),
                 1 - 2 * (x * x + y * y), 0,
                 0, 0, 0, 1};
  const float sc[3] = {s.x, s.y, s.z};
  for (int row = 0; row < 3; ++row)
    for (int c = 0; c < 4; ++c) m[row * 4 + c] = r[row * 4 + c] * sc[row];
  m[12] = t.x;
  m[13] = t.y;
  m[14] = t.z;
  m[15] = 1;
}
int TRT_GUEST_ABI aset_QI(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!guid_eq(iid, kIUnknown) && !guid_eq(iid, kAnimSet) &&
      !guid_eq(iid, kKeySet))
    return E_NOINTERFACE_;
  ++((AnimSet*)self)->ref;
  *out = self;
  return S_OK_;
}
u32 TRT_GUEST_ABI aset_AR(void* s) { return ++((AnimSet*)s)->ref; }
u32 TRT_GUEST_ABI aset_Rel(void* s) {
  AnimSet* a = (AnimSet*)s;
  if (--a->ref) return a->ref;
  delete a;
  return 0;
}
const char* TRT_GUEST_ABI aset_GetName(void* s) {
  return ((AnimSet*)s)->name.c_str();
}
double TRT_GUEST_ABI aset_GetPeriod(void* s) {
  return animset_period((AnimSet*)s);
}
double TRT_GUEST_ABI aset_GetPeriodicPosition(void* s, double pos) {
  return periodic_position((AnimSet*)s, pos);
}
u32 TRT_GUEST_ABI aset_GetNumAnimations(void* s) {
  return (u32)((AnimSet*)s)->animations.size();
}
int TRT_GUEST_ABI aset_GetAnimationNameByIndex(void* s, u32 i,
                                               const char** out) {
  AnimSet* a = (AnimSet*)s;
  if (!out || i >= a->animations.size()) return D3DERR_INVALIDCALL_;
  *out = a->animations[i].name.c_str();
  return S_OK_;
}
int TRT_GUEST_ABI aset_GetAnimationIndexByName(void* s, const char* name,
                                               u32* out) {
  AnimSet* a = (AnimSet*)s;
  if (!name || !out) return D3DERR_INVALIDCALL_;
  for (u32 i = 0; i < a->animations.size(); ++i)
    if (a->animations[i].name == name) {
      *out = i;
      return S_OK_;
    }
  return D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI aset_GetSRT(void* s, double pos, u32 i, Vec3* scale,
                              Quat* rotation, Vec3* translation) {
  AnimSet* a = (AnimSet*)s;
  if (i >= a->animations.size()) return D3DERR_INVALIDCALL_;
  const double tick = pos * a->ticks_per_second;
  if (scale) *scale = sample_keys(a->animations[i].scale, tick, v3(1, 1, 1));
  if (rotation) *rotation = sample_quats(a->animations[i].rotation, tick);
  if (translation)
    *translation = sample_keys(a->animations[i].translation, tick, v3(0, 0, 0));
  return S_OK_;
}
int TRT_GUEST_ABI aset_GetCallback(void* s, double pos, u32 flags,
                                   double* callback_pos, void** data) {
  AnimSet* a = (AnimSet*)s;
  if (a->callbacks.empty() || a->ticks_per_second <= 0)
    return D3DERR_INVALIDCALL_;
  const bool behind = (flags & 2) != 0;
  const bool excluding = (flags & 1) != 0;
  const KeyCallback* best = nullptr;
  for (const KeyCallback& k : a->callbacks) {
    const double t = k.time / a->ticks_per_second;
    const bool cand = behind ? (excluding ? t < pos : t <= pos)
                             : (excluding ? t > pos : t >= pos);
    if (!cand) continue;
    if (!best || (behind ? k.time > best->time : k.time < best->time))
      best = &k;
  }
  if (!best) return D3DERR_INVALIDCALL_;
  if (callback_pos) *callback_pos = best->time / a->ticks_per_second;
  if (data) *data = best->data;
  return S_OK_;
}
u32 TRT_GUEST_ABI aset_GetPlaybackType(void* s) { return ((AnimSet*)s)->playback; }
double TRT_GUEST_ABI aset_GetSourceTicksPerSecond(void* s) {
  return ((AnimSet*)s)->ticks_per_second;
}
#define ASET_KEYS(NAME, FIELD, TYPE)                                          \
  u32 TRT_GUEST_ABI aset_GetNum##NAME##Keys(void* s, u32 i) {                 \
    AnimSet* a = (AnimSet*)s;                                                 \
    return i < a->animations.size() ? (u32)a->animations[i].FIELD.size() : 0; \
  }                                                                           \
  int TRT_GUEST_ABI aset_Get##NAME##Keys(void* s, u32 i, TYPE* out) {         \
    AnimSet* a = (AnimSet*)s;                                                 \
    if (!out || i >= a->animations.size()) return D3DERR_INVALIDCALL_;        \
    if (!a->animations[i].FIELD.empty())                                      \
      memcpy(out, a->animations[i].FIELD.data(),                              \
             a->animations[i].FIELD.size() * sizeof(TYPE));                   \
    return S_OK_;                                                             \
  }                                                                           \
  int TRT_GUEST_ABI aset_Get##NAME##Key(void* s, u32 i, u32 k, TYPE* out) {   \
    AnimSet* a = (AnimSet*)s;                                                 \
    if (!out || i >= a->animations.size() ||                                  \
        k >= a->animations[i].FIELD.size())                                   \
      return D3DERR_INVALIDCALL_;                                             \
    *out = a->animations[i].FIELD[k];                                         \
    return S_OK_;                                                             \
  }                                                                           \
  int TRT_GUEST_ABI aset_Set##NAME##Key(void* s, u32 i, u32 k, TYPE* in) {    \
    AnimSet* a = (AnimSet*)s;                                                 \
    if (!in || i >= a->animations.size() || k >= a->animations[i].FIELD.size()) \
      return D3DERR_INVALIDCALL_;                                             \
    a->animations[i].FIELD[k] = *in;                                          \
    return S_OK_;                                                             \
  }                                                                           \
  int TRT_GUEST_ABI aset_Unregister##NAME##Key(void* s, u32 i, u32 k) {       \
    AnimSet* a = (AnimSet*)s;                                                 \
    if (i >= a->animations.size() || k >= a->animations[i].FIELD.size())      \
      return D3DERR_INVALIDCALL_;                                             \
    a->animations[i].FIELD.erase(a->animations[i].FIELD.begin() + k);        \
    return S_OK_;                                                             \
  }
ASET_KEYS(Scale, scale, KeyVec)
ASET_KEYS(Rotation, rotation, KeyQuat)
ASET_KEYS(Translation, translation, KeyVec)
#undef ASET_KEYS
u32 TRT_GUEST_ABI aset_GetNumCallbackKeys(void* s) {
  return (u32)((AnimSet*)s)->callbacks.size();
}
int TRT_GUEST_ABI aset_GetCallbackKeys(void* s, KeyCallback* out) {
  AnimSet* a = (AnimSet*)s;
  if (!out) return D3DERR_INVALIDCALL_;
  if (!a->callbacks.empty())
    memcpy(out, a->callbacks.data(), a->callbacks.size() * sizeof(KeyCallback));
  return S_OK_;
}
int TRT_GUEST_ABI aset_GetCallbackKey(void* s, u32 k, KeyCallback* out) {
  AnimSet* a = (AnimSet*)s;
  if (!out || k >= a->callbacks.size()) return D3DERR_INVALIDCALL_;
  *out = a->callbacks[k];
  return S_OK_;
}
int TRT_GUEST_ABI aset_SetCallbackKey(void* s, u32 k, KeyCallback* in) {
  AnimSet* a = (AnimSet*)s;
  if (!in || k >= a->callbacks.size()) return D3DERR_INVALIDCALL_;
  a->callbacks[k] = *in;
  return S_OK_;
}
int TRT_GUEST_ABI aset_RegisterAnimationSRTKeys(
    void* s, const char* name, u32 nscale, u32 nrot, u32 ntrans,
    const KeyVec* scale, const KeyQuat* rotation, const KeyVec* translation,
    u32* index) {
  AnimSet* a = (AnimSet*)s;
  if (!name || (a->max_animations && a->animations.size() >= a->max_animations))
    return D3DERR_INVALIDCALL_;
  Anim anim;
  anim.name = name;
  if (scale) anim.scale.assign(scale, scale + nscale);
  if (rotation) anim.rotation.assign(rotation, rotation + nrot);
  if (translation) anim.translation.assign(translation, translation + ntrans);
  auto by_time = [](const KeyVec& x, const KeyVec& y) { return x.time < y.time; };
  std::sort(anim.scale.begin(), anim.scale.end(), by_time);
  std::sort(anim.translation.begin(), anim.translation.end(), by_time);
  std::sort(anim.rotation.begin(), anim.rotation.end(),
            [](const KeyQuat& x, const KeyQuat& y) { return x.time < y.time; });
  if (index) *index = (u32)a->animations.size();
  a->animations.push_back(anim);
  return S_OK_;
}
int TRT_GUEST_ABI aset_Compress(void* s, u32, float, void*, void** out) {
  // Lossless serialization of every key (the SDK compressed bitstream is
  // undocumented; see the file header). Real data, no fabricated keys.
  AnimSet* a = (AnimSet*)s;
  if (!out) return D3DERR_INVALIDCALL_;
  std::vector<u8> data;
  auto put = [&](const void* p, size_t n) {
    data.insert(data.end(), (const u8*)p, (const u8*)p + n);
  };
  const u32 magic = 0x5452414eu, count = (u32)a->animations.size();
  put(&magic, 4);
  put(&a->ticks_per_second, 8);
  put(&a->playback, 4);
  put(&count, 4);
  for (const Anim& anim : a->animations) {
    const u32 nl = (u32)anim.name.size();
    put(&nl, 4);
    put(anim.name.data(), nl);
    const u32 counts[3] = {(u32)anim.scale.size(), (u32)anim.rotation.size(),
                           (u32)anim.translation.size()};
    put(counts, 12);
    if (!anim.scale.empty()) put(anim.scale.data(), anim.scale.size() * sizeof(KeyVec));
    if (!anim.rotation.empty())
      put(anim.rotation.data(), anim.rotation.size() * sizeof(KeyQuat));
    if (!anim.translation.empty())
      put(anim.translation.data(), anim.translation.size() * sizeof(KeyVec));
  }
  *out = make_buffer(data.data(), (u32)data.size());
  return *out ? S_OK_ : E_OUTOFMEMORY_;
}
int TRT_GUEST_ABI aset_UnregisterAnimation(void* s, u32 i) {
  AnimSet* a = (AnimSet*)s;
  if (i >= a->animations.size()) return D3DERR_INVALIDCALL_;
  a->animations.erase(a->animations.begin() + i);
  return S_OK_;
}
const void* g_animset_vtbl[35] = {
    (const void*)&aset_QI, (const void*)&aset_AR, (const void*)&aset_Rel,
    (const void*)&aset_GetName, (const void*)&aset_GetPeriod,
    (const void*)&aset_GetPeriodicPosition, (const void*)&aset_GetNumAnimations,
    (const void*)&aset_GetAnimationNameByIndex,
    (const void*)&aset_GetAnimationIndexByName, (const void*)&aset_GetSRT,
    (const void*)&aset_GetCallback, (const void*)&aset_GetPlaybackType,
    (const void*)&aset_GetSourceTicksPerSecond,
    (const void*)&aset_GetNumScaleKeys, (const void*)&aset_GetScaleKeys,
    (const void*)&aset_GetScaleKey, (const void*)&aset_SetScaleKey,
    (const void*)&aset_GetNumRotationKeys, (const void*)&aset_GetRotationKeys,
    (const void*)&aset_GetRotationKey, (const void*)&aset_SetRotationKey,
    (const void*)&aset_GetNumTranslationKeys,
    (const void*)&aset_GetTranslationKeys, (const void*)&aset_GetTranslationKey,
    (const void*)&aset_SetTranslationKey, (const void*)&aset_GetNumCallbackKeys,
    (const void*)&aset_GetCallbackKeys, (const void*)&aset_GetCallbackKey,
    (const void*)&aset_SetCallbackKey, (const void*)&aset_UnregisterScaleKey,
    (const void*)&aset_UnregisterRotationKey,
    (const void*)&aset_UnregisterTranslationKey,
    (const void*)&aset_RegisterAnimationSRTKeys, (const void*)&aset_Compress,
    (const void*)&aset_UnregisterAnimation,
};
AnimSet* animset_new(const char* name, double tps, u32 playback, u32 max_anims) {
  AnimSet* a = new AnimSet();
  a->vtbl = g_animset_vtbl;
  a->name = name ? name : "";
  a->ticks_per_second = tps > 0 ? tps : 4800;
  a->playback = playback;
  a->max_animations = max_anims;
  return a;
}

struct Track {
  void* set = nullptr;
  u32 priority = 0;
  float weight = 1.0f, speed = 1.0f;
  double position = 0;
  int enable = 0;
};
struct AnimEvent {
  u32 handle = 0, type = 0, track = 0, transition = 0;
  double start = 0, duration = 0, dval = 0;
  float fval = 0, from = 0;
  int bval = 0;
  bool fired = false;
};
struct AnimOutput {
  std::string name;
  float* matrix = nullptr;
  Vec3* scale = nullptr;
  Quat* rotation = nullptr;
  Vec3* translation = nullptr;
};
struct Controller {
  const void* vtbl;
  u32 ref = 1;
  u32 magic = 0x4354524cu;  // 'CTRL'
  u32 max_outputs = 0, max_sets = 0, max_events = 0;
  std::vector<AnimOutput> outputs;
  std::vector<void*> sets;
  std::vector<Track> tracks;
  std::vector<AnimEvent> events;
  u32 next_handle = 1;
  double time = 0;
  float priority_blend = 0;
};
extern const void* g_controller_vtbl[42];
Controller* controller_new(u32 outputs, u32 sets, u32 tracks, u32 events) {
  Controller* c = new Controller();
  c->vtbl = g_controller_vtbl;
  c->max_outputs = outputs;
  c->max_sets = sets;
  c->max_events = events;
  c->tracks.resize(tracks);
  return c;
}
void controller_apply(Controller* c) {
  for (AnimOutput& o : c->outputs) {
    // blend per priority, then mix low/high by the priority blend weight
    Vec3 scales[2], trans[2];
    Quat rots[2];
    float weights[2] = {0, 0};
    for (int p = 0; p < 2; ++p) {
      scales[p] = v3(0, 0, 0);
      trans[p] = v3(0, 0, 0);
      rots[p] = Quat{0, 0, 0, 0};
    }
    for (Track& tr : c->tracks) {
      if (!tr.enable || !tr.set || tr.weight <= 0) continue;
      u32 index = 0;
      auto by_name = com_fn<int (TRT_GUEST_ABI*)(void*, const char*, u32*)>(
          tr.set, 8);
      if (by_name(tr.set, o.name.c_str(), &index) < 0) continue;
      const double pos = com_fn<double (TRT_GUEST_ABI*)(void*, double)>(
          tr.set, 5)(tr.set, tr.position);
      Vec3 s, t;
      Quat q;
      auto get_srt = com_fn<int (TRT_GUEST_ABI*)(void*, double, u32, Vec3*,
                                                 Quat*, Vec3*)>(tr.set, 9);
      if (get_srt(tr.set, pos, index, &s, &q, &t) < 0) continue;
      const int p = tr.priority ? 1 : 0;
      if (weights[p] > 0 &&
          q.x * rots[p].x + q.y * rots[p].y + q.z * rots[p].z +
                  q.w * rots[p].w <
              0)
        q = Quat{-q.x, -q.y, -q.z, -q.w};
      scales[p] = vadd(scales[p], vmul(s, tr.weight));
      trans[p] = vadd(trans[p], vmul(t, tr.weight));
      rots[p].x += q.x * tr.weight;
      rots[p].y += q.y * tr.weight;
      rots[p].z += q.z * tr.weight;
      rots[p].w += q.w * tr.weight;
      weights[p] += tr.weight;
    }
    if (weights[0] == 0 && weights[1] == 0) continue;
    for (int p = 0; p < 2; ++p)
      if (weights[p] > 0) {
        scales[p] = vmul(scales[p], 1.0f / weights[p]);
        trans[p] = vmul(trans[p], 1.0f / weights[p]);
        const float l = sqrtf(rots[p].x * rots[p].x + rots[p].y * rots[p].y +
                              rots[p].z * rots[p].z + rots[p].w * rots[p].w);
        if (l > 0) {
          rots[p].x /= l; rots[p].y /= l; rots[p].z /= l; rots[p].w /= l;
        } else {
          rots[p] = Quat{0, 0, 0, 1};
        }
      }
    Vec3 s, t;
    Quat q;
    if (weights[0] > 0 && weights[1] > 0) {
      const float b = std::max(0.0f, std::min(1.0f, c->priority_blend));
      s = vadd(vmul(scales[0], 1 - b), vmul(scales[1], b));
      t = vadd(vmul(trans[0], 1 - b), vmul(trans[1], b));
      q = quat_slerp(rots[0], rots[1], b);
    } else {
      const int p = weights[1] > 0 ? 1 : 0;
      s = scales[p];
      t = trans[p];
      q = rots[p];
    }
    if (o.scale) *o.scale = s;
    if (o.rotation) *o.rotation = q;
    if (o.translation) *o.translation = t;
    if (o.matrix) srt_matrix(s, q, t, o.matrix);
  }
}
float event_value(const AnimEvent& e, double time) {
  if (time <= e.start) return e.from;
  if (e.duration <= 0 || time >= e.start + e.duration) return e.fval;
  double t = (time - e.start) / e.duration;
  if (e.transition == 1) t = t * t * (3 - 2 * t);  // ease in/out
  return (float)(e.from + (e.fval - e.from) * t);
}
u32 controller_add_event(Controller* c, AnimEvent e) {
  if (c->max_events && c->events.size() >= c->max_events) return 0;
  e.handle = c->next_handle++;
  c->events.push_back(e);
  return e.handle;
}
int TRT_GUEST_ABI ctrl_QI(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!guid_eq(iid, kIUnknown) && !guid_eq(iid, kController))
    return E_NOINTERFACE_;
  ++((Controller*)self)->ref;
  *out = self;
  return S_OK_;
}
u32 TRT_GUEST_ABI ctrl_AR(void* s) { return ++((Controller*)s)->ref; }
u32 TRT_GUEST_ABI ctrl_Rel(void* s) {
  Controller* c = (Controller*)s;
  if (--c->ref) return c->ref;
  for (void* set : c->sets) com_release(set);
  delete c;
  return 0;
}
u32 TRT_GUEST_ABI ctrl_GetMaxNumAnimationOutputs(void* s) {
  return ((Controller*)s)->max_outputs;
}
u32 TRT_GUEST_ABI ctrl_GetMaxNumAnimationSets(void* s) {
  return ((Controller*)s)->max_sets;
}
u32 TRT_GUEST_ABI ctrl_GetMaxNumTracks(void* s) {
  return (u32)((Controller*)s)->tracks.size();
}
u32 TRT_GUEST_ABI ctrl_GetMaxNumEvents(void* s) {
  return ((Controller*)s)->max_events;
}
int TRT_GUEST_ABI ctrl_RegisterAnimationOutput(void* s, const char* name,
                                               float* matrix, Vec3* scale,
                                               Quat* rotation,
                                               Vec3* translation) {
  Controller* c = (Controller*)s;
  if (!name || (c->max_outputs && c->outputs.size() >= c->max_outputs))
    return D3DERR_INVALIDCALL_;
  for (AnimOutput& o : c->outputs)
    if (o.name == name) {
      o.matrix = matrix;
      o.scale = scale;
      o.rotation = rotation;
      o.translation = translation;
      return S_OK_;
    }
  c->outputs.push_back(AnimOutput{name, matrix, scale, rotation, translation});
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_RegisterAnimationSet(void* s, void* set) {
  Controller* c = (Controller*)s;
  if (!set || (c->max_sets && c->sets.size() >= c->max_sets))
    return D3DERR_INVALIDCALL_;
  com_addref(set);
  c->sets.push_back(set);
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_UnregisterAnimationSet(void* s, void* set) {
  Controller* c = (Controller*)s;
  for (size_t i = 0; i < c->sets.size(); ++i)
    if (c->sets[i] == set) {
      c->sets.erase(c->sets.begin() + i);
      for (Track& t : c->tracks)
        if (t.set == set) t.set = nullptr;
      com_release(set);
      return S_OK_;
    }
  return D3DERR_INVALIDCALL_;
}
u32 TRT_GUEST_ABI ctrl_GetNumAnimationSets(void* s) {
  return (u32)((Controller*)s)->sets.size();
}
int TRT_GUEST_ABI ctrl_GetAnimationSet(void* s, u32 i, void** out) {
  Controller* c = (Controller*)s;
  if (!out || i >= c->sets.size()) return D3DERR_INVALIDCALL_;
  *out = c->sets[i];
  com_addref(*out);
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_GetAnimationSetByName(void* s, const char* name,
                                             void** out) {
  Controller* c = (Controller*)s;
  if (!name || !out) return D3DERR_INVALIDCALL_;
  for (void* set : c->sets) {
    const char* n = com_fn<const char* (TRT_GUEST_ABI*)(void*)>(set, 3)(set);
    if (n && strcmp(n, name) == 0) {
      *out = set;
      com_addref(set);
      return S_OK_;
    }
  }
  return D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI ctrl_AdvanceTime(void* s, double delta, void* handler) {
  Controller* c = (Controller*)s;
  const double old_time = c->time;
  c->time += delta;
  for (AnimEvent& e : c->events) {
    if (c->time < e.start) continue;
    if (e.type == 4) {  // priority blend
      c->priority_blend = event_value(e, c->time);
      continue;
    }
    if (e.track >= c->tracks.size()) continue;
    Track& tr = c->tracks[e.track];
    if (e.type == 0) tr.speed = event_value(e, c->time);
    else if (e.type == 1) tr.weight = event_value(e, c->time);
    else if (e.type == 2 && !e.fired) { tr.position = e.dval; e.fired = true; }
    else if (e.type == 3 && !e.fired) { tr.enable = e.bval; e.fired = true; }
  }
  for (u32 i = 0; i < c->tracks.size(); ++i) {
    Track& tr = c->tracks[i];
    if (!tr.enable) continue;
    const double old_pos = tr.position;
    tr.position += delta * tr.speed;
    if (handler && tr.set && tr.position > old_pos) {
      // fire callback keys crossed this step (bounded)
      double at = old_pos;
      for (int guard = 0; guard < 64; ++guard) {
        double cb_pos = 0;
        void* data = nullptr;
        auto get_cb = com_fn<int (TRT_GUEST_ABI*)(void*, double, u32, double*,
                                                  void**)>(tr.set, 10);
        if (get_cb(tr.set, at, 1 /*excluding*/, &cb_pos, &data) < 0) break;
        if (cb_pos > tr.position || cb_pos <= at) break;
        com_fn<int (TRT_GUEST_ABI*)(void*, u32, void*)>(handler, 0)(handler, i,
                                                                    data);
        at = cb_pos;
      }
    }
  }
  (void)old_time;
  controller_apply(c);
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_ResetTime(void* s) {
  Controller* c = (Controller*)s;
  c->time = 0;
  for (Track& t : c->tracks) t.position = 0;
  for (AnimEvent& e : c->events) e.fired = false;
  controller_apply(c);
  return S_OK_;
}
double TRT_GUEST_ABI ctrl_GetTime(void* s) { return ((Controller*)s)->time; }
int TRT_GUEST_ABI ctrl_SetTrackAnimationSet(void* s, u32 track, void* set) {
  Controller* c = (Controller*)s;
  if (track >= c->tracks.size()) return D3DERR_INVALIDCALL_;
  c->tracks[track].set = set;
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_GetTrackAnimationSet(void* s, u32 track, void** out) {
  Controller* c = (Controller*)s;
  if (!out || track >= c->tracks.size()) return D3DERR_INVALIDCALL_;
  *out = c->tracks[track].set;
  if (*out) com_addref(*out);
  return S_OK_;
}
#define CTRL_TRACK_SET(NAME, TYPE, FIELD)                                     \
  int TRT_GUEST_ABI ctrl_SetTrack##NAME(void* s, u32 track, TYPE v) {         \
    Controller* c = (Controller*)s;                                           \
    if (track >= c->tracks.size()) return D3DERR_INVALIDCALL_;                \
    c->tracks[track].FIELD = v;                                               \
    return S_OK_;                                                             \
  }
CTRL_TRACK_SET(Priority, u32, priority)
CTRL_TRACK_SET(Speed, float, speed)
CTRL_TRACK_SET(Weight, float, weight)
CTRL_TRACK_SET(Position, double, position)
CTRL_TRACK_SET(Enable, int, enable)
#undef CTRL_TRACK_SET
struct TrackDesc {  // D3DXTRACK_DESC
  u32 priority;
  float weight, speed;
  double position;
  int enable;
};
int TRT_GUEST_ABI ctrl_SetTrackDesc(void* s, u32 track, TrackDesc* d) {
  Controller* c = (Controller*)s;
  if (!d || track >= c->tracks.size()) return D3DERR_INVALIDCALL_;
  Track& t = c->tracks[track];
  t.priority = d->priority;
  t.weight = d->weight;
  t.speed = d->speed;
  t.position = d->position;
  t.enable = d->enable;
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_GetTrackDesc(void* s, u32 track, TrackDesc* d) {
  Controller* c = (Controller*)s;
  if (!d || track >= c->tracks.size()) return D3DERR_INVALIDCALL_;
  const Track& t = c->tracks[track];
  d->priority = t.priority;
  d->weight = t.weight;
  d->speed = t.speed;
  d->position = t.position;
  d->enable = t.enable;
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_SetPriorityBlend(void* s, float v) {
  ((Controller*)s)->priority_blend = v;
  return S_OK_;
}
float TRT_GUEST_ABI ctrl_GetPriorityBlend(void* s) {
  return ((Controller*)s)->priority_blend;
}
u32 TRT_GUEST_ABI ctrl_KeyTrackSpeed(void* s, u32 track, float v, double start,
                                     double duration, u32 transition) {
  Controller* c = (Controller*)s;
  if (track >= c->tracks.size()) return 0;
  AnimEvent e;
  e.type = 0; e.track = track; e.fval = v; e.from = c->tracks[track].speed;
  e.start = start; e.duration = duration; e.transition = transition;
  return controller_add_event(c, e);
}
u32 TRT_GUEST_ABI ctrl_KeyTrackWeight(void* s, u32 track, float v, double start,
                                      double duration, u32 transition) {
  Controller* c = (Controller*)s;
  if (track >= c->tracks.size()) return 0;
  AnimEvent e;
  e.type = 1; e.track = track; e.fval = v; e.from = c->tracks[track].weight;
  e.start = start; e.duration = duration; e.transition = transition;
  return controller_add_event(c, e);
}
u32 TRT_GUEST_ABI ctrl_KeyTrackPosition(void* s, u32 track, double v,
                                        double start) {
  Controller* c = (Controller*)s;
  if (track >= c->tracks.size()) return 0;
  AnimEvent e;
  e.type = 2; e.track = track; e.dval = v; e.start = start;
  return controller_add_event(c, e);
}
u32 TRT_GUEST_ABI ctrl_KeyTrackEnable(void* s, u32 track, int v, double start) {
  Controller* c = (Controller*)s;
  if (track >= c->tracks.size()) return 0;
  AnimEvent e;
  e.type = 3; e.track = track; e.bval = v; e.start = start;
  return controller_add_event(c, e);
}
u32 TRT_GUEST_ABI ctrl_KeyPriorityBlend(void* s, float v, double start,
                                        double duration, u32 transition) {
  Controller* c = (Controller*)s;
  AnimEvent e;
  e.type = 4; e.fval = v; e.from = c->priority_blend; e.start = start;
  e.duration = duration; e.transition = transition;
  return controller_add_event(c, e);
}
int TRT_GUEST_ABI ctrl_UnkeyEvent(void* s, u32 handle) {
  Controller* c = (Controller*)s;
  for (size_t i = 0; i < c->events.size(); ++i)
    if (c->events[i].handle == handle) {
      c->events.erase(c->events.begin() + i);
      return S_OK_;
    }
  return D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI ctrl_UnkeyAllTrackEvents(void* s, u32 track) {
  Controller* c = (Controller*)s;
  c->events.erase(std::remove_if(c->events.begin(), c->events.end(),
                                 [&](const AnimEvent& e) {
                                   return e.type != 4 && e.track == track;
                                 }),
                  c->events.end());
  return S_OK_;
}
int TRT_GUEST_ABI ctrl_UnkeyAllPriorityBlends(void* s) {
  Controller* c = (Controller*)s;
  c->events.erase(std::remove_if(c->events.begin(), c->events.end(),
                                 [](const AnimEvent& e) { return e.type == 4; }),
                  c->events.end());
  return S_OK_;
}
u32 find_event(Controller* c, int track, int type, double after, bool upcoming) {
  const AnimEvent* best = nullptr;
  for (const AnimEvent& e : c->events) {
    if (type >= 0 && e.type != (u32)type) continue;
    if (track >= 0 && (e.type == 4 || e.track != (u32)track)) continue;
    if (track < 0 && e.type != 4) continue;
    if (upcoming ? e.start <= after : e.start > c->time) continue;
    if (!best || (upcoming ? e.start < best->start : e.start > best->start))
      best = &e;
  }
  return best ? best->handle : 0;
}
u32 TRT_GUEST_ABI ctrl_GetCurrentTrackEvent(void* s, u32 track, u32 type) {
  return find_event((Controller*)s, (int)track, (int)type, 0, false);
}
u32 TRT_GUEST_ABI ctrl_GetCurrentPriorityBlend(void* s) {
  return find_event((Controller*)s, -1, 4, 0, false);
}
u32 TRT_GUEST_ABI ctrl_GetUpcomingTrackEvent(void* s, u32 track, u32 handle) {
  Controller* c = (Controller*)s;
  double after = c->time;
  int type = -1;
  for (const AnimEvent& e : c->events)
    if (e.handle == handle) { after = e.start; type = (int)e.type; }
  return find_event(c, (int)track, type, after, true);
}
u32 TRT_GUEST_ABI ctrl_GetUpcomingPriorityBlend(void* s, u32 handle) {
  Controller* c = (Controller*)s;
  double after = c->time;
  for (const AnimEvent& e : c->events)
    if (e.handle == handle) after = e.start;
  return find_event(c, -1, 4, after, true);
}
int TRT_GUEST_ABI ctrl_ValidateEvent(void* s, u32 handle) {
  for (const AnimEvent& e : ((Controller*)s)->events)
    if (e.handle == handle) return S_OK_;
  return D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI ctrl_GetEventDesc(void* s, u32 handle, void* desc) {
  if (!desc) return D3DERR_INVALIDCALL_;
  for (const AnimEvent& e : ((Controller*)s)->events)
    if (e.handle == handle) {
      // D3DXEVENT_DESC { type, track, double start, double duration,
      //                  transition, union }
      u8* d = (u8*)desc;
      memset(d, 0, 40);
      memcpy(d, &e.type, 4);
      memcpy(d + 4, &e.track, 4);
      memcpy(d + 8, &e.start, 8);
      memcpy(d + 16, &e.duration, 8);
      memcpy(d + 24, &e.transition, 4);
      if (e.type == 2) memcpy(d + 32, &e.dval, 8);
      else if (e.type == 3) memcpy(d + 32, &e.bval, 4);
      else memcpy(d + 32, &e.fval, 4);
      return S_OK_;
    }
  return D3DERR_INVALIDCALL_;
}
int TRT_GUEST_ABI ctrl_CloneAnimationController(void* s, u32 outputs, u32 sets,
                                                u32 tracks, u32 events,
                                                void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  Controller* c = (Controller*)s;
  Controller* n = controller_new(outputs, sets, tracks, events);
  n->outputs = c->outputs;
  n->sets = c->sets;
  for (void* set : n->sets) com_addref(set);
  for (size_t i = 0; i < std::min(n->tracks.size(), c->tracks.size()); ++i)
    n->tracks[i] = c->tracks[i];
  n->events = c->events;
  n->next_handle = c->next_handle;
  n->time = c->time;
  n->priority_blend = c->priority_blend;
  *out = n;
  return S_OK_;
}
const void* g_controller_vtbl[42] = {
    (const void*)&ctrl_QI, (const void*)&ctrl_AR, (const void*)&ctrl_Rel,
    (const void*)&ctrl_GetMaxNumAnimationOutputs,
    (const void*)&ctrl_GetMaxNumAnimationSets,
    (const void*)&ctrl_GetMaxNumTracks, (const void*)&ctrl_GetMaxNumEvents,
    (const void*)&ctrl_RegisterAnimationOutput,
    (const void*)&ctrl_RegisterAnimationSet,
    (const void*)&ctrl_UnregisterAnimationSet,
    (const void*)&ctrl_GetNumAnimationSets, (const void*)&ctrl_GetAnimationSet,
    (const void*)&ctrl_GetAnimationSetByName, (const void*)&ctrl_AdvanceTime,
    (const void*)&ctrl_ResetTime, (const void*)&ctrl_GetTime,
    (const void*)&ctrl_SetTrackAnimationSet,
    (const void*)&ctrl_GetTrackAnimationSet, (const void*)&ctrl_SetTrackPriority,
    (const void*)&ctrl_SetTrackSpeed, (const void*)&ctrl_SetTrackWeight,
    (const void*)&ctrl_SetTrackPosition, (const void*)&ctrl_SetTrackEnable,
    (const void*)&ctrl_SetTrackDesc, (const void*)&ctrl_GetTrackDesc,
    (const void*)&ctrl_SetPriorityBlend, (const void*)&ctrl_GetPriorityBlend,
    (const void*)&ctrl_KeyTrackSpeed, (const void*)&ctrl_KeyTrackWeight,
    (const void*)&ctrl_KeyTrackPosition, (const void*)&ctrl_KeyTrackEnable,
    (const void*)&ctrl_KeyPriorityBlend, (const void*)&ctrl_UnkeyEvent,
    (const void*)&ctrl_UnkeyAllTrackEvents,
    (const void*)&ctrl_UnkeyAllPriorityBlends,
    (const void*)&ctrl_GetCurrentTrackEvent,
    (const void*)&ctrl_GetCurrentPriorityBlend,
    (const void*)&ctrl_GetUpcomingTrackEvent,
    (const void*)&ctrl_GetUpcomingPriorityBlend,
    (const void*)&ctrl_ValidateEvent, (const void*)&ctrl_GetEventDesc,
    (const void*)&ctrl_CloneAnimationController,
};

// -------------------------------------------------------------- hierarchy --
struct Frame {  // D3DXFRAME
  char* name;
  float matrix[16];
  void* mesh_container;
  Frame* sibling;
  Frame* first_child;
};
struct MeshData {  // D3DXMESHDATA
  u32 type;
  void* mesh;
};
struct MeshContainer {  // D3DXMESHCONTAINER
  char* name;
  MeshData mesh_data;
  void* materials;
  void* effects;
  u32 num_materials;
  u32* adjacency;
  void* skin_info;
  MeshContainer* next;
};
char* dup_str(const char* s) {
  if (!s) return nullptr;
  const size_t n = strlen(s) + 1;
  char* p = (char*)malloc(n);
  memcpy(p, s, n);
  return p;
}
void identity(float* m) {
  memset(m, 0, 64);
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}
Frame* alloc_frame(void* alloc, const char* name) {
  Frame* f = nullptr;
  if (alloc) {
    auto fn = com_fn<int (TRT_GUEST_ABI*)(void*, const char*, Frame**)>(alloc, 0);
    if (fn(alloc, name, &f) < 0) return nullptr;
  } else {
    f = (Frame*)calloc(1, sizeof(Frame));
    f->name = dup_str(name);
  }
  if (f) identity(f->matrix);
  return f;
}
MeshContainer* alloc_container(void* alloc, const char* name, Mesh* mesh,
                               const std::vector<XMaterial>& mats, Skin* skin) {
  void* mat_buf = materials_buffer(mats);
  void* fx_buf = effects_buffer(mats);
  std::vector<u32> adj(mesh->nfaces * 3);
  const std::vector<u32> reps = position_point_reps(mesh, 1e-6f);
  compute_adjacency(mesh, reps.data(), adj.data());
  u32* adj_copy = (u32*)malloc(std::max<size_t>(adj.size() * 4, 4));
  if (!adj.empty()) memcpy(adj_copy, adj.data(), adj.size() * 4);
  MeshData data{1 /*D3DXMESHTYPE_MESH*/, mesh};
  MeshContainer* c = nullptr;
  if (alloc) {
    auto fn = com_fn<int (TRT_GUEST_ABI*)(void*, const char*, const MeshData*,
                                          const void*, const void*, u32,
                                          const u32*, void*, MeshContainer**)>(
        alloc, 1);
    if (fn(alloc, name, &data, buffer_data(mat_buf), buffer_data(fx_buf),
           (u32)mats.size(), adj_copy, skin, &c) < 0)
      return nullptr;
    free(adj_copy);  // the allocator copies what it keeps, per SDK contract
  } else {
    c = (MeshContainer*)calloc(1, sizeof(MeshContainer));
    c->name = dup_str(name);
    c->mesh_data = data;
    c->materials = buffer_data(mat_buf);
    c->effects = buffer_data(fx_buf);
    c->num_materials = (u32)mats.size();
    c->adjacency = adj_copy;
    c->skin_info = skin;
  }
  return c;
}
Frame* x_build_frame(XDoc* doc, XNode* node, u32 flags, void* device,
                     void* alloc) {
  Frame* f = alloc_frame(alloc, node->name.empty() ? nullptr : node->name.c_str());
  if (!f) return nullptr;
  if (XNode* t = node->child("FrameTransformMatrix")) {
    XNums v{t};
    for (int i = 0; i < 16; ++i) f->matrix[i] = v.f();
  }
  MeshContainer* last_c = nullptr;
  Frame* last_f = nullptr;
  for (XNode* c : node->children) {
    if (c->type == "Mesh" && !c->is_ref) {
      XMeshResult r;
      if (x_mesh_from_node(doc, c, flags, device, true, &r)) {
        MeshContainer* mc = alloc_container(
            alloc, c->name.empty() ? nullptr : c->name.c_str(), r.mesh,
            r.materials, r.skin);
        if (mc) {
          if (last_c) last_c->next = mc; else f->mesh_container = mc;
          last_c = mc;
        }
      }
    } else if (c->type == "Frame" && !c->is_ref) {
      Frame* child = x_build_frame(doc, c, flags, device, alloc);
      if (child) {
        if (last_f) last_f->sibling = child; else f->first_child = child;
        last_f = child;
      }
    }
  }
  return f;
}
Quat quat_from_matrix(const float* m) {
  const float tr = m[0] + m[5] + m[10];
  Quat q;
  if (tr > 0) {
    const float s = sqrtf(tr + 1.0f) * 2;
    q = Quat{(m[6] - m[9]) / s, (m[8] - m[2]) / s, (m[1] - m[4]) / s, s / 4};
  } else if (m[0] > m[5] && m[0] > m[10]) {
    const float s = sqrtf(1.0f + m[0] - m[5] - m[10]) * 2;
    q = Quat{s / 4, (m[1] + m[4]) / s, (m[8] + m[2]) / s, (m[6] - m[9]) / s};
  } else if (m[5] > m[10]) {
    const float s = sqrtf(1.0f + m[5] - m[0] - m[10]) * 2;
    q = Quat{(m[1] + m[4]) / s, s / 4, (m[6] + m[9]) / s, (m[8] - m[2]) / s};
  } else {
    const float s = sqrtf(1.0f + m[10] - m[0] - m[5]) * 2;
    q = Quat{(m[8] + m[2]) / s, (m[6] + m[9]) / s, s / 4, (m[1] - m[4]) / s};
  }
  const float l = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
  if (l > 0) { q.x /= l; q.y /= l; q.z /= l; q.w /= l; }
  return q;
}
AnimSet* x_animation_set(XNode* node, double tps) {
  AnimSet* set = animset_new(node->name.c_str(), tps, 0, 0);
  for (XNode* an : node->children) {
    if (an->type != "Animation") continue;
    Anim anim;
    for (XNode* c : an->children)
      if (c->is_ref) anim.name = c->name;
    if (anim.name.empty()) anim.name = an->name;
    for (XNode* c : an->children) {
      if (c->type != "AnimationKey") continue;
      XNums v{c};
      const u32 key_type = v.u();
      const u32 nkeys = v.u();
      for (u32 k = 0; k < nkeys && v.ok; ++k) {
        const float time = (float)v.u();
        const u32 nvalues = v.u();
        std::vector<float> vals;
        for (u32 i = 0; i < nvalues; ++i) vals.push_back(v.f());
        if (key_type == 0 && vals.size() >= 4) {
          anim.rotation.push_back(
              KeyQuat{time, Quat{vals[1], vals[2], vals[3], vals[0]}});
        } else if (key_type == 1 && vals.size() >= 3) {
          anim.scale.push_back(KeyVec{time, v3(vals[0], vals[1], vals[2])});
        } else if (key_type == 2 && vals.size() >= 3) {
          anim.translation.push_back(KeyVec{time, v3(vals[0], vals[1], vals[2])});
        } else if (key_type == 4 && vals.size() >= 16) {
          float m[16];
          memcpy(m, vals.data(), 64);
          Vec3 sc;
          float* scp[3] = {&sc.x, &sc.y, &sc.z};
          for (int row = 0; row < 3; ++row) {
            const float l = sqrtf(m[row * 4] * m[row * 4] +
                                  m[row * 4 + 1] * m[row * 4 + 1] +
                                  m[row * 4 + 2] * m[row * 4 + 2]);
            *scp[row] = l ? l : 1.0f;
            if (l)
              for (int i = 0; i < 3; ++i) m[row * 4 + i] /= l;
          }
          anim.scale.push_back(KeyVec{time, sc});
          anim.rotation.push_back(KeyQuat{time, quat_from_matrix(m)});
          anim.translation.push_back(KeyVec{time, v3(m[12], m[13], m[14])});
        }
      }
    }
    if (!anim.name.empty()) set->animations.push_back(anim);
  }
  return set;
}
void frame_collect_named(Frame* f, std::vector<Frame*>* out) {
  if (!f) return;
  if (f->name && f->name[0]) out->push_back(f);
  frame_collect_named(f->first_child, out);
  frame_collect_named(f->sibling, out);
}
int x_load_hierarchy_doc(XDoc* doc, u32 flags, void* device, void* alloc,
                         void* /*user_data*/, Frame** frame_out,
                         void** controller_out) {
  if (!frame_out) return D3DERR_INVALIDCALL_;
  *frame_out = nullptr;
  if (controller_out) *controller_out = nullptr;
  Frame* root = nullptr;
  Frame* last = nullptr;
  double tps = 4800;
  std::vector<XNode*> sets;
  for (XNode* r : doc->roots) {
    if (r->type == "AnimTicksPerSecond" && !r->vals.empty())
      tps = r->vals[0].num;
    else if (r->type == "AnimationSet")
      sets.push_back(r);
    else if (r->type == "Frame") {
      Frame* f = x_build_frame(doc, r, flags, device, alloc);
      if (f) {
        if (last) last->sibling = f; else root = f;
        last = f;
      }
    }
  }
  if (!root) {  // bare meshes: SDK still returns a root frame holding them
    root = alloc_frame(alloc, nullptr);
    if (!root) return E_OUTOFMEMORY_;
    MeshContainer* last_c = nullptr;
    std::vector<XNode*> meshes;
    for (XNode* r : doc->roots) x_collect(r, "Mesh", &meshes);
    for (XNode* n : meshes) {
      XMeshResult r;
      if (!x_mesh_from_node(doc, n, flags, device, true, &r)) continue;
      MeshContainer* mc = alloc_container(
          alloc, n->name.empty() ? nullptr : n->name.c_str(), r.mesh,
          r.materials, r.skin);
      if (mc) {
        if (last_c) last_c->next = mc; else root->mesh_container = mc;
        last_c = mc;
      }
    }
    if (!root->mesh_container) return D3DXERR_INVALIDDATA_;
  }
  *frame_out = root;
  if (controller_out && !sets.empty()) {
    std::vector<Frame*> named;
    frame_collect_named(root, &named);
    Controller* c = controller_new((u32)std::max<size_t>(named.size(), 1),
                                   (u32)sets.size(), 10, 100);
    for (Frame* f : named)
      c->outputs.push_back(
          AnimOutput{f->name, f->matrix, nullptr, nullptr, nullptr});
    for (XNode* n : sets) c->sets.push_back(x_animation_set(n, tps));
    if (!c->sets.empty()) {
      c->tracks[0].set = c->sets[0];
      c->tracks[0].enable = 1;
    }
    *controller_out = c;
  }
  return S_OK_;
}
int x_load_hierarchy_mem(const void* data, u32 size, u32 flags, void* device,
                         void* alloc, void* user, Frame** frame,
                         void** controller) {
  XDoc* doc = x_parse(data, size);
  if (!doc) return D3DXERR_INVALIDDATA_;
  const int hr =
      x_load_hierarchy_doc(doc, flags, device, alloc, user, frame, controller);
  xdoc_release(doc);
  return hr;
}

// ----------------------------------------------------------- ID3DXFile ----
struct XFileObj {
  const void* vtbl;
  u32 ref = 1;
  std::map<std::string, Guid> templates;
};
struct XEnumObj {
  const void* vtbl;
  u32 ref = 1;
  XFileObj* file = nullptr;
  XDoc* doc = nullptr;
};
struct XDataObj {
  const void* vtbl;
  u32 ref = 1;
  XEnumObj* en = nullptr;
  XNode* node = nullptr;
  std::vector<u8> locked;
};
struct SaveNode {
  Guid type{};
  std::string name;
  std::vector<u8> data;
  std::vector<SaveNode*> children;
  ~SaveNode() {
    for (SaveNode* c : children) delete c;
  }
};
struct XSaveObj {
  const void* vtbl;
  u32 ref = 1;
  XFileObj* file = nullptr;
  std::string path;
  u32 format = 1;
  std::vector<SaveNode*> roots;
};
struct XSaveDataObj {
  const void* vtbl;
  u32 ref = 1;
  XSaveObj* save = nullptr;
  SaveNode* node = nullptr;
};
extern const void* g_xfile_vtbl[7];
extern const void* g_xenum_vtbl[8];
extern const void* g_xdata_vtbl[12];
extern const void* g_xsave_vtbl[6];
extern const void* g_xsavedata_vtbl[9];
XDataObj* xdata_new(XEnumObj* en, XNode* node) {
  XDataObj* d = new XDataObj();
  d->vtbl = g_xdata_vtbl;
  d->en = en;
  ++en->ref;
  d->node = node;
  return d;
}
template <typename T>
int simple_qi(void* self, const void*, void** out) {
  if (!out) return E_INVALIDARG_;
  ++((T*)self)->ref;
  *out = self;
  return S_OK_;
}
int TRT_GUEST_ABI xfile_QI(void* s, const void* i, void** o) {
  return simple_qi<XFileObj>(s, i, o);
}
u32 TRT_GUEST_ABI xfile_AR(void* s) { return ++((XFileObj*)s)->ref; }
u32 TRT_GUEST_ABI xfile_Rel(void* s) {
  XFileObj* f = (XFileObj*)s;
  if (--f->ref) return f->ref;
  delete f;
  return 0;
}
int TRT_GUEST_ABI xfile_CreateEnumObject(void* s, const void* src, u32 type,
                                         void** out) {
  if (!src || !out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  XDoc* doc = nullptr;
  if (type == 0 || type == 1) {  // FROMFILE / FROMWFILE
    u32 size = 0;
    u8* data = type == 0 ? read_guest_file_utf8((const char*)src, &size)
                         : read_guest_file_utf16((const u16*)src, &size);
    if (!data) return D3DXERR_INVALIDDATA_;
    doc = x_parse(data, size);
    free(data);
  } else if (type == 3) {  // FROMMEMORY: D3DXF_FILELOADMEMORY
    const void* mem = *(const void* const*)src;
    const size_t size = *(const size_t*)((const u8*)src + 8);
    doc = x_parse(mem, (u32)size);
  } else if (type == 2) {  // FROMRESOURCE
    void* module = *(void* const*)src;
    const void* name = *(const void* const*)((const u8*)src + 8);
    const void* rtype = *(const void* const*)((const u8*)src + 16);
    u8* data = nullptr;
    u32 size = 0;
    if (resource_to_mem(module, name, rtype, false, &data, &size) < 0)
      return D3DXERR_INVALIDDATA_;
    doc = x_parse(data, size);
    free(data);
  }
  if (!doc) return D3DXERR_INVALIDDATA_;
  for (auto& kv : ((XFileObj*)s)->templates) doc->templates[kv.first] = kv.second;
  XEnumObj* e = new XEnumObj();
  e->vtbl = g_xenum_vtbl;
  e->file = (XFileObj*)s;
  ++e->file->ref;
  e->doc = doc;
  *out = e;
  return S_OK_;
}
int TRT_GUEST_ABI xfile_CreateSaveObject(void* s, const void* data, u32 options,
                                         u32 format, void** out) {
  if (!data || !out) return D3DERR_INVALIDCALL_;
  XSaveObj* v = new XSaveObj();
  v->vtbl = g_xsave_vtbl;
  v->file = (XFileObj*)s;
  ++v->file->ref;
  v->format = format;
  if (options == 1) {  // wide filename
    const u16* w = (const u16*)data;
    while (*w) v->path.push_back((char)(*w++ & 0xff));
  } else {
    v->path = (const char*)data;
  }
  *out = v;
  return S_OK_;
}
int TRT_GUEST_ABI xfile_RegisterTemplates(void* s, const void* data,
                                          size_t size) {
  if (!data || !size) return D3DERR_INVALIDCALL_;
  // template-only text has no data roots, so tokenize and collect directly
  std::vector<XTok> toks;
  if (!x_tokenize_text((const u8*)data, size, &toks)) return D3DXERR_INVALIDDATA_;
  XDoc tmp;
  XParser p{toks, 0, &tmp, true};
  while (p.peek()) {
    if (p.peek()->kind == 0 && p.peek()->s == "template") {
      ++p.i;
      p.skip_template();
    } else {
      ++p.i;
    }
  }
  for (auto& kv : tmp.templates) ((XFileObj*)s)->templates[kv.first] = kv.second;
  return tmp.templates.empty() ? D3DXERR_INVALIDDATA_ : S_OK_;
}
int TRT_GUEST_ABI xfile_RegisterEnumTemplates(void* s, void* en) {
  if (!en) return D3DERR_INVALIDCALL_;
  for (auto& kv : ((XEnumObj*)en)->doc->templates)
    ((XFileObj*)s)->templates[kv.first] = kv.second;
  return S_OK_;
}
const void* g_xfile_vtbl[7] = {
    (const void*)&xfile_QI, (const void*)&xfile_AR, (const void*)&xfile_Rel,
    (const void*)&xfile_CreateEnumObject, (const void*)&xfile_CreateSaveObject,
    (const void*)&xfile_RegisterTemplates,
    (const void*)&xfile_RegisterEnumTemplates,
};
int TRT_GUEST_ABI xenum_QI(void* s, const void* i, void** o) {
  return simple_qi<XEnumObj>(s, i, o);
}
u32 TRT_GUEST_ABI xenum_AR(void* s) { return ++((XEnumObj*)s)->ref; }
u32 TRT_GUEST_ABI xenum_Rel(void* s) {
  XEnumObj* e = (XEnumObj*)s;
  if (--e->ref) return e->ref;
  xdoc_release(e->doc);
  xfile_Rel(e->file);
  delete e;
  return 0;
}
int TRT_GUEST_ABI xenum_GetFile(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = ((XEnumObj*)s)->file;
  ++((XEnumObj*)s)->file->ref;
  return S_OK_;
}
int TRT_GUEST_ABI xenum_GetChildren(void* s, size_t* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = ((XEnumObj*)s)->doc->roots.size();
  return S_OK_;
}
int TRT_GUEST_ABI xenum_GetChild(void* s, size_t i, void** out) {
  XEnumObj* e = (XEnumObj*)s;
  if (!out || i >= e->doc->roots.size()) return D3DERR_INVALIDCALL_;
  *out = xdata_new(e, e->doc->roots[i]);
  return S_OK_;
}
int TRT_GUEST_ABI xenum_GetDataObjectById(void*, const void*, void** out) {
  if (out) *out = nullptr;
  return D3DXERR_INVALIDDATA_;  // .x data objects carry no instance GUIDs here
}
int TRT_GUEST_ABI xenum_GetDataObjectByName(void* s, const char* name,
                                            void** out) {
  XEnumObj* e = (XEnumObj*)s;
  if (!name || !out) return D3DERR_INVALIDCALL_;
  XNode* n = xdoc_named(e->doc, name);
  if (!n) return D3DXERR_INVALIDDATA_;
  *out = xdata_new(e, n);
  return S_OK_;
}
const void* g_xenum_vtbl[8] = {
    (const void*)&xenum_QI, (const void*)&xenum_AR, (const void*)&xenum_Rel,
    (const void*)&xenum_GetFile, (const void*)&xenum_GetChildren,
    (const void*)&xenum_GetChild, (const void*)&xenum_GetDataObjectById,
    (const void*)&xenum_GetDataObjectByName,
};
int TRT_GUEST_ABI xdata_QI(void* s, const void* i, void** o) {
  return simple_qi<XDataObj>(s, i, o);
}
u32 TRT_GUEST_ABI xdata_AR(void* s) { return ++((XDataObj*)s)->ref; }
u32 TRT_GUEST_ABI xdata_Rel(void* s) {
  XDataObj* d = (XDataObj*)s;
  if (--d->ref) return d->ref;
  xenum_Rel(d->en);
  delete d;
  return 0;
}
int TRT_GUEST_ABI xdata_GetEnum(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = ((XDataObj*)s)->en;
  ++((XDataObj*)s)->en->ref;
  return S_OK_;
}
int TRT_GUEST_ABI xdata_GetName(void* s, char* name, size_t* size) {
  XDataObj* d = (XDataObj*)s;
  if (!size) return D3DERR_INVALIDCALL_;
  const size_t need = d->node->name.size() + 1;
  if (name) {
    if (*size < need) return D3DERR_INVALIDCALL_;
    memcpy(name, d->node->name.c_str(), need);
  }
  *size = need;
  return S_OK_;
}
int TRT_GUEST_ABI xdata_GetId(void*, void* guid) {
  if (!guid) return D3DERR_INVALIDCALL_;
  memset(guid, 0, 16);
  return S_OK_;
}
int TRT_GUEST_ABI xdata_Lock(void* s, size_t* size, const void** data) {
  XDataObj* d = (XDataObj*)s;
  if (!data) return D3DERR_INVALIDCALL_;
  // Template-order raw data: DWORDs, floats, and char* for strings,
  // exactly as dxfile lays a data object out.
  d->locked.clear();
  for (XVal& v : d->node->vals) {
    if (v.kind == 2) {
      while (d->locked.size() % 8) d->locked.push_back(0);
      const char* p = v.str.c_str();
      d->locked.insert(d->locked.end(), (const u8*)&p, (const u8*)&p + 8);
    } else if (v.kind == 1) {
      const float f = (float)v.num;
      d->locked.insert(d->locked.end(), (const u8*)&f, (const u8*)&f + 4);
    } else {
      const u32 u = (u32)(int)v.num;
      d->locked.insert(d->locked.end(), (const u8*)&u, (const u8*)&u + 4);
    }
  }
  if (size) *size = d->locked.size();
  *data = d->locked.empty() ? nullptr : d->locked.data();
  return S_OK_;
}
int TRT_GUEST_ABI xdata_Unlock(void*) { return S_OK_; }
int TRT_GUEST_ABI xdata_GetType(void* s, void* guid) {
  XDataObj* d = (XDataObj*)s;
  if (!guid) return D3DERR_INVALIDCALL_;
  memset(guid, 0, 16);
  auto it = d->en->doc->templates.find(d->node->type);
  if (it != d->en->doc->templates.end()) memcpy(guid, &it->second, 16);
  return S_OK_;
}
int TRT_GUEST_ABI xdata_IsReference(void* s) {
  return ((XDataObj*)s)->node->is_ref ? 1 : 0;
}
int TRT_GUEST_ABI xdata_GetChildren(void* s, size_t* out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = ((XDataObj*)s)->node->children.size();
  return S_OK_;
}
int TRT_GUEST_ABI xdata_GetChild(void* s, size_t i, void** out) {
  XDataObj* d = (XDataObj*)s;
  if (!out || i >= d->node->children.size()) return D3DERR_INVALIDCALL_;
  *out = xdata_new(d->en, d->node->children[i]);
  return S_OK_;
}
const void* g_xdata_vtbl[12] = {
    (const void*)&xdata_QI, (const void*)&xdata_AR, (const void*)&xdata_Rel,
    (const void*)&xdata_GetEnum, (const void*)&xdata_GetName,
    (const void*)&xdata_GetId, (const void*)&xdata_Lock,
    (const void*)&xdata_Unlock, (const void*)&xdata_GetType,
    (const void*)&xdata_IsReference, (const void*)&xdata_GetChildren,
    (const void*)&xdata_GetChild,
};
void save_write_node(FILE* f, XFileObj* file, SaveNode* n, int depth) {
  std::string type = "Data";
  for (auto& kv : file->templates)
    if (memcmp(&kv.second, &n->type, 16) == 0) type = kv.first;
  fprintf(f, "%*s%s %s {\n", depth * 2, "", type.c_str(), n->name.c_str());
  for (size_t i = 0; i + 4 <= n->data.size(); i += 4) {
    u32 v;
    memcpy(&v, n->data.data() + i, 4);
    fprintf(f, "%*s%u;\n", depth * 2 + 2, "", v);
  }
  for (SaveNode* c : n->children) save_write_node(f, file, c, depth + 1);
  fprintf(f, "%*s}\n", depth * 2, "");
}
int TRT_GUEST_ABI xsave_QI(void* s, const void* i, void** o) {
  return simple_qi<XSaveObj>(s, i, o);
}
u32 TRT_GUEST_ABI xsave_AR(void* s) { return ++((XSaveObj*)s)->ref; }
u32 TRT_GUEST_ABI xsave_Rel(void* s) {
  XSaveObj* v = (XSaveObj*)s;
  if (--v->ref) return v->ref;
  for (SaveNode* r : v->roots) delete r;
  xfile_Rel(v->file);
  delete v;
  return 0;
}
int TRT_GUEST_ABI xsave_GetFile(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = ((XSaveObj*)s)->file;
  ++((XSaveObj*)s)->file->ref;
  return S_OK_;
}
XSaveDataObj* savedata_new(XSaveObj* save, SaveNode* node) {
  XSaveDataObj* d = new XSaveDataObj();
  d->vtbl = g_xsavedata_vtbl;
  d->save = save;
  ++save->ref;
  d->node = node;
  return d;
}
SaveNode* save_node_new(const void* type, const char* name, size_t size,
                        const void* data) {
  SaveNode* n = new SaveNode();
  if (type) memcpy(&n->type, type, 16);
  n->name = name ? name : "";
  if (data && size) n->data.assign((const u8*)data, (const u8*)data + size);
  return n;
}
int TRT_GUEST_ABI xsave_AddDataObject(void* s, const void* type,
                                      const char* name, const void*, size_t size,
                                      const void* data, void** out) {
  XSaveObj* v = (XSaveObj*)s;
  SaveNode* n = save_node_new(type, name, size, data);
  v->roots.push_back(n);
  if (out) *out = savedata_new(v, n);
  return S_OK_;
}
int TRT_GUEST_ABI xsave_Save(void* s) {
  XSaveObj* v = (XSaveObj*)s;
  FILE* f = fopen(v->path.c_str(), "wb");
  if (!f) return E_FAIL_;
  fprintf(f, "xof 0303txt 0032\n");
  for (SaveNode* r : v->roots) save_write_node(f, v->file, r, 0);
  fclose(f);
  return S_OK_;
}
const void* g_xsave_vtbl[6] = {
    (const void*)&xsave_QI, (const void*)&xsave_AR, (const void*)&xsave_Rel,
    (const void*)&xsave_GetFile, (const void*)&xsave_AddDataObject,
    (const void*)&xsave_Save,
};
int TRT_GUEST_ABI xsavedata_QI(void* s, const void* i, void** o) {
  return simple_qi<XSaveDataObj>(s, i, o);
}
u32 TRT_GUEST_ABI xsavedata_AR(void* s) { return ++((XSaveDataObj*)s)->ref; }
u32 TRT_GUEST_ABI xsavedata_Rel(void* s) {
  XSaveDataObj* d = (XSaveDataObj*)s;
  if (--d->ref) return d->ref;
  xsave_Rel(d->save);
  delete d;
  return 0;
}
int TRT_GUEST_ABI xsavedata_GetSave(void* s, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = ((XSaveDataObj*)s)->save;
  ++((XSaveDataObj*)s)->save->ref;
  return S_OK_;
}
int TRT_GUEST_ABI xsavedata_GetName(void* s, char* name, size_t* size) {
  XSaveDataObj* d = (XSaveDataObj*)s;
  if (!size) return D3DERR_INVALIDCALL_;
  const size_t need = d->node->name.size() + 1;
  if (name) {
    if (*size < need) return D3DERR_INVALIDCALL_;
    memcpy(name, d->node->name.c_str(), need);
  }
  *size = need;
  return S_OK_;
}
int TRT_GUEST_ABI xsavedata_GetId(void*, void* guid) {
  if (!guid) return D3DERR_INVALIDCALL_;
  memset(guid, 0, 16);
  return S_OK_;
}
int TRT_GUEST_ABI xsavedata_GetType(void* s, void* guid) {
  if (!guid) return D3DERR_INVALIDCALL_;
  memcpy(guid, &((XSaveDataObj*)s)->node->type, 16);
  return S_OK_;
}
int TRT_GUEST_ABI xsavedata_AddDataObject(void* s, const void* type,
                                          const char* name, const void*,
                                          size_t size, const void* data,
                                          void** out) {
  XSaveDataObj* d = (XSaveDataObj*)s;
  SaveNode* n = save_node_new(type, name, size, data);
  d->node->children.push_back(n);
  if (out) *out = savedata_new(d->save, n);
  return S_OK_;
}
int TRT_GUEST_ABI xsavedata_AddDataReference(void* s, const char* name,
                                             const void*) {
  XSaveDataObj* d = (XSaveDataObj*)s;
  if (!name) return D3DERR_INVALIDCALL_;
  SaveNode* n = new SaveNode();
  n->name = name;
  d->node->children.push_back(n);
  return S_OK_;
}
const void* g_xsavedata_vtbl[9] = {
    (const void*)&xsavedata_QI, (const void*)&xsavedata_AR,
    (const void*)&xsavedata_Rel, (const void*)&xsavedata_GetSave,
    (const void*)&xsavedata_GetName, (const void*)&xsavedata_GetId,
    (const void*)&xsavedata_GetType, (const void*)&xsavedata_AddDataObject,
    (const void*)&xsavedata_AddDataReference,
};

}  // namespace

extern "C" {

int trt_d3dx9_mesh_from_data(void* device, const void* verts,
                             unsigned vert_count, unsigned fvf,
                             const unsigned short* indices,
                             unsigned face_count, void** out) {
  if (!out) return D3DERR_INVALIDCALL_;
  *out = nullptr;
  if (!device || !verts || !vert_count || !indices || !face_count)
    return D3DERR_INVALIDCALL_;
  std::vector<DeclElem> decl;
  if (!decl_from_fvf(fvf, &decl)) return D3DERR_INVALIDCALL_;
  Mesh* m = mesh_new(device, MESH_MANAGED, fvf, decl, face_count, vert_count);
  if (!m) return E_OUTOFMEMORY_;
  memcpy(m->verts.data(), verts, (size_t)vert_count * m->stride);
  for (u32 i = 0; i < face_count * 3; ++i) msetidx(m, i, indices[i]);
  *out = m;
  return S_OK_;
}

int TRT_GUEST_ABI dx_CreateMesh(u32 face_count, u32 vertex_count, u32 flags,
                                const void* declaration, void* device,
                                void** mesh) {
  if (!mesh) return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  std::vector<DeclElem> decl;
  if (!device || !face_count || !vertex_count || !parse_decl(declaration, &decl))
    return D3DERR_INVALIDCALL_;
  Mesh* m = mesh_new(device, flags, 0, decl, face_count, vertex_count);
  if (!m) return E_OUTOFMEMORY_;
  *mesh = m;
  return S_OK_;
}
int TRT_GUEST_ABI dx_CreateMeshFVF(u32 face_count, u32 vertex_count, u32 flags,
                                   u32 fvf, void* device, void** mesh) {
  if (!mesh) return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  std::vector<DeclElem> decl;
  if (!device || !face_count || !vertex_count || !decl_from_fvf(fvf, &decl))
    return D3DERR_INVALIDCALL_;
  Mesh* m = mesh_new(device, flags, fvf, decl, face_count, vertex_count);
  if (!m) return E_OUTOFMEMORY_;
  *mesh = m;
  return S_OK_;
}
int TRT_GUEST_ABI dx_CreateSkinInfo(u32 vertex_count, const void* declaration,
                                    u32 bone_count, void** skin_info) {
  if (!skin_info) return D3DERR_INVALIDCALL_;
  *skin_info = nullptr;
  std::vector<DeclElem> decl;
  if (!vertex_count || !parse_decl(declaration, &decl))
    return D3DERR_INVALIDCALL_;
  *skin_info = skin_new(vertex_count, 0, decl, bone_count);
  return S_OK_;
}
int TRT_GUEST_ABI dx_CreateSkinInfoFVF(u32 vertex_count, u32 fvf,
                                       u32 bone_count, void** skin_info) {
  if (!skin_info) return D3DERR_INVALIDCALL_;
  *skin_info = nullptr;
  std::vector<DeclElem> decl;
  if (!vertex_count || !decl_from_fvf(fvf, &decl)) return D3DERR_INVALIDCALL_;
  *skin_info = skin_new(vertex_count, fvf, decl, bone_count);
  return S_OK_;
}

int TRT_GUEST_ABI dx_CreateBox(void* device, float width, float height,
                               float depth, void** mesh, void** adjacency) {
  if (!device || !mesh || width < 0 || height < 0 || depth < 0)
    return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  const float x = width / 2, y = height / 2, z = depth / 2;
  ShapeBuilder b;
  // six faces, four vertices each, outward normals (24 verts / 12 faces)
  struct Face { Vec3 n, c[4]; };
  const Face faces[6] = {
      {v3(0, 0, -1), {v3(-x, y, -z), v3(x, y, -z), v3(x, -y, -z), v3(-x, -y, -z)}},
      {v3(0, 0, 1), {v3(x, y, z), v3(-x, y, z), v3(-x, -y, z), v3(x, -y, z)}},
      {v3(-1, 0, 0), {v3(-x, y, z), v3(-x, y, -z), v3(-x, -y, -z), v3(-x, -y, z)}},
      {v3(1, 0, 0), {v3(x, y, -z), v3(x, y, z), v3(x, -y, z), v3(x, -y, -z)}},
      {v3(0, 1, 0), {v3(-x, y, z), v3(x, y, z), v3(x, y, -z), v3(-x, y, -z)}},
      {v3(0, -1, 0), {v3(-x, -y, -z), v3(x, -y, -z), v3(x, -y, z), v3(-x, -y, z)}},
  };
  for (const Face& f : faces) {
    u32 v[4];
    for (int i = 0; i < 4; ++i) v[i] = b.vert(f.c[i], f.n);
    b.quad(v[0], v[1], v[2], v[3]);
  }
  return shape_finish(device, b, mesh, adjacency);
}
int TRT_GUEST_ABI dx_CreateSphere(void* device, float radius, u32 slices,
                                  u32 stacks, void** mesh, void** adjacency) {
  if (!device || !mesh || radius < 0 || slices < 3 || stacks < 2)
    return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  ShapeBuilder b;
  std::vector<std::vector<u32>> rings;
  for (u32 j = 0; j <= stacks; ++j) {
    const double phi = PI_ * j / stacks;  // 0 at +Y
    std::vector<u32> ring;
    for (u32 i = 0; i <= slices; ++i) {
      const double th = 2.0 * PI_ * i / slices;
      const Vec3 n = v3((float)(sin(phi) * cos(th)), (float)cos(phi),
                        (float)(sin(phi) * sin(th)));
      ring.push_back(b.vert(vmul(n, radius), n));
    }
    rings.push_back(ring);
  }
  b.grid(rings, true);
  return shape_finish(device, b, mesh, adjacency);
}
int TRT_GUEST_ABI dx_CreateCylinder(void* device, float radius1, float radius2,
                                    float length, u32 slices, u32 stacks,
                                    void** mesh, void** adjacency) {
  if (!device || !mesh || radius1 < 0 || radius2 < 0 || slices < 3 || !stacks)
    return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  ShapeBuilder b;
  // axis is Z, radius1 at -length/2 (SDK), capped at both ends
  std::vector<std::vector<u32>> rings;
  const float slope = length != 0 ? (radius1 - radius2) / length : 0;
  for (u32 j = 0; j <= stacks; ++j) {
    const float t = (float)j / stacks;
    const float r = radius1 + (radius2 - radius1) * t;
    const float z = -length / 2 + length * t;
    std::vector<u32> ring;
    for (u32 i = 0; i <= slices; ++i) {
      const double a = 2.0 * PI_ * i / slices;
      const float c = (float)cos(a), s = (float)sin(a);
      ring.push_back(b.vert(v3(r * c, r * s, z), v3(c, s, slope)));
    }
    rings.push_back(ring);
  }
  b.grid(rings, false);
  for (int cap = 0; cap < 2; ++cap) {
    const float r = cap ? radius2 : radius1;
    const float z = cap ? length / 2 : -length / 2;
    const Vec3 n = v3(0, 0, cap ? 1.0f : -1.0f);
    const u32 center = b.vert(v3(0, 0, z), n);
    std::vector<u32> rim;
    for (u32 i = 0; i <= slices; ++i) {
      const double a = 2.0 * PI_ * i / slices;
      rim.push_back(b.vert(v3(r * (float)cos(a), r * (float)sin(a), z), n));
    }
    for (u32 i = 0; i < slices; ++i)
      if (cap) b.tri(center, rim[i], rim[i + 1]);
      else b.tri(center, rim[i + 1], rim[i]);
  }
  return shape_finish(device, b, mesh, adjacency);
}
int TRT_GUEST_ABI dx_CreatePolygon(void* device, float length, u32 sides,
                                   void** mesh, void** adjacency) {
  if (!device || !mesh || length < 0 || sides < 3) return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  ShapeBuilder b;
  const float r = (float)(length / (2.0 * sin(PI_ / sides)));
  const u32 center = b.vert(v3(0, 0, 0), v3(0, 0, 1));
  std::vector<u32> rim;
  for (u32 i = 0; i < sides; ++i) {
    const double a = 2.0 * PI_ * i / sides;
    rim.push_back(b.vert(v3(r * (float)cos(a), r * (float)sin(a), 0),
                         v3(0, 0, 1)));
  }
  for (u32 i = 0; i < sides; ++i) b.tri(center, rim[i], rim[(i + 1) % sides]);
  return shape_finish(device, b, mesh, adjacency);
}
int TRT_GUEST_ABI dx_CreateTorus(void* device, float inner_radius,
                                 float outer_radius, u32 sides, u32 rings,
                                 void** mesh, void** adjacency) {
  if (!device || !mesh || inner_radius < 0 || outer_radius < inner_radius ||
      sides < 3 || rings < 3)
    return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  ShapeBuilder b;
  const float ring_r = (inner_radius + outer_radius) / 2;
  const float tube_r = (outer_radius - inner_radius) / 2;
  std::vector<std::vector<u32>> grid;
  for (u32 j = 0; j <= rings; ++j) {
    const double a = 2.0 * PI_ * j / rings;
    std::vector<u32> ring;
    for (u32 i = 0; i <= sides; ++i) {
      const double t = 2.0 * PI_ * i / sides;
      const Vec3 n = v3((float)(cos(t) * cos(a)), (float)(cos(t) * sin(a)),
                        (float)sin(t));
      const Vec3 c = v3(ring_r * (float)cos(a), ring_r * (float)sin(a), 0);
      ring.push_back(b.vert(vadd(c, vmul(n, tube_r)), n));
    }
    grid.push_back(ring);
  }
  b.grid(grid, false);
  return shape_finish(device, b, mesh, adjacency);
}
int TRT_GUEST_ABI dx_CreateTeapot(void* device, void** mesh, void** adjacency) {
  if (!device || !mesh) return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  // Real teapot geometry at the SDK's scale (about 3 units wide, base near
  // y=0): lathe body + lid + knob, swept spout and handle tubes. Wine's
  // D3DXCreateTeapot returns a 4x4 sphere; this is an actual teapot,
  // though not the SDK's exact Utah Bezier tessellation.
  ShapeBuilder b;
  const std::vector<std::pair<float, float>> body = {
      {0.0f, 0.0f},   {1.05f, 0.0f},  {1.28f, 0.08f}, {1.48f, 0.30f},
      {1.58f, 0.62f}, {1.56f, 0.95f}, {1.44f, 1.28f}, {1.24f, 1.52f},
      {1.02f, 1.68f}, {0.92f, 1.78f}, {0.95f, 1.86f}, {0.88f, 1.92f},
  };
  lathe(b, body, 40, v3(0, 0, 0));
  const std::vector<std::pair<float, float>> lid = {
      {0.90f, 1.90f}, {0.84f, 2.00f}, {0.66f, 2.12f}, {0.42f, 2.20f},
      {0.18f, 2.25f}, {0.10f, 2.30f}, {0.16f, 2.42f}, {0.12f, 2.54f},
      {0.0f, 2.60f},
  };
  lathe(b, lid, 40, v3(0, 0, 0));
  // spout: rising tapered tube on +X
  std::vector<Vec3> spout;
  std::vector<float> spout_r;
  for (int i = 0; i <= 14; ++i) {
    const float t = i / 14.0f;
    spout.push_back(v3(1.15f + 1.25f * t,
                       0.62f + 1.55f * t * t * (3 - 2 * t) + 0.25f * t, 0));
    spout_r.push_back(0.34f * (1 - t) + 0.13f * t);
  }
  tube(b, spout, spout_r, 20);
  // handle: C curve on -X from shoulder to lower body
  std::vector<Vec3> handle;
  std::vector<float> handle_r;
  for (int i = 0; i <= 18; ++i) {
    const double a = PI_ * (0.5 - (double)i / 18.0);  // top to bottom
    handle.push_back(v3(-1.28f - 0.78f * (float)sin(PI_ * i / 18.0),
                        1.12f + 0.78f * (float)sin(a), 0));
    handle_r.push_back(0.11f);
  }
  tube(b, handle, handle_r, 16);
  return shape_finish(device, b, mesh, adjacency);
}

int TRT_GUEST_ABI dx_ComputeNormals(void* mesh, const u32* adjacency) {
  Mesh* m = as_mesh(mesh);
  if (!m) return D3DERR_INVALIDCALL_;
  return compute_normals(m, adjacency);
}
int TRT_GUEST_ABI dx_ComputeTangentFrameEx(
    void* mesh_in, u32 texture_semantic, u32 texture_idx, u32 u_semantic,
    u32 u_idx, u32 v_semantic, u32 v_idx, u32 normal_semantic, u32 normal_idx,
    u32 flags, const u32* adjacency, float partial_edge_threshold,
    float singular_point_threshold, float normal_edge_threshold,
    void** mesh_out, void** vertex_mapping) {
  (void)adjacency;
  (void)partial_edge_threshold;
  (void)singular_point_threshold;
  (void)normal_edge_threshold;
  Mesh* in = as_mesh(mesh_in);
  if (!in) return D3DERR_INVALIDCALL_;
  const u32 kDefault = 0xffffffffu;
  const bool in_place = (flags & 0x0400u) != 0;  // GENERATE_IN_PLACE
  if (!in_place && !mesh_out) return D3DERR_INVALIDCALL_;
  if (mesh_out) *mesh_out = nullptr;
  const DeclElem* tex = find_elem(
      in->decl,
      (u8)(texture_semantic == kDefault ? USG_TEXCOORD : texture_semantic),
      (u8)texture_idx);
  if ((u_semantic != kDefault || v_semantic != kDefault) && !tex)
    return D3DERR_INVALIDCALL_;
  Mesh* m = in;
  if (!in_place) {
    std::vector<DeclElem> decl = in->decl;
    u32 off = decl_stride(decl);
    auto ensure = [&](u32 semantic, u32 idx) {
      if (semantic == kDefault) return;
      if (!find_elem(decl, (u8)semantic, (u8)idx)) {
        decl.push_back(DeclElem{0, (u16)off, TY_FLOAT3, 0, (u8)semantic,
                                (u8)idx});
        off += 12;
      }
    };
    ensure(u_semantic, u_idx);
    ensure(v_semantic, v_idx);
    ensure(normal_semantic, normal_idx);
    m = mesh_clone_layout(in, in->options, decl, 0, nullptr);
    if (!m) return E_OUTOFMEMORY_;
  }
  auto elem = [&](u32 semantic, u32 idx) -> const DeclElem* {
    return semantic == kDefault ? nullptr
                                : find_elem(m->decl, (u8)semantic, (u8)idx);
  };
  const DeclElem* ue = elem(u_semantic, u_idx);
  const DeclElem* ve = elem(v_semantic, v_idx);
  const DeclElem* ne = elem(normal_semantic, normal_idx);
  if ((u_semantic != kDefault && !ue) || (v_semantic != kDefault && !ve) ||
      (normal_semantic != kDefault && !ne)) {
    if (!in_place) delete m;
    return D3DERR_INVALIDCALL_;
  }
  if (ne && (flags & 0x0200u)) {  // CALCULATE_NORMALS
    const DeclElem* own = find_elem(m->decl, USG_NORMAL, 0);
    if (own && own->offset == ne->offset) compute_normals(m, nullptr);
  }
  if ((ue || ve) && tex) {
    const DeclElem* mtex = find_elem(m->decl, tex->usage, tex->usage_index);
    std::vector<Vec3> tan(m->nverts, v3(0, 0, 0)), bin(m->nverts, v3(0, 0, 0));
    for (u32 f = 0; f < m->nfaces; ++f) {
      const u32 id[3] = {midx(m, f * 3), midx(m, f * 3 + 1), midx(m, f * 3 + 2)};
      if (id[0] >= m->nverts || id[1] >= m->nverts || id[2] >= m->nverts)
        continue;
      const Vec3 p0 = mesh_pos(m, id[0]), p1 = mesh_pos(m, id[1]),
                 p2 = mesh_pos(m, id[2]);
      float uv[3][2];
      for (int i = 0; i < 3; ++i)
        memcpy(uv[i], mvertc(m, id[i]) + mtex->offset, 8);
      const float du1 = uv[1][0] - uv[0][0], dv1 = uv[1][1] - uv[0][1];
      const float du2 = uv[2][0] - uv[0][0], dv2 = uv[2][1] - uv[0][1];
      const float det = du1 * dv2 - du2 * dv1;
      if (fabsf(det) < 1e-12f) continue;
      const float r = 1.0f / det;
      Vec3 t = vmul(vsub(vmul(vsub(p1, p0), dv2), vmul(vsub(p2, p0), dv1)), r);
      Vec3 bb = vmul(vsub(vmul(vsub(p2, p0), du1), vmul(vsub(p1, p0), du2)), r);
      if (flags & 0x0080u) {  // WEIGHT_EQUAL
        t = vnorm(t);
        bb = vnorm(bb);
      }
      for (u32 v : id) {
        tan[v] = vadd(tan[v], t);
        bin[v] = vadd(bin[v], bb);
      }
    }
    const DeclElem* nrm = find_elem(m->decl, USG_NORMAL, 0);
    for (u32 i = 0; i < m->nverts; ++i) {
      Vec3 t = tan[i], bb = bin[i];
      if (nrm && !(flags & 0x0008u)) {  // orthogonalize unless told not to
        Vec3 n;
        memcpy(&n, mvertc(m, i) + nrm->offset, 12);
        t = vsub(t, vmul(n, vdot(n, t)));
        bb = vsub(bb, vmul(n, vdot(n, bb)));
        if (!(flags & 0x0010u)) bb = vsub(bb, vmul(vnorm(t), vdot(vnorm(t), bb)));
      }
      if (!(flags & 0x0004u)) {  // normalize partials
        t = vnorm(t);
        bb = vnorm(bb);
      }
      if (ue) memcpy(mvert(m, i) + ue->offset, &t, 12);
      if (ve) memcpy(mvert(m, i) + ve->offset, &bb, 12);
    }
  }
  m->dirty = true;
  if (vertex_mapping) {
    std::vector<u32> map(m->nverts);
    for (u32 i = 0; i < m->nverts; ++i) map[i] = i;
    *vertex_mapping = make_buffer(map.data(), (u32)map.size() * 4);
  }
  if (!in_place && mesh_out) *mesh_out = m;
  return S_OK_;
}
int TRT_GUEST_ABI dx_ValidMesh(void* mesh, const u32*, void** errors) {
  Mesh* m = as_mesh(mesh);
  if (!m) return D3DERR_INVALIDCALL_;
  const MeshProblems p = analyse_mesh(m);
  const bool valid = !p.bad_index && !p.degenerate && !p.backfacing &&
                     !p.nonmanifold && !p.bowtie;
  if (errors) *errors = valid ? nullptr : problems_buffer(p);
  return valid ? S_OK_ : D3DXERR_INVALIDMESH_;
}
int TRT_GUEST_ABI dx_CleanMesh(u32 clean_type, void* mesh_in,
                               const u32* adjacency_in, void** mesh_out,
                               u32* adjacency_out, void** errors) {
  (void)adjacency_in;
  Mesh* in = as_mesh(mesh_in);
  if (!in || !mesh_out) return D3DERR_INVALIDCALL_;
  *mesh_out = nullptr;
  Mesh* m = mesh_copy(in);
  if (!m) return E_OUTOFMEMORY_;
  // drop degenerate / out-of-range faces and duplicate (backfacing) faces
  std::vector<char> keep(m->nfaces, 1);
  std::map<std::vector<u32>, u32> seen;
  for (u32 f = 0; f < m->nfaces; ++f) {
    u32 v[3] = {midx(m, f * 3), midx(m, f * 3 + 1), midx(m, f * 3 + 2)};
    if (v[0] >= m->nverts || v[1] >= m->nverts || v[2] >= m->nverts ||
        v[0] == v[1] || v[1] == v[2] || v[0] == v[2] ||
        vlen(face_normal(m, f)) == 0) {
      keep[f] = 0;
      continue;
    }
    if (clean_type & 1) {  // D3DXCLEAN_BACKFACING
      std::vector<u32> key(v, v + 3);
      std::sort(key.begin(), key.end());
      if (++seen[key] > 1) keep[f] = 0;
    }
  }
  mesh_filter_faces(m, keep);
  if (clean_type & 2) split_bowties(m);  // D3DXCLEAN_BOWTIES
  if (errors) *errors = nullptr;
  if (adjacency_out) compute_adjacency(m, nullptr, adjacency_out);
  *mesh_out = m;
  return S_OK_;
}
int TRT_GUEST_ABI dx_WeldVertices(void* mesh, u32 flags, const float* epsilons,
                                  const u32* adjacency_in, u32* adjacency_out,
                                  u32* face_remap_out,
                                  void** vertex_remap_out) {
  (void)adjacency_in;
  Mesh* m = as_mesh(mesh);
  if (!m || !epsilons) return D3DERR_INVALIDCALL_;
  const bool partial = (flags & 2) != 0;       // WELDPARTIALMATCHES
  const bool keep_verts = (flags & 4) != 0;    // DONOTREMOVEVERTICES
  std::vector<u32> rep(m->nverts);
  for (u32 i = 0; i < m->nverts; ++i) rep[i] = i;
  // candidates sorted by x, epsilon window on position
  std::vector<u32> order(m->nverts);
  for (u32 i = 0; i < m->nverts; ++i) order[i] = i;
  std::sort(order.begin(), order.end(), [&](u32 a, u32 b) {
    return mesh_pos(m, a).x < mesh_pos(m, b).x;
  });
  for (size_t i = 0; i < order.size(); ++i) {
    if (rep[order[i]] != order[i]) continue;
    for (size_t j = i + 1; j < order.size(); ++j) {
      if (mesh_pos(m, order[j]).x - mesh_pos(m, order[i]).x > epsilons[0] &&
          epsilons[0] >= 0)
        break;
      if (rep[order[j]] == order[j] &&
          verts_match(m, order[i], order[j], epsilons, partial))
        rep[order[j]] = order[i];
    }
  }
  for (u32 i = 0; i < m->nfaces * 3; ++i)
    if (midx(m, i) < m->nverts) msetidx(m, i, rep[midx(m, i)]);
  std::vector<u32> remap;
  if (keep_verts) {
    remap.resize(m->nverts);
    for (u32 i = 0; i < m->nverts; ++i) remap[i] = i;
  } else {
    std::vector<u32> faces(m->nfaces), verts;
    for (u32 i = 0; i < m->nfaces; ++i) faces[i] = i;
    for (u32 i = 0; i < m->nverts; ++i)
      if (rep[i] == i) verts.push_back(i);
    for (u32 i = 0; i < m->nverts; ++i)
      if (rep[i] != i) verts.push_back(i);
    mesh_reorder(m, faces, verts, true, &remap);
  }
  if (face_remap_out)
    for (u32 i = 0; i < m->nfaces; ++i) face_remap_out[i] = i;
  if (vertex_remap_out)
    *vertex_remap_out = make_buffer(remap.data(), (u32)remap.size() * 4);
  if (adjacency_out) compute_adjacency(m, nullptr, adjacency_out);
  m->dirty = true;
  return S_OK_;
}
int TRT_GUEST_ABI dx_OptimizeFaces(const void* indices, u32 face_count,
                                   u32 vertex_count, int idx_32bit,
                                   u32* face_remap) {
  if (!indices || !face_count || !vertex_count || !face_remap)
    return D3DERR_INVALIDCALL_;
  if (!idx_32bit && face_count >= 65536) return D3DERR_INVALIDCALL_;
  std::vector<u32> idx(face_count * 3);
  for (size_t i = 0; i < idx.size(); ++i)
    idx[i] = idx_32bit ? ((const u32*)indices)[i] : ((const u16*)indices)[i];
  const std::vector<u32> order =
      cache_face_order(idx, face_count, vertex_count, nullptr);
  memcpy(face_remap, order.data(), face_count * 4);
  return S_OK_;
}
int TRT_GUEST_ABI dx_OptimizeVertices(const void* indices, u32 face_count,
                                      u32 vertex_count, int idx_32bit,
                                      u32* vertex_remap) {
  if (!indices || !face_count || !vertex_count || !vertex_remap)
    return D3DERR_INVALIDCALL_;
  std::vector<u32> idx(face_count * 3);
  for (size_t i = 0; i < idx.size(); ++i)
    idx[i] = idx_32bit ? ((const u32*)indices)[i] : ((const u16*)indices)[i];
  const std::vector<u32> order = first_use_vertex_order(idx, vertex_count);
  memcpy(vertex_remap, order.data(), vertex_count * 4);
  return S_OK_;
}
int TRT_GUEST_ABI dx_Intersect(void* mesh, const float* ray_pos,
                               const float* ray_dir, int* hit, u32* face_idx,
                               float* u, float* v, float* distance,
                               void** hits, u32* hit_count) {
  return intersect_common(as_mesh(mesh), false, 0, ray_pos, ray_dir, hit,
                          face_idx, u, v, distance, hits, hit_count);
}
int TRT_GUEST_ABI dx_IntersectSubset(void* mesh, u32 attribute_id,
                                     const float* ray_pos, const float* ray_dir,
                                     int* hit, u32* face_idx, float* u,
                                     float* v, float* distance, void** hits,
                                     u32* hit_count) {
  return intersect_common(as_mesh(mesh), true, attribute_id, ray_pos, ray_dir,
                          hit, face_idx, u, v, distance, hits, hit_count);
}
int TRT_GUEST_ABI dx_ConvertMeshSubsetToSingleStrip(void* mesh_in,
                                                    u32 attribute_id,
                                                    u32 ib_flags,
                                                    void** index_buffer,
                                                    u32* index_count) {
  (void)ib_flags;
  Mesh* m = as_mesh(mesh_in);
  if (!m || !index_buffer || !index_count) return D3DERR_INVALIDCALL_;
  *index_buffer = nullptr;
  const std::vector<u32> strip = single_strip(m, attribute_id);
  if (strip.empty() || !device_usable(m->device)) return D3DERR_INVALIDCALL_;
  const bool idx32 = (m->options & MESH_32BIT) != 0;
  void* ib = nullptr;
  auto fn = com_fn<int (TRT_GUEST_ABI*)(void*, u32, u32, u32, u32, void**,
                                        void**)>(m->device, 27);
  const int hr = fn(m->device, (u32)strip.size() * (idx32 ? 4 : 2), 0,
                    idx32 ? 102u : 101u, 1, &ib, nullptr);
  if (hr < 0 || !ib) return hr < 0 ? hr : E_FAIL_;
  void* p = nullptr;
  if (com_fn<int (TRT_GUEST_ABI*)(void*, u32, u32, void**, u32)>(ib, 11)(
          ib, 0, 0, &p, 0) < 0 ||
      !p)
    return E_FAIL_;
  for (size_t i = 0; i < strip.size(); ++i)
    if (idx32) ((u32*)p)[i] = strip[i];
    else ((u16*)p)[i] = (u16)strip[i];
  com_fn<int (TRT_GUEST_ABI*)(void*)>(ib, 12)(ib);
  *index_buffer = ib;
  *index_count = (u32)strip.size();
  return S_OK_;
}
int TRT_GUEST_ABI dx_TessellateNPatches(void* mesh_in, const u32* adjacency_in,
                                        float segment_count, int quad_interp,
                                        void** mesh_out,
                                        void** adjacency_out) {
  (void)adjacency_in;
  (void)quad_interp;
  Mesh* in = as_mesh(mesh_in);
  if (!in || !mesh_out || segment_count < 1.0f) return D3DERR_INVALIDCALL_;
  *mesh_out = nullptr;
  const u32 n = std::max<u32>(1, (u32)(segment_count + 0.5f));
  // PN triangles (Vlachos et al.): cubic Bezier position patch from vertex
  // normals, quadratic normal patch, other attributes barycentric.
  const u32 verts_per = (n + 1) * (n + 2) / 2;
  Mesh* m = mesh_new(in->device, in->options, in->fvf, in->decl,
                     in->nfaces * n * n, in->nfaces * verts_per);
  if (!m) return E_OUTOFMEMORY_;
  const DeclElem* ne = find_elem(in->decl, USG_NORMAL, 0);
  u32 poff = 0;
  mesh_pos_off(in, &poff);
  auto project = [](Vec3 p, Vec3 anchor, Vec3 nrm) {
    return vsub(p, vmul(nrm, vdot(vsub(p, anchor), nrm)));
  };
  for (u32 f = 0; f < in->nfaces; ++f) {
    const u32 id[3] = {midx(in, f * 3), midx(in, f * 3 + 1),
                       midx(in, f * 3 + 2)};
    Vec3 P[3], N[3];
    for (int i = 0; i < 3; ++i) {
      P[i] = mesh_pos(in, id[i]);
      N[i] = vnorm(face_normal(in, f));
      if (ne) memcpy(&N[i], mvertc(in, id[i]) + ne->offset, 12);
      N[i] = vnorm(N[i]);
    }
    // Bezier control points b300 b030 b003 / b210 b120 b021 b012 b102 b201 / b111
    Vec3 b210 = project(vmul(vadd(vmul(P[0], 2), P[1]), 1.0f / 3), P[0], N[0]);
    Vec3 b120 = project(vmul(vadd(P[0], vmul(P[1], 2)), 1.0f / 3), P[1], N[1]);
    Vec3 b021 = project(vmul(vadd(vmul(P[1], 2), P[2]), 1.0f / 3), P[1], N[1]);
    Vec3 b012 = project(vmul(vadd(P[1], vmul(P[2], 2)), 1.0f / 3), P[2], N[2]);
    Vec3 b102 = project(vmul(vadd(vmul(P[2], 2), P[0]), 1.0f / 3), P[2], N[2]);
    Vec3 b201 = project(vmul(vadd(P[2], vmul(P[0], 2)), 1.0f / 3), P[0], N[0]);
    Vec3 edge = vmul(vadd(vadd(vadd(b210, b120), vadd(b021, b012)),
                          vadd(b102, b201)),
                     1.0f / 6);
    Vec3 center = vmul(vadd(vadd(P[0], P[1]), P[2]), 1.0f / 3);
    Vec3 b111 = vadd(edge, vmul(vsub(edge, center), 0.5f));
    std::map<std::pair<u32, u32>, u32> grid;
    u32 at = f * verts_per;
    for (u32 i = 0; i <= n; ++i)
      for (u32 j = 0; j + i <= n; ++j) {
        const float w = (float)i / n, u = (float)j / n, v = 1 - u - w;
        // v=P0, u=P1, w=P2
        Vec3 p = v3(0, 0, 0);
        auto term = [&](Vec3 c, float k) { p = vadd(p, vmul(c, k)); };
        term(P[0], v * v * v);
        term(P[1], u * u * u);
        term(P[2], w * w * w);
        term(b210, 3 * v * v * u);
        term(b120, 3 * v * u * u);
        term(b021, 3 * u * u * w);
        term(b012, 3 * u * w * w);
        term(b102, 3 * w * w * v);
        term(b201, 3 * w * v * v);
        term(b111, 6 * u * v * w);
        u8* d = mvert(m, at);
        interp_vertex(in, id[0], id[1], id[2], v, u, w, d);
        memcpy(d + poff, &p, 12);
        if (ne) {
          Vec3 nrm = vnorm(vadd(vadd(vmul(N[0], v), vmul(N[1], u)),
                                vmul(N[2], w)));
          memcpy(d + ne->offset, &nrm, 12);
        }
        grid[std::make_pair(i, j)] = at++;
      }
    u32 face = f * n * n;
    for (u32 i = 0; i < n; ++i)
      for (u32 j = 0; j + i < n; ++j) {
        const u32 a = grid[std::make_pair(i, j)];
        const u32 bb = grid[std::make_pair(i, j + 1)];
        const u32 c = grid[std::make_pair(i + 1, j)];
        msetidx(m, face * 3, a);
        msetidx(m, face * 3 + 1, bb);
        msetidx(m, face * 3 + 2, c);
        m->attrs[face++] = in->attrs[f];
        if (j + i + 1 < n) {
          const u32 d = grid[std::make_pair(i + 1, j + 1)];
          msetidx(m, face * 3, bb);
          msetidx(m, face * 3 + 1, d);
          msetidx(m, face * 3 + 2, c);
          m->attrs[face++] = in->attrs[f];
        }
      }
  }
  if (adjacency_out) {
    std::vector<u32> adj(m->nfaces * 3);
    const std::vector<u32> reps = position_point_reps(m, 1e-6f);
    compute_adjacency(m, reps.data(), adj.data());
    *adjacency_out = make_buffer(adj.data(), (u32)adj.size() * 4);
  }
  *mesh_out = m;
  return S_OK_;
}

int TRT_GUEST_ABI dx_LoadMeshFromXInMemory(const void* data, u32 data_size,
                                           u32 flags, void* device,
                                           void** adjacency, void** materials,
                                           void** effect_instances,
                                           u32* material_count, void** mesh) {
  if (!device) return D3DERR_INVALIDCALL_;
  return x_load_mesh_mem(data, data_size, flags, device, adjacency, materials,
                         effect_instances, material_count, mesh);
}
int TRT_GUEST_ABI dx_LoadMeshFromXA(const char* filename, u32 flags,
                                    void* device, void** adjacency,
                                    void** materials, void** effect_instances,
                                    u32* material_count, void** mesh) {
  if (!filename || !device || !mesh) return D3DERR_INVALIDCALL_;
  u32 size = 0;
  u8* data = read_guest_file_utf8(filename, &size);
  if (!data) return D3DXERR_INVALIDDATA_;
  const int hr = x_load_mesh_mem(data, size, flags, device, adjacency,
                                 materials, effect_instances, material_count,
                                 mesh);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadMeshFromXW(const u16* filename, u32 flags,
                                    void* device, void** adjacency,
                                    void** materials, void** effect_instances,
                                    u32* material_count, void** mesh) {
  if (!filename || !device || !mesh) return D3DERR_INVALIDCALL_;
  u32 size = 0;
  u8* data = read_guest_file_utf16(filename, &size);
  if (!data) return D3DXERR_INVALIDDATA_;
  const int hr = x_load_mesh_mem(data, size, flags, device, adjacency,
                                 materials, effect_instances, material_count,
                                 mesh);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadMeshFromXResource(void* module, const char* resource,
                                           const char* resource_type, u32 flags,
                                           void* device, void** adjacency,
                                           void** materials,
                                           void** effect_instances,
                                           u32* material_count, void** mesh) {
  if (!resource || !device || !mesh) return D3DERR_INVALIDCALL_;
  u8* data = nullptr;
  u32 size = 0;
  const void* type = resource_type ? (const void*)resource_type
                                   : (const void*)(uintptr_t)10;  // RT_RCDATA
  int hr = resource_to_mem(module, resource, type, false, &data, &size);
  if (hr < 0) return hr;
  hr = x_load_mesh_mem(data, size, flags, device, adjacency, materials,
                       effect_instances, material_count, mesh);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadSkinMeshFromXof(void* file_data, u32 flags,
                                         void* device, void** adjacency,
                                         void** materials,
                                         void** effect_instances,
                                         u32* material_count, void** skin_info,
                                         void** mesh) {
  if (!file_data || !device || !mesh) return D3DERR_INVALIDCALL_;
  *mesh = nullptr;
  if (skin_info) *skin_info = nullptr;
  XDataObj* d = (XDataObj*)file_data;
  if (d->vtbl != g_xdata_vtbl) return D3DERR_INVALIDCALL_;
  XNode* node = d->node;
  if (node->type != "Mesh") {
    std::vector<XNode*> meshes;
    x_collect(node, "Mesh", &meshes);
    if (meshes.empty()) return D3DXERR_INVALIDDATA_;
    node = meshes[0];
  }
  XMeshResult r;
  if (!x_mesh_from_node(d->en->doc, node, flags, device, true, &r))
    return D3DXERR_INVALIDDATA_;
  if (adjacency) {
    std::vector<u32> adj(r.mesh->nfaces * 3);
    const std::vector<u32> reps = position_point_reps(r.mesh, 1e-6f);
    compute_adjacency(r.mesh, reps.data(), adj.data());
    *adjacency = make_buffer(adj.data(), (u32)adj.size() * 4);
  }
  if (materials) *materials = materials_buffer(r.materials);
  if (effect_instances) *effect_instances = effects_buffer(r.materials);
  if (material_count) *material_count = (u32)r.materials.size();
  if (skin_info) *skin_info = r.skin; else delete r.skin;
  *mesh = r.mesh;
  return S_OK_;
}
int TRT_GUEST_ABI dx_LoadMeshHierarchyFromXInMemory(
    const void* data, u32 data_size, u32 flags, void* device, void* alloc,
    void* user_data_loader, void** frame_hierarchy,
    void** animation_controller) {
  if (!device) return D3DERR_INVALIDCALL_;
  return x_load_hierarchy_mem(data, data_size, flags, device, alloc,
                              user_data_loader, (Frame**)frame_hierarchy,
                              animation_controller);
}
int TRT_GUEST_ABI dx_LoadMeshHierarchyFromXA(const char* filename, u32 flags,
                                             void* device, void* alloc,
                                             void* user_data_loader,
                                             void** frame_hierarchy,
                                             void** animation_controller) {
  if (!filename || !device) return D3DERR_INVALIDCALL_;
  u32 size = 0;
  u8* data = read_guest_file_utf8(filename, &size);
  if (!data) return D3DXERR_INVALIDDATA_;
  const int hr = x_load_hierarchy_mem(data, size, flags, device, alloc,
                                      user_data_loader,
                                      (Frame**)frame_hierarchy,
                                      animation_controller);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_LoadMeshHierarchyFromXW(const u16* filename, u32 flags,
                                             void* device, void* alloc,
                                             void* user_data_loader,
                                             void** frame_hierarchy,
                                             void** animation_controller) {
  if (!filename || !device) return D3DERR_INVALIDCALL_;
  u32 size = 0;
  u8* data = read_guest_file_utf16(filename, &size);
  if (!data) return D3DXERR_INVALIDDATA_;
  const int hr = x_load_hierarchy_mem(data, size, flags, device, alloc,
                                      user_data_loader,
                                      (Frame**)frame_hierarchy,
                                      animation_controller);
  free(data);
  return hr;
}
int TRT_GUEST_ABI dx_FileCreate(void** file) {
  if (!file) return D3DERR_INVALIDCALL_;
  XFileObj* f = new XFileObj();
  f->vtbl = g_xfile_vtbl;
  *file = f;
  return S_OK_;
}
void* TRT_GUEST_ABI dx_FrameFind(const void* root, const char* name) {
  if (!root || !name) return nullptr;
  const Frame* f = (const Frame*)root;
  if (f->name && strcmp(f->name, name) == 0) return (void*)f;
  if (void* r = dx_FrameFind(f->first_child, name)) return r;
  return dx_FrameFind(f->sibling, name);
}
int TRT_GUEST_ABI dx_FrameDestroy(void* frame_root, void* alloc) {
  Frame* f = (Frame*)frame_root;
  if (!f) return D3DERR_INVALIDCALL_;
  if (f->first_child) dx_FrameDestroy(f->first_child, alloc);
  if (f->sibling) dx_FrameDestroy(f->sibling, alloc);
  MeshContainer* c = (MeshContainer*)f->mesh_container;
  while (c) {
    MeshContainer* next = c->next;
    if (alloc) {
      com_fn<int (TRT_GUEST_ABI*)(void*, MeshContainer*)>(alloc, 3)(alloc, c);
    } else {
      com_release(c->mesh_data.mesh);
      com_release(c->skin_info);
      free(c->name);
      free(c->adjacency);
      free(c);
    }
    c = next;
  }
  if (alloc) {
    com_fn<int (TRT_GUEST_ABI*)(void*, Frame*)>(alloc, 2)(alloc, f);
  } else {
    free(f->name);
    free(f);
  }
  return S_OK_;
}
int TRT_GUEST_ABI dx_CreateKeyframedAnimationSet(
    const char* name, double ticks_per_second, u32 playback_type,
    u32 animation_count, u32 callback_key_count, const void* callback_keys,
    void** animation_set) {
  if (!animation_set || ticks_per_second <= 0) return D3DERR_INVALIDCALL_;
  AnimSet* a = animset_new(name, ticks_per_second, playback_type,
                           animation_count);
  if (callback_keys && callback_key_count)
    a->callbacks.assign((const KeyCallback*)callback_keys,
                        (const KeyCallback*)callback_keys + callback_key_count);
  *animation_set = a;
  return S_OK_;
}
int TRT_GUEST_ABI dx_CreateAnimationController(u32 max_animation_outputs,
                                               u32 max_animation_sets,
                                               u32 max_tracks, u32 max_events,
                                               void** animation_controller) {
  if (!animation_controller || !max_tracks) return D3DERR_INVALIDCALL_;
  *animation_controller = controller_new(max_animation_outputs,
                                         max_animation_sets, max_tracks,
                                         max_events);
  return S_OK_;
}

}  // extern "C"
