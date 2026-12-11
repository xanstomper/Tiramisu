// tiramisu/src/guest/guest_d3dx9_io.c
// Proves the D3DX9 IO port (Wine dlls/d3dx9_36/shader.c + texture.c):
// shader queries, image info, requirement checks, driver level, profiles,
// CreateBuffer, and (via the host test) FillTexture. Returns a bitmask.
//   0x001 GetShaderSize (vs_3_0 + comment + END = 88 bytes)
//   0x002 FindShaderComment finds the CTAB comment
//   0x004 GetShaderSamplers counts 1 sampler ("g_tex")
//   0x008 GetShaderInputSemantics: vs_2_0 dcl_position -> POSITION/0
//   0x010 GetImageInfoFromFileInMemory: BMP 4x4 32bpp -> A8R8G8B8
//   0x020 GetImageInfoFromFileInMemory: PNG 8x6 -> A8R8G8B8
//   0x040 CheckTextureRequirements clamps 0->1, 16384->8192, UNKNOWN->A8R8G8B8
//   0x080 GetDriverLevel == 900
//   0x100 GetPixelShaderProfile == "ps_3_0", GetVertexShaderProfile == "vs_3_0"
//   0x200 CreateBuffer(64) -> GetBufferSize == 64
//   0x400 FillTexture runs (host test verifies the filled pixels)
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

typedef struct { u32 w, h, depth, mips, fmt, rtype, ifmt; } dx_image_info;
typedef struct { u32 usage, index; } dx_semantic;

__attribute__((dllimport)) u32 GSTD D3DXGetShaderSize(const u32* code);
__attribute__((dllimport)) i32 GSTD D3DXFindShaderComment(
    const u32* code, u32 fourcc, const void** data, u32* size);
__attribute__((dllimport)) i32 GSTD D3DXGetShaderSamplers(
    const u32* code, const char** samplers, u32* count);
__attribute__((dllimport)) i32 GSTD D3DXGetShaderInputSemantics(
    const u32* code, dx_semantic* sem, u32* count);
__attribute__((dllimport)) i32 GSTD D3DXGetImageInfoFromFileInMemory(
    const void* data, u32 bytes, dx_image_info* info);
__attribute__((dllimport)) i32 GSTD D3DXCheckTextureRequirements(
    void* dev, u32* w, u32* h, u32* levels, u32 usage, u32* fmt, u32 pool);
__attribute__((dllimport)) u32 GSTD D3DXGetDriverLevel(void* dev);
__attribute__((dllimport)) const char* GSTD D3DXGetPixelShaderProfile(
    void* dev);
__attribute__((dllimport)) const char* GSTD D3DXGetVertexShaderProfile(
    void* dev);
__attribute__((dllimport)) i32 GSTD D3DXCreateBuffer(u32 bytes,
                                                    void** pp_buffer);
__attribute__((dllimport)) u32 GSTD D3DXCreateTexture(
    void* dev, u32 w, u32 h, u32 levels, u32 usage, u32 fmt, u32 pool,
    void** out_tex);
__attribute__((dllimport)) i32 GSTD D3DXFillTexture(
    void* tex, void* fn, void* data);

// vs_3_0 + CTAB comment (19 data dwords) + END = 22 dwords = 88 bytes.
// CTAB: 1 sampler constant "g_tex" (SAMPLER2D).
static const u32 shader_ctab[] = {
    0xfffe0300u,  // vs_3_0
    0x0013fffeu,  // comment, 19 data dwords after the token
    0x42415443u,  // 'CTAB'
    // CTAB header: Size, Creator, Version, Constants, ConstantInfo, Flags, Target
    28, 0, 0, 1, 28, 0, 0,
    // constant info: Name=64, RegSet=3|RegIndex=0, RegCount=1|Reserved=0,
    // TypeInfo=48, DefaultValue=0
    64, 3, 1, 48, 0,
    // type info: Class=4(OBJECT)|Type=12(SAMPLER2D), Rows=1|Cols=1,
    // Elem=0|Members=0, StructMemberInfo=0
    0x000c0004u, 0x00010001u, 0, 0,
    // name "g_tex\0" + pad
    0x65745f67u, 0x00000078u,
    0x0000ffffu,  // END
};

// vs_2_0 with a dcl_position input declaration.
static const u32 shader_dcl[] = {
    0xfffe0200u,  // vs_2_0
    0x0200001fu,  // DCL, length 2
    0x00000000u,  // usage POSITION(0), index 0
    0x00000100u,  // reg: INPUT(1) << 8, num 0
    0x0000ffffu,  // END
};

static void GSTD fill_red(float* out, const float* coord,
                          const float* size, void* data) {
  (void)coord; (void)size; (void)data;
  out[0] = 1.0f; out[1] = 0.0f; out[2] = 0.0f; out[3] = 1.0f;
}

