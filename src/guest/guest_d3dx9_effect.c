// tiramisu/src/guest/guest_d3dx9_effect.c
// Proves the D3DX9 effect / compiler / pool / constant-table port through
// the IAT: a real .fx is parsed (preprocessor, parameters, annotations,
// structs, arrays, techniques, passes, states), parameters round-trip,
// pass states land on a recording device vtable, a pool shares a parameter
// between two effects, the compiler round-trips its effect, disassembly
// names the techniques, file forms read a file the host test wrote,
// resource forms fail cleanly on a PE with no .rsrc, and a byte-exact CTAB
// is parsed and uploaded to shader constant registers. Returns a bitmask.
// No host compiler is installed in this harness. Shader compilation must
// report the missing compiler and return no bytecode.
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

#define HR_INVALIDCALL ((i32)0x8876086cu)
#define HR_INVALIDDATA ((i32)0x88760b59u)
#define HR_NOTIMPL ((i32)0x80004001u)

__attribute__((dllimport)) i32 GSTD D3DXCreateEffectPool(void** pool);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectEx(
    void*, const void*, u32, const void*, void*, const char*, u32, void*,
    void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectCompiler(
    const char*, u32, const void*, void*, u32, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromFileA(
    void*, const char*, const void*, void*, u32, void*, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromFileW(
    void*, const u16*, const void*, void*, u32, void*, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromFileExA(
    void*, const char*, const void*, void*, const char*, u32, void*, void**,
    void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromFileExW(
    void*, const u16*, const void*, void*, const char*, u32, void*, void**,
    void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromResourceA(
    void*, void*, const char*, const void*, void*, u32, void*, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromResourceW(
    void*, void*, const u16*, const void*, void*, u32, void*, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromResourceExA(
    void*, void*, const char*, const void*, void*, const char*, u32, void*,
    void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectFromResourceExW(
    void*, void*, const u16*, const void*, void*, const char*, u32, void*,
    void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectCompilerFromFileA(
    const char*, const void*, void*, u32, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectCompilerFromFileW(
    const u16*, const void*, void*, u32, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectCompilerFromResourceA(
    void*, const char*, const void*, void*, u32, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXCreateEffectCompilerFromResourceW(
    void*, const u16*, const void*, void*, u32, void**, void**);
__attribute__((dllimport)) i32 GSTD D3DXDisassembleEffect(void*, i32, void**);
__attribute__((dllimport)) i32 GSTD D3DXGetShaderConstantTableEx(
    const u32*, u32, void**);

// SDK descriptions.
typedef struct { const char* creator; u32 parameters, techniques, functions; } effect_desc;
typedef struct {
  const char* name; const char* semantic;
  u32 cls, type, rows, columns, elements, annotations, struct_members, flags, bytes;
} param_desc;
typedef struct { const char* name; u32 passes, annotations; } technique_desc;
typedef struct { const char* name; u32 annotations; const u32* vs; const u32* ps; } pass_desc;
typedef struct { const char* name; u32 annotations; } function_desc;
typedef struct { const char* creator; u32 version, constants; } ctab_desc;
typedef struct {
  const char* name;
  u32 register_set, register_index, register_count, cls, type, rows, columns,
      elements, struct_members, bytes;
  const void* default_value;
} constant_desc;

// ID3DXBaseEffect slots.
enum {
  BE_GETDESC = 3, BE_GETPARAMDESC = 4, BE_GETTECHDESC = 5, BE_GETPASSDESC = 6,
  BE_GETFUNCDESC = 7, BE_GETPARAM = 8, BE_GETPARAMBYNAME = 9,
  BE_GETPARAMBYSEMANTIC = 10, BE_GETPARAMELEMENT = 11, BE_GETTECH = 12,
  BE_GETTECHBYNAME = 13, BE_GETPASS = 14, BE_GETPASSBYNAME = 15,
  BE_GETFUNC = 16, BE_GETFUNCBYNAME = 17, BE_GETANNOTATION = 18,
  BE_GETANNOTATIONBYNAME = 19, BE_SETVALUE = 20, BE_GETVALUE = 21,
  BE_SETBOOL = 22, BE_GETBOOL = 23, BE_SETINT = 26, BE_GETINT = 27,
  BE_SETFLOAT = 30, BE_GETFLOAT = 31, BE_SETFLOATARRAY = 32,
  BE_GETFLOATARRAY = 33, BE_SETVECTOR = 34, BE_GETVECTOR = 35,
  BE_SETMATRIX = 38, BE_GETMATRIX = 39, BE_SETMATRIXTRANSPOSE = 44,
  BE_GETMATRIXTRANSPOSE = 45, BE_SETSTRING = 50, BE_GETSTRING = 51,
  BE_SETTEXTURE = 52, BE_GETTEXTURE = 53
};
// ID3DXEffect / ID3DXEffectCompiler slots after the base.
enum {
  FX_GETPOOL = 57, FX_SETTECH = 58, FX_GETCURRENT = 59, FX_VALIDATE = 60,
  FX_FINDNEXT = 61, FX_ISUSED = 62, FX_BEGIN = 63, FX_BEGINPASS = 64,
  FX_COMMIT = 65, FX_ENDPASS = 66, FX_END = 67, FX_GETDEVICE = 68,
  FX_BEGINBLOCK = 73, FX_ENDBLOCK = 74, FX_APPLYBLOCK = 75,
  FX_DELETEBLOCK = 76, FX_CLONE = 77, FX_SETRAW = 78,
  FXC_SETLITERAL = 57, FXC_GETLITERAL = 58, FXC_COMPILEEFFECT = 59,
  FXC_COMPILESHADER = 60
};
// ID3DXConstantTable slots.
enum {
  CT_BUFFERPTR = 3, CT_BUFFERSIZE = 4, CT_GETDESC = 5, CT_GETCONSTDESC = 6,
  CT_SAMPLERINDEX = 7, CT_GETCONST = 8, CT_GETCONSTBYNAME = 9,
  CT_GETCONSTELEMENT = 10, CT_SETDEFAULTS = 11, CT_SETVALUE = 12,
  CT_SETFLOAT = 17, CT_SETVECTOR = 19, CT_SETMATRIX = 21
};

static void* vm(void* obj, u32 slot) { return (*(void***)obj)[slot]; }
typedef i32 GSTD (*F0)(void*);
typedef i32 GSTD (*FP)(void*, const void*);
typedef i32 GSTD (*FU)(void*, u32);
typedef i32 GSTD (*FPP)(void*, const void*, const void*);
typedef i32 GSTD (*FPU)(void*, const void*, u32);
typedef i32 GSTD (*FPPU)(void*, const void*, const void*, u32);
typedef i32 GSTD (*FPF)(void*, const void*, float);
typedef i32 GSTD (*FPI)(void*, const void*, i32);
typedef const char* GSTD (*H0)(void*);
typedef const char* GSTD (*HU)(void*, u32);
typedef const char* GSTD (*H1)(void*, const void*);
typedef const char* GSTD (*HPU)(void*, const void*, u32);
typedef const char* GSTD (*HPP)(void*, const void*, const void*);

static u32 slen(const char* s) { u32 n = 0; while (s[n]) ++n; return n; }
static int seq(const char* a, const char* b) {
  if (!a || !b) return 0;
  u32 i = 0;
  while (a[i] && a[i] == b[i]) ++i;
  return a[i] == b[i];
}
static int contains(const char* hay, const char* needle) {
  if (!hay) return 0;
  const u32 n = slen(needle);
  for (u32 i = 0; hay[i]; ++i) {
    u32 k = 0;
    while (k < n && hay[i + k] == needle[k]) ++k;
    if (k == n) return 1;
  }
  return 0;
}
static void zero(void* p, u32 n) { u8* b = (u8*)p; for (u32 i = 0; i < n; ++i) b[i] = 0; }

// Recording IDirect3DDevice9: only the slots the effect and constant table
// are allowed to touch.
static void* g_dev_vtbl[128];
static void* g_dev_obj[2];
static u32 g_rs[256];
static u32 g_samp[8][16];
static void* g_tex_stage[8];
static float g_vs_const[32][4];
static i32 g_vs_bool[16];
static u32 g_const_calls;

static u32 GSTD dev_addref(void* self) { (void)self; return 2; }
static u32 GSTD dev_release(void* self) { (void)self; return 1; }
static i32 GSTD dev_set_rs(void* self, u32 id, u32 value) {
  (void)self; if (id < 256) g_rs[id] = value; return 0;
}
static i32 GSTD dev_set_texture(void* self, u32 stage, void* tex) {
  (void)self; if (stage < 8) g_tex_stage[stage] = tex; return 0;
}
static i32 GSTD dev_set_sampler(void* self, u32 stage, u32 id, u32 value) {
  (void)self; if (stage < 8 && id < 16) g_samp[stage][id] = value; return 0;
}
static i32 GSTD dev_set_shader(void* self, void* shader) {
  (void)self; (void)shader; return 0;
}
static i32 GSTD dev_vs_const_f(void* self, u32 start, const float* data, u32 count) {
  (void)self; ++g_const_calls;
  for (u32 i = 0; i < count && start + i < 32; ++i)
    for (u32 k = 0; k < 4; ++k) g_vs_const[start + i][k] = data[i * 4 + k];
  return 0;
}
static i32 GSTD dev_vs_const_b(void* self, u32 start, const i32* data, u32 count) {
  (void)self;
  for (u32 i = 0; i < count && start + i < 16; ++i) g_vs_bool[start + i] = data[i];
  return 0;
}

static void* g_tex_vtbl[4];
static void* g_tex_obj[2];

static const char g_fx[] =
    "#define TINT_R 1.0\n"
    "shared float4x4 g_world : WORLD;\n"
    "float4 g_tint : COLOR < string UIName = \"Tint\"; float UIMin = 0.0; >"
    " = float4(TINT_R, 0.5, 0.25, 1.0);\n"
    "float g_scale = 2.0;\n"
    "int g_count = 3;\n"
    "bool g_flag = true;\n"
    "string g_name = \"hero\";\n"
    "float g_weights[3] = {0.25, 0.5, 0.75};\n"
    "texture g_tex;\n"
    "sampler2D g_samp = sampler_state { Texture = <g_tex>;"
    " MinFilter = Linear; MagFilter = Point; AddressU = Clamp; };\n"
    "struct Light { float4 color; float intensity; };\n"
    "Light g_light;\n"
    "float4 VS(float4 pos : POSITION) : POSITION"
    " { return mul(pos, g_world) * g_scale; }\n"
    "float4 PS() : COLOR { return g_tint; }\n"
    "technique Main < string Script = \"draw\"; >\n"
    "{\n"
    "  pass P0\n"
    "  {\n"
    "    CullMode = None;\n"
    "    ZEnable = true;\n"
    "    AlphaBlendEnable = true;\n"
    "    SrcBlend = SrcAlpha;\n"
    "    DestBlend = InvSrcAlpha;\n"
    "    Sampler[0] = <g_samp>;\n"
    "    VertexShader = compile vs_2_0 VS();\n"
    "    PixelShader = compile ps_2_0 PS();\n"
    "  }\n"
    "  pass P1 { FillMode = Wireframe; VertexShader = NULL;"
    " PixelShader = NULL; }\n"
    "}\n"
    "technique Fallback { pass Only { ZWriteEnable = false; } }\n";

static const char g_path[] = "/tmp/tiramisu_d3dx9_effect_test.fx";
static const u16 g_path_w[] = {'/', 't', 'm', 'p', '/', 't', 'i', 'r', 'a', 'm',
                               'i', 's', 'u', '_', 'd', '3', 'd', 'x', '9', '_',
                               'e', 'f', 'f', 'e', 'c', 't', '_', 't', 'e', 's',
                               't', '.', 'f', 'x', 0};
static const u16 g_res_w[] = {'e', 'f', 'f', 'e', 'c', 't', 0};

// Byte-exact vs_3_0 shader with a CTAB comment: 5 constants
// (float4x4, float4, float[2], sampler2D, bool), creator and target
// strings, and default values. Type info is Class then Type, as
// d3dx9shader.h lays it out.
static u8 g_ctab[512];
static u32 g_shader[256];

static void put32(u32 at, u32 v) { *(u32*)(g_ctab + at) = v; }
static void put16(u32 at, u32 v) { *(u16*)(g_ctab + at) = (u16)v; }
static void putf(u32 at, float v) { *(float*)(g_ctab + at) = v; }
static u32 putstr(u32 at, const char* s) {
  u32 i = 0;
  while (s[i]) { g_ctab[at + i] = (u8)s[i]; ++i; }
  g_ctab[at + i] = 0;
  return at + i + 1;
}

static u32 build_shader(void) {
  zero(g_ctab, sizeof(g_ctab));
  zero(g_shader, sizeof(g_shader));
  const u32 infos = 28;            // 5 * 20
  const u32 types = infos + 100;   // 5 * 16
  const u32 defaults = types + 80;
  const u32 d_world = defaults;          // 64
  const u32 d_tint = d_world + 64;      // 16
  const u32 d_weights = d_tint + 16;    // 8
  const u32 d_flag = d_weights + 8;     // 4
  u32 str = d_flag + 4;
  const u32 s_creator = str; str = putstr(str, "TiramisuTest");
  const u32 s_target = str;  str = putstr(str, "vs_3_0");
  const u32 s_world = str;   str = putstr(str, "g_world");
  const u32 s_tint = str;    str = putstr(str, "g_tint");
  const u32 s_weights = str; str = putstr(str, "g_weights");
  const u32 s_tex = str;     str = putstr(str, "g_tex");
  const u32 s_flag = str;    str = putstr(str, "g_flag");
  const u32 ctab_bytes = (str + 3u) & ~3u;

  put32(0, 28);             // Size
  put32(4, s_creator);      // Creator
  put32(8, 0xfffe0300u);    // Version (vs_3_0)
  put32(12, 5);             // Constants
  put32(16, infos);         // ConstantInfo
  put32(20, 0);             // Flags
  put32(24, s_target);      // Target

  // name, register set/index/count, type info, default
  const u32 names[5] = {s_world, s_tint, s_weights, s_tex, s_flag};
  const u16 regset[5] = {2, 2, 2, 3, 0};   // FLOAT4, FLOAT4, FLOAT4, SAMPLER, BOOL
  const u16 regidx[5] = {0, 4, 5, 1, 0};
  const u16 regcnt[5] = {4, 1, 2, 1, 1};
  const u32 defs[5] = {d_world, d_tint, d_weights, 0, d_flag};
  // class, type, rows, columns, elements, struct members
  const u16 cls[5] = {2, 1, 0, 4, 0};
  const u16 typ[5] = {3, 3, 3, 12, 1};
  const u16 rows[5] = {4, 1, 1, 1, 1};
  const u16 cols[5] = {4, 4, 1, 1, 1};
  const u16 elems[5] = {1, 1, 2, 1, 1};
  for (u32 i = 0; i < 5; ++i) {
    const u32 info = infos + i * 20;
    put32(info, names[i]);
    put16(info + 4, regset[i]);
    put16(info + 6, regidx[i]);
    put16(info + 8, regcnt[i]);
    put16(info + 10, 0);
    put32(info + 12, types + i * 16);
    put32(info + 16, defs[i]);
    const u32 t = types + i * 16;
    put16(t, cls[i]);
    put16(t + 2, typ[i]);
    put16(t + 4, rows[i]);
    put16(t + 6, cols[i]);
    put16(t + 8, elems[i]);
    put16(t + 10, 0);
    put32(t + 12, 0);
  }
  for (u32 i = 0; i < 16; ++i) putf(d_world + i * 4, i % 5 == 0 ? 2.0f : 0.0f);
  putf(d_tint, 1.0f); putf(d_tint + 4, 0.5f);
  putf(d_tint + 8, 0.25f); putf(d_tint + 12, 1.0f);
  putf(d_weights, 0.25f); putf(d_weights + 4, 0.75f);
  put32(d_flag, 1);

  const u32 dwords = ctab_bytes / 4;
  g_shader[0] = 0xfffe0300u;                       // vs_3_0
  g_shader[1] = ((dwords + 1) << 16) | 0xfffeu;    // comment, data dwords
  g_shader[2] = 0x42415443u;                       // 'CTAB'
  for (u32 i = 0; i < dwords; ++i) g_shader[3 + i] = *(u32*)(g_ctab + i * 4);
  g_shader[3 + dwords] = 0x0000ffffu;              // END
  return ctab_bytes;
}

static const char* buffer_text(void* buf) {
  return buf ? (const char*)((void* GSTD (*)(void*))vm(buf, 3))(buf) : 0;
}
static u32 buffer_size(void* buf) {
  return buf ? ((u32 GSTD (*)(void*))vm(buf, 4))(buf) : 0;
}

u32 GSTD guest_d3dx9_effect_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;
  zero(g_dev_vtbl, sizeof(g_dev_vtbl));
  g_dev_vtbl[1] = (void*)dev_addref;
  g_dev_vtbl[2] = (void*)dev_release;
  g_dev_vtbl[57] = (void*)dev_set_rs;
  g_dev_vtbl[65] = (void*)dev_set_texture;
  g_dev_vtbl[69] = (void*)dev_set_sampler;
  g_dev_vtbl[92] = (void*)dev_set_shader;
  g_dev_vtbl[107] = (void*)dev_set_shader;
  g_dev_vtbl[94] = (void*)dev_vs_const_f;
  g_dev_vtbl[96] = (void*)dev_vs_const_f;
  g_dev_vtbl[98] = (void*)dev_vs_const_b;
  g_dev_obj[0] = g_dev_vtbl;
  void* dev = g_dev_obj;
  zero(g_tex_vtbl, sizeof(g_tex_vtbl));
  g_tex_vtbl[1] = (void*)dev_addref;
  g_tex_vtbl[2] = (void*)dev_release;
  g_tex_obj[0] = g_tex_vtbl;

  void* pool = 0;
  void* fx = 0;
  void* errors = 0;
  if (D3DXCreateEffectPool(&pool) != 0 || !pool) return 0;
  if (D3DXCreateEffectEx(dev, g_fx, slen(g_fx), 0, 0, 0, 0, pool, &fx,
                         &errors) != 0 || !fx)
    return 0;

  // 0: the .fx parsed into the objects it declares
  effect_desc ed;
  if (((FP)vm(fx, BE_GETDESC))(fx, &ed) == 0 && ed.parameters == 10 &&
      ed.techniques == 2 && ed.functions == 2 && ed.creator)
    bits |= 1u << 0;

  // 1: parameter description, semantic lookup, annotations
  param_desc pd;
  const char* tint = ((HPP)vm(fx, BE_GETPARAMBYNAME))(fx, 0, "g_tint");
  const char* by_sem = ((HPP)vm(fx, BE_GETPARAMBYSEMANTIC))(fx, 0, "COLOR");
  const char* ann = ((HPP)vm(fx, BE_GETANNOTATIONBYNAME))(fx, tint, "UIName");
  const char* ann_text = 0;
  if (ann) ((FPP)vm(fx, BE_GETSTRING))(fx, ann, &ann_text);
  if (tint && by_sem && seq(by_sem, "g_tint") &&
      ((FPP)vm(fx, BE_GETPARAMDESC))(fx, tint, &pd) == 0 &&
      seq(pd.name, "g_tint") && seq(pd.semantic, "COLOR") && pd.cls == 1 &&
      pd.type == 3 && pd.rows == 1 && pd.columns == 4 && pd.bytes == 16 &&
      pd.annotations == 2 && seq(ann_text, "Tint") &&
      ((HPU)vm(fx, BE_GETANNOTATION))(fx, tint, 1))
    bits |= 1u << 1;

  // 2: declared defaults, including the #define and the string
  float vec[4] = {0, 0, 0, 0};
  float scale = 0;
  i32 count = 0, flag = 0;
  const char* name = 0;
  float weights[3] = {0, 0, 0};
  if (((FPP)vm(fx, BE_GETVECTOR))(fx, "g_tint", vec) == 0 && vec[0] == 1.0f &&
      vec[1] == 0.5f && vec[2] == 0.25f && vec[3] == 1.0f &&
      ((FPP)vm(fx, BE_GETFLOAT))(fx, "g_scale", &scale) == 0 && scale == 2.0f &&
      ((FPP)vm(fx, BE_GETINT))(fx, "g_count", &count) == 0 && count == 3 &&
      ((FPP)vm(fx, BE_GETBOOL))(fx, "g_flag", &flag) == 0 && flag == 1 &&
      ((FPP)vm(fx, BE_GETSTRING))(fx, "g_name", &name) == 0 &&
      seq(name, "hero") &&
      ((FPPU)vm(fx, BE_GETFLOATARRAY))(fx, "g_weights", weights, 3) == 0 &&
      weights[0] == 0.25f && weights[2] == 0.75f)
    bits |= 1u << 2;

  // 3: set/get round-trips: matrix, transpose, vector, array element
  float mat[16], back[16], transposed[16];
  for (u32 i = 0; i < 16; ++i) mat[i] = (float)(i + 1);
  const float new_vec[4] = {0.125f, 0.25f, 0.5f, 1.0f};
  const char* element = ((HPU)vm(fx, BE_GETPARAMELEMENT))(fx, "g_weights", 1);
  float element_value = 0;
  if (element) {
    ((FPF)vm(fx, BE_SETFLOAT))(fx, element, 0.625f);
    ((FPP)vm(fx, BE_GETFLOAT))(fx, element, &element_value);
  }
  if (((FPP)vm(fx, BE_SETMATRIX))(fx, "g_world", mat) == 0 &&
      ((FPP)vm(fx, BE_GETMATRIX))(fx, "g_world", back) == 0 &&
      back[0] == 1.0f && back[1] == 2.0f && back[15] == 16.0f &&
      ((FPP)vm(fx, BE_GETMATRIXTRANSPOSE))(fx, "g_world", transposed) == 0 &&
      transposed[1] == 5.0f && transposed[4] == 2.0f &&
      ((FPP)vm(fx, BE_SETVECTOR))(fx, "g_tint", new_vec) == 0 &&
      ((FPP)vm(fx, BE_GETVECTOR))(fx, "g_tint", vec) == 0 &&
      vec[0] == 0.125f && element_value == 0.625f)
    bits |= 1u << 3;

  // 4: techniques, passes, functions, validation, parameter use
  technique_desc td;
  pass_desc psd;
  function_desc fd;
  const char* tech = ((HU)vm(fx, BE_GETTECH))(fx, 0);
  const char* pass = ((HPU)vm(fx, BE_GETPASS))(fx, tech, 0);
  const char* fn = ((H1)vm(fx, BE_GETFUNCBYNAME))(fx, "PS");
  if (tech && seq(tech, "Main") && pass && seq(pass, "P0") &&
      ((FPP)vm(fx, BE_GETTECHDESC))(fx, tech, &td) == 0 && td.passes == 2 &&
      td.annotations == 1 &&
      ((FPP)vm(fx, BE_GETPASSDESC))(fx, pass, &psd) == 0 &&
      seq(psd.name, "P0") &&
      ((FPP)vm(fx, BE_GETFUNCDESC))(fx, "VS", &fd) == 0 && seq(fd.name, "VS") &&
      fn && seq(fn, "PS") && ((HU)vm(fx, BE_GETFUNC))(fx, 1) &&
      seq(((H1)vm(fx, BE_GETTECHBYNAME))(fx, "Fallback"), "Fallback") &&
      seq(((HPP)vm(fx, BE_GETPASSBYNAME))(fx, tech, "P1"), "P1") &&
      ((FP)vm(fx, FX_VALIDATE))(fx, tech) == 0 &&
      ((FPP)vm(fx, FX_ISUSED))(fx, "g_world", tech) == 1 &&
      ((FPP)vm(fx, FX_ISUSED))(fx, "g_count", tech) == 0)
    bits |= 1u << 4;

  // 5: Begin/BeginPass apply the pass states and sampler to the device
  ((FPP)vm(fx, BE_SETTEXTURE))(fx, "g_tex", g_tex_obj);
  u32 passes = 0;
  typedef i32 GSTD (*FBegin)(void*, u32*, u32);
  if (((FP)vm(fx, FX_SETTECH))(fx, "Main") == 0 &&
      seq(((H0)vm(fx, FX_GETCURRENT))(fx), "Main") &&
      ((FBegin)vm(fx, FX_BEGIN))(fx, &passes, 0) == 0 && passes == 2 &&
      ((FU)vm(fx, FX_BEGINPASS))(fx, 0) == 0 &&
      g_rs[22] == 1 &&        // CullMode = None
      g_rs[7] == 1 &&         // ZEnable
      g_rs[27] == 1 &&        // AlphaBlendEnable
      g_rs[19] == 5 &&        // SrcBlend = SrcAlpha
      g_rs[20] == 6 &&        // DestBlend = InvSrcAlpha
      g_samp[0][6] == 2 &&    // MinFilter = Linear
      g_samp[0][5] == 1 &&    // MagFilter = Point
      g_samp[0][1] == 3 &&    // AddressU = Clamp
      g_tex_stage[0] == g_tex_obj &&
      ((F0)vm(fx, FX_COMMIT))(fx) == 0 &&
      ((F0)vm(fx, FX_ENDPASS))(fx) == 0 &&
      ((FU)vm(fx, FX_BEGINPASS))(fx, 1) == 0 && g_rs[8] == 2 &&
      ((F0)vm(fx, FX_ENDPASS))(fx) == 0 && ((F0)vm(fx, FX_END))(fx) == 0)
    bits |= 1u << 5;

  // 6: a pool shares the shared parameter with a second effect
  void* fx2 = 0;
  float shared_back[16];
  zero(shared_back, sizeof(shared_back));
  if (D3DXCreateEffectEx(dev, g_fx, slen(g_fx), 0, 0, 0, 0, pool, &fx2, 0) == 0 &&
      fx2 && ((FPP)vm(fx2, BE_GETMATRIX))(fx2, "g_world", shared_back) == 0 &&
      shared_back[0] == 1.0f && shared_back[15] == 16.0f) {
    void* got_pool = 0;
    if (((FP)vm(fx2, FX_GETPOOL))(fx2, &got_pool) == 0 && got_pool == pool)
      bits |= 1u << 6;
  }

  // 7: effect compiler: same parameter model, literals, effect round-trip,
  // and a diagnostic for unavailable shader compilation
  void* compiler = 0;
  if (D3DXCreateEffectCompiler(g_fx, slen(g_fx), 0, 0, 0, &compiler, 0) == 0 &&
      compiler) {
    effect_desc cd;
    i32 literal = 0;
    void* compiled = 0;
    void* shader = 0;
    void* shader_errors = 0;
    void* shader_ctab = 0;
    typedef i32 GSTD (*FCompileEffect)(void*, u32, void**, void**);
    typedef i32 GSTD (*FCompileShader)(void*, const char*, const char*, u32,
                                       void**, void**, void**);
    void* round_trip = 0;
    effect_desc rd;
    zero(&rd, sizeof(rd));
    if (((FP)vm(compiler, BE_GETDESC))(compiler, &cd) == 0 &&
        cd.techniques == 2 && cd.parameters == 10 &&
        ((FPI)vm(compiler, FXC_SETLITERAL))(compiler, "g_scale", 1) == 0 &&
        ((FPP)vm(compiler, FXC_GETLITERAL))(compiler, "g_scale", &literal) == 0 &&
        literal == 1 &&
        ((FCompileEffect)vm(compiler, FXC_COMPILEEFFECT))(compiler, 0, &compiled,
                                                          0) == 0 &&
        compiled && buffer_size(compiled) > 0 &&
        D3DXCreateEffectEx(dev, buffer_text(compiled), buffer_size(compiled), 0,
                           0, 0, 0, 0, &round_trip, 0) == 0 &&
        round_trip && ((FP)vm(round_trip, BE_GETDESC))(round_trip, &rd) == 0 &&
        rd.techniques == 2 &&
        ((FCompileShader)vm(compiler, FXC_COMPILESHADER))(
            compiler, "VS", "vs_2_0", 0, &shader, &shader_errors,
            &shader_ctab) == (i32)0x80004001u &&
        !shader && !shader_ctab && shader_errors &&
        contains(buffer_text(shader_errors), "No HLSL compiler") &&
        contains(buffer_text(compiled), "g_world"))
      bits |= 1u << 7;
    if (shader_errors) ((u32 GSTD (*)(void*))vm(shader_errors, 2))(shader_errors);
  }

  // 8: disassembly names what was parsed
  void* dis = 0;
  if (D3DXDisassembleEffect(fx, 0, &dis) == 0 && dis &&
      contains(buffer_text(dis), "technique Main") &&
      contains(buffer_text(dis), "technique Fallback") &&
      contains(buffer_text(dis), "g_tint") &&
      contains(buffer_text(dis), "pass P0") &&
      contains(buffer_text(dis), "CullMode"))
    bits |= 1u << 8;

  // 9: effect file forms (the host test writes the file)
  void* f1 = 0; void* f2 = 0; void* f3 = 0; void* f4 = 0;
  effect_desc file_desc;
  zero(&file_desc, sizeof(file_desc));
  if (D3DXCreateEffectFromFileA(dev, g_path, 0, 0, 0, 0, &f1, 0) == 0 && f1 &&
      D3DXCreateEffectFromFileW(dev, g_path_w, 0, 0, 0, 0, &f2, 0) == 0 && f2 &&
      D3DXCreateEffectFromFileExA(dev, g_path, 0, 0, "g_gain", 0, 0, &f3, 0) == 0 &&
      f3 &&
      D3DXCreateEffectFromFileExW(dev, g_path_w, 0, 0, 0, 0, 0, &f4, 0) == 0 &&
      f4 && ((FP)vm(f1, BE_GETDESC))(f1, &file_desc) == 0 &&
      file_desc.techniques == 1 &&
      seq(((H1)vm(f1, BE_GETTECHBYNAME))(f1, "FileTech"), "FileTech"))
    bits |= 1u << 9;

  // 10: compiler file forms
  void* c1 = 0; void* c2 = 0;
  if (D3DXCreateEffectCompilerFromFileA(g_path, 0, 0, 0, &c1, 0) == 0 && c1 &&
      D3DXCreateEffectCompilerFromFileW(g_path_w, 0, 0, 0, &c2, 0) == 0 && c2 &&
      seq(((H1)vm(c2, BE_GETTECHBYNAME))(c2, "FileTech"), "FileTech"))
    bits |= 1u << 10;

  // 11: resource forms on a PE with no such resource
  void* r = 0;
  if (D3DXCreateEffectFromResourceA(dev, 0, "effect", 0, 0, 0, 0, &r, 0) ==
          HR_INVALIDDATA &&
      D3DXCreateEffectFromResourceW(dev, 0, g_res_w, 0, 0, 0, 0, &r, 0) ==
          HR_INVALIDDATA &&
      D3DXCreateEffectFromResourceExA(dev, 0, "effect", 0, 0, 0, 0, 0, &r, 0) ==
          HR_INVALIDDATA &&
      D3DXCreateEffectFromResourceExW(dev, 0, g_res_w, 0, 0, 0, 0, 0, &r, 0) ==
          HR_INVALIDDATA &&
      D3DXCreateEffectCompilerFromResourceA(0, "effect", 0, 0, 0, &r, 0) ==
          HR_INVALIDDATA &&
      D3DXCreateEffectCompilerFromResourceW(0, g_res_w, 0, 0, 0, &r, 0) ==
          HR_INVALIDDATA && !r)
    bits |= 1u << 11;

  // 12: invalid arguments and binary .fxo are named failures
  void* bad = 0;
  static const u8 binary_fx[8] = {0x01, 0x09, 0xff, 0xfe, 0, 0, 0, 0};
  static const u32 no_ctab[3] = {0xfffe0300u, 0x0000ffffu, 0};
  if (D3DXCreateEffectEx(0, g_fx, slen(g_fx), 0, 0, 0, 0, 0, &bad, 0) ==
          HR_INVALIDCALL &&
      D3DXCreateEffectCompiler(0, 0, 0, 0, 0, &bad, 0) == HR_INVALIDCALL &&
      D3DXCreateEffectPool(0) == HR_INVALIDCALL &&
      D3DXDisassembleEffect(0, 0, &bad) == HR_INVALIDCALL &&
      D3DXGetShaderConstantTableEx(0, 0, &bad) == HR_INVALIDCALL &&
      D3DXGetShaderConstantTableEx(no_ctab, 0, &bad) == HR_INVALIDDATA &&
      D3DXCreateEffectEx(dev, binary_fx, 8, 0, 0, 0, 0, 0, &bad, 0) == HR_NOTIMPL &&
      D3DXCreateEffectFromFileA(dev, "/tmp/tiramisu_no_such_effect.fx", 0, 0, 0,
                                0, &bad, 0) == HR_INVALIDDATA)
    bits |= 1u << 12;

  // 13: CTAB header and constant enumeration
  const u32 ctab_bytes = build_shader();
  void* ct = 0;
  ctab_desc ctd;
  zero(&ctd, sizeof(ctd));
  if (D3DXGetShaderConstantTableEx(g_shader, 0x20000u /* LARGEADDRESSAWARE */,
                                   &ct) == 0 &&
      ct && ((FP)vm(ct, CT_GETDESC))(ct, &ctd) == 0 &&
      seq(ctd.creator, "TiramisuTest") && ctd.version == 0xfffe0300u &&
      ctd.constants == 5 && seq(((HPU)vm(ct, CT_GETCONST))(ct, 0, 0), "g_world") &&
      seq(((HPU)vm(ct, CT_GETCONST))(ct, 0, 4), "g_flag") &&
      ((HPU)vm(ct, CT_GETCONST))(ct, 0, 5) == 0 &&
      buffer_size(ct) == ctab_bytes)
    bits |= 1u << 13;

  // 14: CTAB constant descriptions, defaults, sampler, array element
  if (ct) {
    constant_desc world, tint_c, weights_c, tex_c;
    u32 one = 1;
    typedef i32 GSTD (*FConstDesc)(void*, const char*, constant_desc*, u32*);
    const char* element1 = ((HPU)vm(ct, CT_GETCONSTELEMENT))(ct, "g_weights", 1);
    constant_desc element_desc;
    zero(&element_desc, sizeof(element_desc));
    if (element1)
      ((FConstDesc)vm(ct, CT_GETCONSTDESC))(ct, element1, &element_desc, &one);
    one = 1;
    if (((FConstDesc)vm(ct, CT_GETCONSTDESC))(ct, "g_world", &world, &one) == 0 &&
        world.register_set == 2 && world.register_index == 0 &&
        world.register_count == 4 && world.cls == 2 && world.type == 3 &&
        world.rows == 4 && world.columns == 4 && world.elements == 1 &&
        world.bytes == 64 && world.default_value &&
        ((const float*)world.default_value)[0] == 2.0f &&
        ((FConstDesc)vm(ct, CT_GETCONSTDESC))(ct, "g_tint", &tint_c, &one) == 0 &&
        tint_c.register_index == 4 && tint_c.cls == 1 && tint_c.columns == 4 &&
        ((const float*)tint_c.default_value)[1] == 0.5f &&
        ((FConstDesc)vm(ct, CT_GETCONSTDESC))(ct, "g_weights", &weights_c, &one) == 0 &&
        weights_c.elements == 2 && weights_c.register_count == 2 &&
        weights_c.bytes == 8 &&
        ((FConstDesc)vm(ct, CT_GETCONSTDESC))(ct, "g_tex", &tex_c, &one) == 0 &&
        tex_c.register_set == 3 && tex_c.type == 12 &&
        ((u32 GSTD (*)(void*, const char*))vm(ct, CT_SAMPLERINDEX))(ct, "g_tex") == 1 &&
        element_desc.register_index == 6 && element_desc.elements == 1 &&
        ((const float*)element_desc.default_value)[0] == 0.75f &&
        seq(((HPP)vm(ct, CT_GETCONSTBYNAME))(ct, 0, "g_flag"), "g_flag"))
      bits |= 1u << 14;
  }

  // 15: CTAB uploads land in the right constant registers
  if (ct) {
    typedef i32 GSTD (*FSetP)(void*, void*, const char*, const void*);
    typedef i32 GSTD (*FSetF)(void*, void*, const char*, float);
    float upload[16];
    for (u32 i = 0; i < 16; ++i) upload[i] = (float)(i * 2 + 1);
    const float tint_v[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    g_const_calls = 0;
    if (((FSetP)vm(ct, CT_SETMATRIX))(ct, dev, "g_world", upload) == 0 &&
        g_vs_const[0][0] == 1.0f && g_vs_const[0][3] == 7.0f &&
        g_vs_const[3][3] == 31.0f &&
        ((FSetP)vm(ct, CT_SETVECTOR))(ct, dev, "g_tint", tint_v) == 0 &&
        g_vs_const[4][0] == 0.25f && g_vs_const[4][2] == 0.75f &&
        ((FSetF)vm(ct, CT_SETFLOAT))(ct, dev, "g_weights", 0.375f) == 0 &&
        g_vs_const[5][0] == 0.375f && g_const_calls == 3 &&
        ((FP)vm(ct, CT_SETDEFAULTS))(ct, dev) == 0 &&
        g_vs_const[0][0] == 2.0f && g_vs_const[4][1] == 0.5f &&
        g_vs_const[6][0] == 0.75f && g_vs_bool[0] == 1)
      bits |= 1u << 15;
  }

  // 16: struct members alias the parameter storage
  const char* light_color = ((HPU)vm(fx, BE_GETPARAM))(fx, "g_light", 0);
  float light_raw[5];
  zero(light_raw, sizeof(light_raw));
  const float light_vec[4] = {1.0f, 0.75f, 0.5f, 1.0f};
  if (light_color && seq(light_color, "color") &&
      ((FPP)vm(fx, BE_SETVECTOR))(fx, light_color, light_vec) == 0 &&
      ((FPPU)vm(fx, BE_GETVALUE))(fx, "g_light", light_raw, 20) == 0 &&
      light_raw[0] == 1.0f && light_raw[1] == 0.75f &&
      seq(((HPP)vm(fx, BE_GETPARAMBYNAME))(fx, "g_light", "intensity"),
          "intensity"))
    bits |= 1u << 16;

  // 17: parameter blocks and cloning
  float after = 0;
  void* clone = 0;
  typedef i32 GSTD (*FClone)(void*, void*, void**);
  if (((F0)vm(fx, FX_BEGINBLOCK))(fx) == 0) {
    ((FPF)vm(fx, BE_SETFLOAT))(fx, "g_scale", 9.0f);
    const char* block = ((H0)vm(fx, FX_ENDBLOCK))(fx);
    ((FPF)vm(fx, BE_SETFLOAT))(fx, "g_scale", 1.0f);
    if (block && ((FP)vm(fx, FX_APPLYBLOCK))(fx, block) == 0 &&
        ((FPP)vm(fx, BE_GETFLOAT))(fx, "g_scale", &after) == 0 &&
        after == 9.0f && ((FP)vm(fx, FX_DELETEBLOCK))(fx, block) == 0 &&
        ((FClone)vm(fx, FX_CLONE))(fx, dev, &clone) == 0 && clone &&
        ((FPP)vm(clone, BE_GETFLOAT))(clone, "g_scale", &after) == 0 &&
        after == 9.0f)
      bits |= 1u << 17;
  }

  return bits;
}
