// tiramisu/src/guest/guest_d3dx9_mesh.c
// Proves the D3DX9 mesh/skinning/X-file/animation family through the IAT.
// Returns a 64-bit mask; bit meanings are listed in tests/test_d3dx9_mesh.cpp.
// The guest supplies a recording IDirect3DDevice9 vtable (CreateVertex/
// IndexBuffer + Lock + DrawIndexedPrimitive) so DrawSubset and strip
// conversion run for real without a GPU, and a real ID3DXAllocateHierarchy.
typedef unsigned int u32;
typedef int i32;
typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned long long u64;
typedef unsigned long long usize;
#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif
int _fltused = 1;

void* memcpy(void* d, const void* s, usize n) {
  u8* a = d; const u8* b = s;
  for (usize i = 0; i < n; i++) a[i] = b[i];
  return d;
}
void* memset(void* d, int v, usize n) {
  u8* a = d;
  for (usize i = 0; i < n; i++) a[i] = (u8)v;
  return d;
}
static usize slen(const char* s) { usize n = 0; while (s[n]) n++; return n; }
static int seq(const char* a, const char* b) {
  usize i = 0;
  while (a[i] && a[i] == b[i]) i++;
  return a[i] == b[i];
}
static int feq(float a, float b) { float d = a - b; return d < 0.001f && d > -0.001f; }

#define IMP __attribute__((dllimport))
IMP i32 GSTD D3DXCreateMeshFVF(u32, u32, u32, u32, void*, void**);
IMP i32 GSTD D3DXCreateMesh(u32, u32, u32, const void*, void*, void**);
IMP i32 GSTD D3DXComputeNormals(void*, const u32*);
IMP i32 GSTD D3DXComputeTangentFrameEx(void*, u32, u32, u32, u32, u32, u32,
                                       u32, u32, u32, const u32*, float,
                                       float, float, void**, void**);
IMP i32 GSTD D3DXCreateBox(void*, float, float, float, void**, void**);
IMP i32 GSTD D3DXCreateSphere(void*, float, u32, u32, void**, void**);
IMP i32 GSTD D3DXCreateCylinder(void*, float, float, float, u32, u32, void**,
                                void**);
IMP i32 GSTD D3DXCreatePolygon(void*, float, u32, void**, void**);
IMP i32 GSTD D3DXCreateTorus(void*, float, float, u32, u32, void**, void**);
IMP i32 GSTD D3DXCreateTeapot(void*, void**, void**);
IMP i32 GSTD D3DXIntersect(void*, const float*, const float*, i32*, u32*,
                           float*, float*, float*, void**, u32*);
IMP i32 GSTD D3DXIntersectSubset(void*, u32, const float*, const float*, i32*,
                                 u32*, float*, float*, float*, void**, u32*);
IMP i32 GSTD D3DXOptimizeFaces(const void*, u32, u32, i32, u32*);
IMP i32 GSTD D3DXOptimizeVertices(const void*, u32, u32, i32, u32*);
IMP i32 GSTD D3DXWeldVertices(void*, u32, const float*, const u32*, u32*, u32*,
                              void**);
IMP i32 GSTD D3DXValidMesh(void*, const u32*, void**);
IMP i32 GSTD D3DXCleanMesh(u32, void*, const u32*, void**, u32*, void**);
IMP i32 GSTD D3DXTessellateNPatches(void*, const u32*, float, i32, void**,
                                    void**);
IMP i32 GSTD D3DXConvertMeshSubsetToSingleStrip(void*, u32, u32, void**, u32*);
IMP i32 GSTD D3DXLoadMeshFromXInMemory(const void*, u32, u32, void*, void**,
                                       void**, void**, u32*, void**);
IMP i32 GSTD D3DXLoadMeshFromXA(const char*, u32, void*, void**, void**, void**,
                                u32*, void**);
IMP i32 GSTD D3DXLoadMeshFromXW(const u16*, u32, void*, void**, void**, void**,
                                u32*, void**);
IMP i32 GSTD D3DXLoadMeshFromXResource(void*, const char*, const char*, u32,
                                       void*, void**, void**, void**, u32*,
                                       void**);
IMP i32 GSTD D3DXLoadSkinMeshFromXof(void*, u32, void*, void**, void**, void**,
                                     u32*, void**, void**);
IMP i32 GSTD D3DXLoadMeshHierarchyFromXInMemory(const void*, u32, u32, void*,
                                                void*, void*, void**, void**);