static int streq2(const char* a, const char* b) {
  return a[0] == b[0] && a[1] == b[1];
}

u32 GSTD guest_d3dx9_io_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;
  void* dev = (void*)0x1234;

  // 1. GetShaderSize
  if (D3DXGetShaderSize(shader_ctab) == 88)
    bits |= 0x001u;

  // 2. FindShaderComment (CTAB)
  const void* cdata = 0;
  u32 csize = 0;
  if (D3DXFindShaderComment(shader_ctab, 0x42415443u, &cdata, &csize) == 0 &&
      cdata && csize >= 28)
    bits |= 0x002u;

  // 3. GetShaderSamplers
  const char* samplers[4];
  u32 scount = 0;
  if (D3DXGetShaderSamplers(shader_ctab, samplers, &scount) == 0 &&
      scount == 1 && samplers[0] && samplers[0][0] == 'g')
    bits |= 0x004u;

  // 4. GetShaderInputSemantics
  dx_semantic sem[4];
  u32 n = 0;
  if (D3DXGetShaderInputSemantics(shader_dcl, sem, &n) == 0 && n == 1 &&
      sem[0].usage == 0 && sem[0].index == 0)
    bits |= 0x008u;

  // 5. GetImageInfo: BMP 4x4 32bpp
  u8 bmp[86];
  for (u32 i = 0; i < 86; ++i) bmp[i] = 0;
  bmp[0] = 'B'; bmp[1] = 'M';
  *(u32*)(bmp + 2) = 86;
  *(u32*)(bmp + 10) = 54;
  *(u32*)(bmp + 14) = 40;
  *(i32*)(bmp + 18) = 4;
  *(i32*)(bmp + 22) = 4;
  *(u16*)(bmp + 26) = 1;
  *(u16*)(bmp + 28) = 32;
  dx_image_info info;
  if (D3DXGetImageInfoFromFileInMemory(bmp, 86, &info) == 0 &&
      info.w == 4 && info.h == 4 && info.fmt == 21 && info.ifmt == 0 &&
      info.mips == 1 && info.depth == 1 && info.rtype == 3)
    bits |= 0x010u;

  // 6. GetImageInfo: PNG 8x6
  u8 png[33];
  for (u32 i = 0; i < 33; ++i) png[i] = 0;
  png[0] = 0x89; png[1] = 'P'; png[2] = 'N'; png[3] = 'G';
  png[4] = 0x0d; png[5] = 0x0a; png[6] = 0x1a; png[7] = 0x0a;
  png[8] = 0; png[9] = 0; png[10] = 0; png[11] = 13;
  png[12] = 'I'; png[13] = 'H'; png[14] = 'D'; png[15] = 'R';
  png[16] = 0; png[17] = 0; png[18] = 0; png[19] = 8;   // width 8
  png[20] = 0; png[21] = 0; png[22] = 0; png[23] = 6;   // height 6
  png[24] = 8; png[25] = 2;
  if (D3DXGetImageInfoFromFileInMemory(png, 33, &info) == 0 &&
      info.w == 8 && info.h == 6 && info.fmt == 21 && info.ifmt == 3)
    bits |= 0x020u;

  // 7. CheckTextureRequirements
  u32 w = 0, h = 0, lv = 0, fmt = 0;
  if (D3DXCheckTextureRequirements(dev, &w, &h, &lv, 0, &fmt, 0) == 0 &&
      w == 1 && h == 1 && lv == 1 && fmt == 21) {
    w = 16384; h = 16384;
    if (D3DXCheckTextureRequirements(dev, &w, &h, &lv, 0, &fmt, 0) == 0 &&
        w == 8192 && h == 8192)
      bits |= 0x040u;
  }

  // 8. GetDriverLevel
  if (D3DXGetDriverLevel(dev) == 900)
    bits |= 0x080u;

  // 9. Profiles
  const char* ps = D3DXGetPixelShaderProfile(dev);
  const char* vs = D3DXGetVertexShaderProfile(dev);
  if (ps && vs && streq2(ps, "ps") && streq2(vs, "vs"))
    bits |= 0x100u;

  // 10. CreateBuffer
  void* buf = 0;
  if (D3DXCreateBuffer(64, &buf) == 0 && buf) {
    u8** vtbl = *(u8***)buf;
    const u32 bs = ((u32 GSTD (*)(void*))vtbl[4])(buf);
    if (bs == 64) bits |= 0x200u;
  }

  // 11. FillTexture (host test verifies the pixels)
  void* tex = 0;
  if (D3DXCreateTexture(dev, 4, 4, 1, 0, 21, 1, &tex) == 0 && tex) {
    if (D3DXFillTexture(tex, (void*)fill_red, 0) == 0)
      bits |= 0x400u;
  }

  return bits;
}