IMP i32 GSTD D3DXLoadMeshHierarchyFromXA(const char*, u32, void*, void*, void*,
                                         void**, void**);
IMP i32 GSTD D3DXLoadMeshHierarchyFromXW(const u16*, u32, void*, void*, void*,
                                         void**, void**);
IMP i32 GSTD D3DXFileCreate(void**);
IMP void* GSTD D3DXFrameFind(const void*, const char*);
IMP i32 GSTD D3DXFrameDestroy(void*, void*);
IMP i32 GSTD D3DXCreateSkinInfoFVF(u32, u32, u32, void**);
IMP i32 GSTD D3DXCreateSkinInfo(u32, const void*, u32, void**);
IMP i32 GSTD D3DXCreateKeyframedAnimationSet(const char*, double, u32, u32, u32,
                                             const void*, void**);
IMP i32 GSTD D3DXCreateAnimationController(u32, u32, u32, u32, void**);

// COM helpers
static void** vt(void* o) { return *(void***)o; }
static u32 call_u32(void* o, int s) { return ((u32 GSTD (*)(void*))vt(o)[s])(o); }
static u32 m_faces(void* m) { return call_u32(m, 4); }
static u32 m_verts(void* m) { return call_u32(m, 5); }
static float* m_lock_vb(void* m) {
  void* p = 0;
  ((i32 GSTD (*)(void*, u32, void**))vt(m)[15])(m, 0, &p);
  return (float*)p;
}
static u16* m_lock_ib(void* m) {
  void* p = 0;
  ((i32 GSTD (*)(void*, u32, void**))vt(m)[17])(m, 0, &p);
  return (u16*)p;
}
static u32* m_lock_attr(void* m) {
  u32* p = 0;
  ((i32 GSTD (*)(void*, u32, u32**))vt(m)[24])(m, 0, &p);
  return p;
}
static u32 buf_size(void* b) { return call_u32(b, 4); }
static void* buf_ptr(void* b) { return ((void* GSTD (*)(void*))vt(b)[3])(b); }

// recording device
typedef struct { void** v; u32 bytes; u8 data[262144]; } GBuf;
static GBuf g_bufs[12];
static int g_nbufs;
static void* g_buf_vt[14];
static void* g_dev_vt[119];
static struct { void** v; } g_dev;
static u32 g_draw_prims, g_draw_calls, g_vb_bytes;
static u32 GSTD g_addref(void* s) { (void)s; return 2; }
static u32 GSTD g_release(void* s) { (void)s; return 1; }
static i32 GSTD g_buf_lock(void* s, u32 off, u32 n, void** p, u32 f) {
  (void)off; (void)n; (void)f;
  *p = ((GBuf*)s)->data;
  return 0;
}
static i32 GSTD g_buf_unlock(void* s) { (void)s; return 0; }
static i32 GSTD g_create_buf(void* s, u32 bytes, u32 usage, u32 fvf, u32 pool,
                             void** out, void** h) {
  (void)s; (void)usage; (void)fvf; (void)pool; (void)h;
  if (g_nbufs >= 12 || bytes > sizeof(g_bufs[0].data)) return (i32)0x8007000eu;
  GBuf* b = &g_bufs[g_nbufs++];
  b->v = g_buf_vt;
  b->bytes = bytes;
  g_vb_bytes = bytes;
  *out = b;
  return 0;
}
static i32 GSTD g_draw(void* s, u32 prim, i32 base, u32 mn, u32 nv, u32 start,
                       u32 count) {
  (void)s; (void)prim; (void)base; (void)mn; (void)nv; (void)start;
  g_draw_prims += count;
  g_draw_calls++;
  return 0;
}
static i32 GSTD g_ok1(void* s) { (void)s; return 0; }
static i32 GSTD g_ok2(void* s, u32 a) { (void)s; (void)a; return 0; }
static i32 GSTD g_ok_ptr(void* s, void* a) { (void)s; (void)a; return 0; }
static i32 GSTD g_set_stream(void* s, u32 a, void* b, u32 c, u32 d) {
  (void)s; (void)a; (void)b; (void)c; (void)d; return 0;
}
static i32 GSTD g_create_decl(void* s, const void* d, void** out) {
  (void)s; (void)d;
  *out = &g_bufs[11];
  g_bufs[11].v = g_buf_vt;
  return 0;
}
static void device_init(void) {
  g_buf_vt[1] = (void*)g_addref;
  g_buf_vt[2] = (void*)g_release;
  g_buf_vt[11] = (void*)g_buf_lock;
  g_buf_vt[12] = (void*)g_buf_unlock;
  g_dev_vt[1] = (void*)g_addref;
  g_dev_vt[2] = (void*)g_release;
  g_dev_vt[26] = (void*)g_create_buf;
  g_dev_vt[27] = (void*)g_create_buf;
  g_dev_vt[82] = (void*)g_draw;
  g_dev_vt[86] = (void*)g_create_decl;
  g_dev_vt[87] = (void*)g_ok_ptr;
  g_dev_vt[89] = (void*)g_ok2;
  g_dev_vt[100] = (void*)g_set_stream;
  g_dev_vt[104] = (void*)g_ok_ptr;
  g_dev.v = g_dev_vt;
  (void)g_ok1;
}

// allocate-hierarchy (4 methods, no IUnknown)
typedef struct Frame {
  char* name;
  float matrix[16];
  void* container;
  struct Frame* sibling;
  struct Frame* child;
} Frame;
typedef struct Container {
  char* name;
  u32 type;
  u32 pad;
  void* mesh;
  void* materials;
  void* effects;
  u32 num_materials;
  u32 pad2;
  u32* adjacency;
  void* skin;
  struct Container* next;
} Container;
static Frame g_frames[24];
static Container g_containers[24];
static char g_names[48][64];
static int g_nframes, g_ncontainers, g_nnames, g_destroyed;
static void* g_alloc_vt[4];
static struct { void** v; } g_alloc;
static char* dup_name(const char* s) {
  if (!s) return 0;
  char* d = g_names[g_nnames++ & 47];
  usize i = 0;
  while (s[i] && i < 63) { d[i] = s[i]; i++; }
  d[i] = 0;
  return d;
}
static i32 GSTD a_create_frame(void* s, const char* name, Frame** out) {
  (void)s;
  Frame* f = &g_frames[g_nframes++ % 24];
  memset(f, 0, sizeof(*f));
  f->name = dup_name(name);
  *out = f;
  return 0;
}
static i32 GSTD a_create_container(void* s, const char* name, const void* data,
                                   const void* mats, const void* fx, u32 nmat,
                                   const u32* adj, void* skin, Container** out) {
  (void)s; (void)adj;
  Container* c = &g_containers[g_ncontainers++ % 24];
  memset(c, 0, sizeof(*c));
  c->name = dup_name(name);
  c->type = *(const u32*)data;
  c->mesh = *(void* const*)((const u8*)data + 8);
  c->materials = (void*)mats;
  c->effects = (void*)fx;
  c->num_materials = nmat;
  c->skin = skin;
  *out = c;
  return 0;
}
static i32 GSTD a_destroy_frame(void* s, Frame* f) {
  (void)s; (void)f; g_destroyed++; return 0;
}
static i32 GSTD a_destroy_container(void* s, Container* c) {
  (void)s; (void)c; g_destroyed++; return 0;
}
static void alloc_init(void) {
  g_alloc_vt[0] = (void*)a_create_frame;
  g_alloc_vt[1] = (void*)a_create_container;
  g_alloc_vt[2] = (void*)a_destroy_frame;
  g_alloc_vt[3] = (void*)a_destroy_container;
  g_alloc.v = g_alloc_vt;
}

static const char g_x_mesh[] =
    "xof 0303txt 0032\n"
    "template Mesh { <3D82AB44-62DA-11cf-AB39-0020AF71E433> DWORD n; }\n"
    "Mesh Quad {\n"
    " 4;\n"
    " 0.0;0.0;0.0;, 2.0;0.0;0.0;, 2.0;2.0;0.0;, 0.0;2.0;0.0;;\n"
    " 2;\n"
    " 3;0,1,2;, 3;0,2,3;;\n"
    " MeshTextureCoords { 4; 0.0;0.0;, 1.0;0.0;, 1.0;1.0;, 0.0;1.0;; }\n"
    " MeshMaterialList {\n"
    "  1; 2; 0,0;;\n"
    "  Material Red { 1.0;0.0;0.0;1.0;; 5.0; 0.1;0.1;0.1;; 0.0;0.0;0.0;;"
    "   TextureFilename { \"red.png\"; } }\n"
    " }\n"
    " SkinWeights {\n"
    "  \"Bone0\"; 2; 0,1;; 1.0,0.5;;\n"
    "  1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0, 0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0;;\n"
    " }\n"
    "}\n";
static const char g_x_hier[] =
    "xof 0303txt 0032\n"
    "AnimTicksPerSecond { 100; }\n"
    "Frame Root {\n"
    " FrameTransformMatrix { 1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0,"
    "  0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0;; }\n"
    " Frame Arm {\n"
    "  FrameTransformMatrix { 1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0,"
    "   0.0,0.0,1.0,0.0, 1.0,0.0,0.0,1.0;; }\n"
    "  Mesh Tri { 3; 0.0;0.0;0.0;, 1.0;0.0;0.0;, 0.0;1.0;0.0;;"
    "   1; 3;0,1,2;; }\n"
    " }\n"
    "}\n"
    "AnimationSet Walk {\n"
    " Animation {\n"
    "  { Arm }\n"
    "  AnimationKey { 2; 2;"
    "   0; 3; 0.0,0.0,0.0;;,"
    "   100; 3; 4.0,0.0,0.0;;; }\n"
    " }\n"
    "}\n";

// quad in z=0, XYZ|NORMAL|TEX1, two attributes
static void* make_quad(void* dev) {
  void* m = 0;
  if (D3DXCreateMeshFVF(2, 4, 0x220, 0x112, dev, &m) != 0) return 0;
  float* v = m_lock_vb(m);
  static const float verts[4][8] = {
      {0, 0, 0, 0, 0, 0, 0, 0},
      {2, 0, 0, 0, 0, 0, 1, 0},
      {2, 2, 0, 0, 0, 0, 1, 1},
      {0, 2, 0, 0, 0, 0, 0, 1},
  };
  memcpy(v, verts, sizeof(verts));
  u16* i = m_lock_ib(m);
  i[0] = 0; i[1] = 1; i[2] = 2; i[3] = 0; i[4] = 2; i[5] = 3;
  u32* a = m_lock_attr(m);
  a[0] = 0; a[1] = 1;
  return m;
}

u64 GSTD guest_d3dx9_mesh_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  device_init();
  alloc_init();
  void* dev = &g_dev;
  u64 bits = 0;
#define BIT(n) bits |= (u64)1 << (n)

  void* quad = make_quad(dev);
  if (quad && m_faces(quad) == 2 && m_verts(quad) == 4 &&
      call_u32(quad, 8) == 32 && call_u32(quad, 6) == 0x112)
    BIT(0);

  {  // declaration mesh: position FLOAT3 + texcoord FLOAT2
    static const u16 decl[12] = {0, 0, 0x0200, 0, 0, 12, 0x0501, 0,
                                 0xff, 0, 17, 0};
    // bytes: stream,offset,type,method,usage,usage_index
    u8 d[24];
    memset(d, 0, sizeof(d));
    d[4] = 2; d[6] = 0;              // FLOAT3 POSITION
    d[8 + 2] = 12; d[8 + 4] = 1; d[8 + 6] = 5;  // FLOAT2 TEXCOORD @12
    d[16] = 0xff; d[16 + 4] = 17;
    (void)decl;
    void* m = 0;
    if (D3DXCreateMesh(1, 3, 0x220, d, dev, &m) == 0 && m &&
        call_u32(m, 8) == 20 && m_verts(m) == 3)
      BIT(1);
  }

  if (quad && D3DXComputeNormals(quad, 0) == 0) {
    float* v = m_lock_vb(quad);
    if (feq(v[5], 1.0f) && feq(v[8 + 5], 1.0f)) BIT(2);
  }

  {  // tangent frame: +X tangent, +Y binormal for the quad
    void* out = 0;
    void* mapping = 0;
    if (D3DXComputeTangentFrameEx(quad, 5, 0, 6, 0, 7, 0, 3, 0, 0, 0, 0.0f,
                                  0.0f, 0.0f, &out, &mapping) == 0 &&
        out && call_u32(out, 8) == 32 + 24) {
      float* v = m_lock_vb(out);
      if (feq(v[8], 1.0f) && feq(v[11 + 1], 1.0f) && mapping &&
          buf_size(mapping) == 16)
        BIT(3);
    }
  }

  {
    void* m = 0; void* adj = 0;
    if (D3DXCreateBox(dev, 2.0f, 4.0f, 6.0f, &m, &adj) == 0 &&
        m_verts(m) == 24 && m_faces(m) == 12 && adj && buf_size(adj) == 144) {
      float* v = m_lock_vb(m);
      if (feq(v[0], -1.0f) && feq(v[1], 2.0f) && feq(v[5], -1.0f)) BIT(4);
    }
  }
  {
    void* m = 0;
    if (D3DXCreateSphere(dev, 3.0f, 12, 8, &m, 0) == 0 && m_faces(m) == 192) {
      float* v = m_lock_vb(m);
      if (feq(v[1], 3.0f) && feq(v[4], 1.0f)) BIT(5);
    }
  }
  {
    void* m = 0;
    if (D3DXCreateCylinder(dev, 1.0f, 0.5f, 4.0f, 10, 2, &m, 0) == 0 &&
        m_faces(m) == 40 + 20) {
      float* v = m_lock_vb(m);
      if (feq(v[0], 1.0f) && feq(v[2], -2.0f)) BIT(6);
    }
  }
  {
    void* m = 0;
    if (D3DXCreatePolygon(dev, 1.0f, 6, &m, 0) == 0 && m_verts(m) == 7 &&
        m_faces(m) == 6) {
      float* v = m_lock_vb(m);
      if (feq(v[6], 1.0f)) BIT(7);  // hexagon radius == side length
    }
  }
  {
    void* m = 0;
    if (D3DXCreateTorus(dev, 1.0f, 3.0f, 8, 12, &m, 0) == 0 &&
        m_faces(m) == 192) {
      float* v = m_lock_vb(m);
      if (feq(v[0], 3.0f)) BIT(8);
    }
  }
  {
    void* m = 0;
    if (D3DXCreateTeapot(dev, &m, 0) == 0 && m_verts(m) > 500) {
      float* v = m_lock_vb(m);
      float maxx = 0, maxy = 0, minx = 0;
      for (u32 i = 0; i < m_verts(m); i++) {
        if (v[i * 6] > maxx) maxx = v[i * 6];
        if (v[i * 6] < minx) minx = v[i * 6];
        if (v[i * 6 + 1] > maxy) maxy = v[i * 6 + 1];
      }
      // spout reaches +X past the body, handle -X, lid knob on top
      if (maxx > 2.2f && minx < -1.9f && maxy > 2.4f) BIT(9);
    }
  }

  {
    static const float pos[3] = {1.5f, 0.5f, -3.0f};
    static const float dir[3] = {0, 0, 1};
    i32 hit = 0; u32 face = 99, count = 0; float u = 0, v = 0, dist = 0;
    void* hits = 0;
    if (D3DXIntersect(quad, pos, dir, &hit, &face, &u, &v, &dist, &hits,
                      &count) == 0 &&
        hit && face == 0 && feq(dist, 3.0f) && count == 1 && hits)
      BIT(10);
    i32 hit1 = 0, hit0 = 0;
    D3DXIntersectSubset(quad, 1, pos, dir, &hit1, 0, 0, 0, 0, 0, 0);
    D3DXIntersectSubset(quad, 0, pos, dir, &hit0, 0, 0, 0, 0, 0, 0);
    if (hit0 && !hit1) BIT(11);
  }

  {
    static const u16 idx[12] = {0,1,2, 0,2,3, 4,5,6, 4,6,7};
    u32 remap[4] = {99, 99, 99, 99};
    if (D3DXOptimizeFaces(idx, 4, 8, 0, remap) == 0) {
      u32 seen = 0;
      for (int i = 0; i < 4; i++) if (remap[i] < 4) seen |= 1u << remap[i];
      if (seen == 15 && remap[0] == 0 && remap[1] == 1) BIT(12);
    }
    static const u16 idx2[6] = {5, 2, 7, 2, 5, 1};
    u32 vr[8];
    if (D3DXOptimizeVertices(idx2, 2, 8, 0, vr) == 0 && vr[0] == 5 &&
        vr[1] == 2 && vr[2] == 7 && vr[3] == 1)
      BIT(13);
  }

  {  // weld: 6 vertices, two exact duplicates -> 4
    void* m = 0;
    D3DXCreateMeshFVF(2, 6, 0x220, 0x012, dev, &m);
    float* v = m_lock_vb(m);
    static const float verts[6][6] = {
        {0,0,0, 0,0,1}, {1,0,0, 0,0,1}, {1,1,0, 0,0,1},
        {0,0,0, 0,0,1}, {1,1,0, 0,0,1}, {0,1,0, 0,0,1}};
    memcpy(v, verts, sizeof(verts));
    u16* i = m_lock_ib(m);
    for (int k = 0; k < 6; k++) i[k] = (u16)k;
    float eps[18];
    memset(eps, 0, sizeof(eps));
    eps[0] = 0.001f; eps[2] = 0.001f;
    void* remap = 0;
    if (D3DXWeldVertices(m, 1, eps, 0, 0, 0, &remap) == 0 &&
        m_verts(m) == 4 && remap && buf_size(remap) == 16)
      BIT(14);
  }

  {
    void* errors = (void*)1;
    int valid_ok = D3DXValidMesh(quad, 0, &errors) == 0 && errors == 0;
    void* bad = 0;
    D3DXCreateMeshFVF(2, 3, 0x220, 0x012, dev, &bad);
    float* v = m_lock_vb(bad);
    static const float verts[3][6] = {{0,0,0,0,0,1},{1,0,0,0,0,1},{0,1,0,0,0,1}};
    memcpy(v, verts, sizeof(verts));
    u16* i = m_lock_ib(bad);
    i[0]=0;i[1]=1;i[2]=2; i[3]=0;i[4]=0;i[5]=1;  // degenerate
    void* err2 = 0;
    if (valid_ok && D3DXValidMesh(bad, 0, &err2) != 0 && err2) BIT(15);
    void* cleaned = 0;
    if (D3DXCleanMesh(3, bad, 0, &cleaned, 0, 0) == 0 && cleaned &&
        m_faces(cleaned) == 1)
      BIT(16);
  }

  {
    void* out = 0; void* adj = 0;
    if (D3DXTessellateNPatches(quad, 0, 3.0f, 0, &out, &adj) == 0 && out &&
        m_faces(out) == 18 && adj)
      BIT(17);
  }

  {
    void* ib = 0; u32 count = 0;
    void* one = 0;
    D3DXCreateBox(dev, 1.0f, 1.0f, 1.0f, &one, 0);
    if (D3DXConvertMeshSubsetToSingleStrip(one, 0, 0, &ib, &count) == 0 &&
        ib && count >= 14)
      BIT(18);
    g_draw_prims = 0; g_draw_calls = 0;
    i32 hr = ((i32 GSTD (*)(void*, u32))vt(quad)[3])(quad, 0);
    if (hr == 0 && g_draw_calls == 1 && g_draw_prims == 1) BIT(19);
  }

  {
    void* m = 0; void* adj = 0; void* mats = 0; void* fx = 0; u32 nmat = 0;
    if (D3DXLoadMeshFromXInMemory(g_x_mesh, (u32)slen(g_x_mesh), 0x220, dev,
                                  &adj, &mats, &fx, &nmat, &m) == 0 &&
        m && m_faces(m) == 2 && m_verts(m) == 4 && nmat == 1 && adj && fx) {
      float* mat = (float*)buf_ptr(mats);
      const char* tex = *(const char**)((u8*)mat + 72);
      float* v = m_lock_vb(m);
      // XYZ|NORMAL|TEX1: vertex 2 uv = (1,1); computed normal +Z
      if (feq(mat[0], 1.0f) && tex && seq(tex, "red.png") &&
          feq(v[16 + 6], 1.0f) && feq(v[5], 1.0f))
        BIT(20);
    }
  }

  void* xfile = 0;
  void* xenum = 0;
  void* xmesh_data = 0;
  {
    struct { const void* mem; usize size; } src;
    src.mem = g_x_mesh;
    src.size = slen(g_x_mesh);
    if (D3DXFileCreate(&xfile) == 0 && xfile &&
        ((i32 GSTD (*)(void*, const void*, u32, void**))vt(xfile)[3])(
            xfile, &src, 3, &xenum) == 0 &&
        xenum) {
      usize children = 0;
      ((i32 GSTD (*)(void*, usize*))vt(xenum)[4])(xenum, &children);
      ((i32 GSTD (*)(void*, const char*, void**))vt(xenum)[7])(xenum, "Quad",
                                                                &xmesh_data);
      if (children == 1 && xmesh_data) {
        usize size = 0;
        const void* data = 0;
        ((i32 GSTD (*)(void*, usize*, const void**))vt(xmesh_data)[6])(
            xmesh_data, &size, &data);
        // first DWORD of Mesh data is nVertices = 4
        if (data && *(const u32*)data == 4) BIT(21);
      }
    }
  }
  {
    void* m = 0; void* skin = 0; u32 nmat = 0;
    if (xmesh_data &&
        D3DXLoadSkinMeshFromXof(xmesh_data, 0x220, dev, 0, 0, 0, &nmat, &skin,
                                &m) == 0 &&
        m && skin && call_u32(skin, 9) == 1) {
      const char* name =
          ((const char* GSTD (*)(void*, u32))vt(skin)[15])(skin, 0);
      u32 infl = ((u32 GSTD (*)(void*, u32))vt(skin)[5])(skin, 0);
      if (name && seq(name, "Bone0") && infl == 2) BIT(22);
    }
  }

  Frame* root = 0;
  void* controller = 0;
  {
    if (D3DXLoadMeshHierarchyFromXInMemory(g_x_hier, (u32)slen(g_x_hier),
                                           0x220, dev, &g_alloc, 0,
                                           (void**)&root, &controller) == 0 &&
        root && controller) {
      Frame* arm = (Frame*)D3DXFrameFind(root, "Arm");
      if (arm && arm->container &&
          m_faces(((Container*)arm->container)->mesh) == 1 &&
          call_u32(controller, 10) == 1)
        BIT(23);
    }
  }

  {  // skin info: weights, CPU skinning
    void* skin = 0;
    if (D3DXCreateSkinInfoFVF(4, 0x012, 2, &skin) == 0 && skin) {
      static const u32 verts[2] = {0, 1};
      static const float weights[2] = {1.0f, 0.5f};
      ((i32 GSTD (*)(void*, u32, u32, const u32*, const float*))vt(skin)[3])(
          skin, 0, 2, verts, weights);
      ((i32 GSTD (*)(void*, u32, const char*))vt(skin)[14])(skin, 0, "Hip");
      float src[4][6], dst[4][6];
      memset(src, 0, sizeof(src));
      src[0][0] = 1.0f; src[0][5] = 1.0f;
      float mats[2][16];
      memset(mats, 0, sizeof(mats));
      for (int i = 0; i < 2; i++)
        mats[i][0] = mats[i][5] = mats[i][10] = mats[i][15] = 1.0f;
      mats[0][12] = 10.0f;  // bone 0 translates +10 x
      ((i32 GSTD (*)(void*, const float*, const float*, const void*, void*))
           vt(skin)[24])(skin, &mats[0][0], 0, src, dst);
      if (feq(dst[0][0], 11.0f) && call_u32(skin, 9) == 2) BIT(24);
    }
  }
  {  // declaration skin info + indexed blended mesh conversion
    u8 d[24];
    memset(d, 0, sizeof(d));
    d[4] = 2; d[6] = 0;
    d[8 + 2] = 12; d[8 + 4] = 2; d[8 + 6] = 3;
    d[16] = 0xff; d[16 + 4] = 17;
    void* skin = 0;
    void* m = 0;
    D3DXCreateMeshFVF(2, 4, 0x220, 0x012, dev, &m);
    float* v = m_lock_vb(m);
    static const float verts[4][6] = {
        {0,0,0,0,0,1},{1,0,0,0,0,1},{1,1,0,0,0,1},{0,1,0,0,0,1}};
    memcpy(v, verts, sizeof(verts));
    u16* i = m_lock_ib(m);
    i[0]=0;i[1]=1;i[2]=2;i[3]=0;i[4]=2;i[5]=3;
    if (D3DXCreateSkinInfo(4, d, 1, &skin) == 0 && skin) {
      static const u32 bv[4] = {0, 1, 2, 3};
      static const float bw[4] = {1, 1, 1, 1};
      ((i32 GSTD (*)(void*, u32, u32, const u32*, const float*))vt(skin)[3])(
          skin, 0, 4, bv, bw);
      void* out = 0; void* table = 0; u32 combos = 0, max_infl = 0;
      i32 hr = ((i32 GSTD (*)(void*, void*, u32, u32, const u32*, u32*, u32*,
                              void**, u32*, u32*, void**, void**))vt(skin)[26])(
          skin, m, 0x220, 4, 0, 0, 0, 0, &max_infl, &combos, &table, &out);
      // position + FLOAT4 weights + UBYTE4 indices + normal = 44 bytes
      if (hr == 0 && out && combos == 1 && table && call_u32(out, 8) == 44) {
        float* ov = m_lock_vb(out);
        if (feq(ov[3], 1.0f)) BIT(25);
      }
    }
  }

  {  // keyframed set + controller advance
    void* set = 0;
    if (D3DXCreateKeyframedAnimationSet("Move", 100.0, 0, 4, 0, 0, &set) == 0 &&
        set) {
      static const float trans[2][4] = {{0, 0, 0, 0}, {100, 6, 0, 0}};
      u32 index = 99;
      ((i32 GSTD (*)(void*, const char*, u32, u32, u32, const void*,
                     const void*, const void*, u32*))vt(set)[32])(
          set, "Bone", 0, 0, 2, 0, 0, trans, &index);
      float scale[3], rot[4], tr[3];
      ((i32 GSTD (*)(void*, double, u32, float*, float*, float*))vt(set)[9])(
          set, 0.5, 0, scale, rot, tr);
      double period = ((double GSTD (*)(void*))vt(set)[4])(set);
      if (index == 0 && feq(tr[0], 3.0f) && period > 0.99 && period < 1.01)
        BIT(26);

      void* ctrl = 0;
      static float matrix[16];
      if (D3DXCreateAnimationController(4, 4, 2, 16, &ctrl) == 0 && ctrl) {
        ((i32 GSTD (*)(void*, const char*, float*, void*, void*, void*))
             vt(ctrl)[7])(ctrl, "Bone", matrix, 0, 0, 0);
        ((i32 GSTD (*)(void*, void*))vt(ctrl)[8])(ctrl, set);
        ((i32 GSTD (*)(void*, u32, void*))vt(ctrl)[16])(ctrl, 0, set);
        ((i32 GSTD (*)(void*, u32, i32))vt(ctrl)[22])(ctrl, 0, 1);
        ((i32 GSTD (*)(void*, double, void*))vt(ctrl)[13])(ctrl, 0.5, 0);
        if (feq(matrix[12], 3.0f) && feq(matrix[0], 1.0f)) BIT(27);
      }
    }
  }

  {  // files written by the host test + hierarchy files
    static const char path[] = "/tmp/tiramisu_d3dx9_mesh_test.x";
    u16 wide[64];
    usize i = 0;
    while (path[i]) { wide[i] = (u16)path[i]; i++; }
    wide[i] = 0;
    void* m1 = 0; void* m2 = 0;
    Frame* r1 = 0; Frame* r2 = 0; void* c1 = 0; void* c2 = 0;
    if (D3DXLoadMeshFromXA(path, 0x220, dev, 0, 0, 0, 0, &m1) == 0 && m1 &&
        D3DXLoadMeshFromXW(wide, 0x220, dev, 0, 0, 0, 0, &m2) == 0 && m2 &&
        m_faces(m1) == m_faces(m2) &&
        D3DXLoadMeshHierarchyFromXA(path, 0x220, dev, &g_alloc, 0, (void**)&r1,
                                    &c1) == 0 &&
        r1 && D3DXFrameFind(r1, "Arm") &&
        D3DXLoadMeshHierarchyFromXW(wide, 0x220, dev, &g_alloc, 0, (void**)&r2,
                                    &c2) == 0 &&
        r2)
      BIT(28);
    void* rm = 0;
    if (D3DXLoadMeshFromXResource(0, "NO_SUCH_MESH", 0, 0x220, dev, 0, 0, 0, 0,
                                  &rm) != 0 &&
        rm == 0)
      BIT(29);
  }

  {
    g_destroyed = 0;
    if (root && D3DXFrameDestroy(root, &g_alloc) == 0 && g_destroyed >= 3)
      BIT(30);
  }

  {  // invalid arguments are honest errors, not crashes or fake success
    void* m = (void*)1;
    int ok = 1;
    ok = ok && D3DXCreateMeshFVF(0, 4, 0, 0x012, dev, &m) != 0 && m == 0;
    ok = ok && D3DXCreateSphere(dev, 1.0f, 2, 8, &m, 0) != 0;
    ok = ok && D3DXLoadMeshFromXInMemory("junk", 4, 0, dev, 0, 0, 0, 0, &m) != 0;
    ok = ok && D3DXComputeNormals(0, 0) != 0;
    ok = ok && D3DXCreateAnimationController(1, 1, 0, 1, &m) != 0;
    ok = ok && D3DXFileCreate(0) != 0;
    if (ok) BIT(31);
  }

  return bits;
}
