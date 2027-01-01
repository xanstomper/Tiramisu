// tiramisu/tests/test_d3d8.cpp
// The D3D8 bridge: a guest goes through the D3D8 lifecycle (device, texture,
// vertex/index buffers, locks, state, transform, draw, present, DWORD-handle
// shaders, SetIndices base vertex, CopyRects) and the host hooks observe
// every GPU action.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_d3d9.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_d3d8(void);
}

namespace {

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    // ASan's shadow gap swallows the guest's usual preferred bases
    // (0x140000000 is INSIDE it — measured "unknown-crash" false positives):
    // under sanitizers, let the kernel pick and let the loader relocate.
#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && \
    (defined(__clang__) && __has_feature(address_sanitizer)))
    const uintptr_t gap_lo = 0x00008fff7000ull, gap_hi = 0x02008fff6fffull;
    if (preferred_base >= gap_lo && preferred_base <= gap_hi) preferred_base = 0;
#endif
    if (preferred_base)
      p = mmap((void*)(uintptr_t)preferred_base, bytes, PROT_READ | PROT_WRITE,
               MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) return nullptr;
  if (g_extent_count < 16) {
    g_extents[g_extent_count].base = p;
    g_extents[g_extent_count].len = bytes;
    ++g_extent_count;
  }
  return p;
}
int linux_protect(void* base, size_t bytes, unsigned prot) {
  int p = 0;
  if (prot & TRT_PROT_R) p |= PROT_READ;
  if (prot & TRT_PROT_W) p |= PROT_WRITE;
  if (prot & TRT_PROT_X) p |= PROT_EXEC;
  const size_t page = (size_t)sysconf(_SC_PAGESIZE);
  const uintptr_t b = (uintptr_t)base & ~(uintptr_t)(page - 1);
  const size_t len = ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}
void linux_release(void* base, size_t) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
}
// Log capture: the backend log callback receives every trt_core_log line, so
// the tests can assert the bridge's named log lines actually fired.
char g_logbuf[1 << 18];
size_t g_loglen = 0;
void linux_log(const char* line) {
  printf("  [trt] %s\n", line);
  if (!line) return;
  const size_t n = strlen(line);
  if (g_loglen + n + 2 < sizeof(g_logbuf)) {
    memcpy(g_logbuf + g_loglen, line, n);
    g_loglen += n;
    g_logbuf[g_loglen++] = '\n';
    g_logbuf[g_loglen] = '\0';
  }
}
bool log_has(const char* needle) {
  return needle && strstr(g_logbuf, needle) != nullptr;
}
void log_clear() { g_loglen = 0; g_logbuf[0] = '\0'; }

u8* read_file(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n);
  const size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  *size = got;
  return buf;
}

u64 win64_call(void* fn, u64 a, u64 b, u64 c) {
  u64 args[3] = {a, b, c};
  u64 ret;
  asm volatile(
    "movq %[a0], %%rcx\n"
    "movq %[a1], %%rdx\n"
    "movq %[a2], %%r8\n"
    "subq $48, %%rsp\n"
    "call *%[fn]\n"
    "addq $48, %%rsp\n"
    : "=a"(ret)
    : [a0] "m"(args[0]), [a1] "m"(args[1]), [a2] "m"(args[2]),
      [fn] "r"(fn)
    : "rcx", "rdx", "r8", "r9", "r10", "r11",
      "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "memory", "cc");
  return ret;
}

// ---- host hook observation (what the console backend would do) ----
int g_tex_created = 0, g_buf_created = 0;
int g_cleared = 0, g_presented = 0;
u32 g_rs_count = 0;
u32 g_last_fvf = 0;
u32 g_draw_count = 0, g_last_draw_prim = 0, g_last_draw_count = 0;
u32 g_last_base_index = 0xFFFFFFFF;
float g_vp_w = 0, g_vp_h = 0;

d3d9_handle hk_create_tex(u32 w, u32 h, u32 levels, u32 usage, u32 fmt, void* user) {
  (void)w; (void)h; (void)levels; (void)usage; (void)fmt; (void)user;
  ++g_tex_created;
  return (d3d9_handle)(0x1000 + g_tex_created);
}
d3d9_handle hk_create_buf(u32 bytes, u32 is_index, void* user) {
  (void)bytes; (void)is_index; (void)user;
  ++g_buf_created;
  return (d3d9_handle)(0x2000 + g_buf_created);
}
void* hk_lock(d3d9_handle h, u32 level, u32 off, u32 bytes, void* user) {
  (void)h; (void)level; (void)off; (void)bytes; (void)user;
  return nullptr;  // defer to the bridge's scratch buffer
}
void hk_unlock(d3d9_handle h, void* user) { (void)h; (void)user; }
void hk_release(d3d9_handle h, void* user) { (void)h; (void)user; }
void hk_clear(u32 flags, u32 color, float z, u32 stencil, void* user) {
  (void)flags; (void)color; (void)z; (void)stencil; (void)user;
  ++g_cleared;
}
void hk_present(void* user) { (void)user; ++g_presented; }
void hk_set_viewport(const d3d9_viewport* vp, void* user) {
  (void)user;
  if (vp) { g_vp_w = (float)vp->w; g_vp_h = (float)vp->h; }
}
void hk_set_texture(u32 stage, d3d9_handle h, void* user) {
  (void)stage; (void)h; (void)user;
}
void hk_set_transform(u32 kind, const float* m, void* user) {
  (void)kind; (void)m; (void)user;
}
void hk_set_fvf(u32 fvf, void* user) { (void)fvf; (void)user; g_last_fvf = fvf; }
void hk_set_rs(u32 state, u32 value, void* user) {
  (void)state; (void)value;
  (void)user;
  ++g_rs_count;
}
void hk_set_sampler(u32 stage, u32 state, u32 value, void* user) {
  (void)stage; (void)state; (void)value; (void)user;
}
void hk_draw(u32 prim, d3d9_handle vb, d3d9_handle ib, u32 base_index,
             u32 min_index, u32 num_vertices, u32 start_index, u32 prim_count,
             void* user) {
  (void)vb; (void)min_index; (void)num_vertices; (void)start_index;
  (void)user;
  ++g_draw_count;
  g_last_draw_prim = prim;
  g_last_draw_count = prim_count;
  if (ib) g_last_base_index = base_index;
}

int g_copy_rect_calls = 0;
int g_last_copy_w = 0, g_last_copy_h = 0;
void hk_copy_rect(u32 dst_handle, u32 dst_sub, int dx, int dy, u32 src_handle,
                  u32 src_sub, int sx, int sy, int w, int h, void* user) {
  (void)dst_handle; (void)dst_sub; (void)dx; (void)dy; (void)src_handle;
  (void)src_sub; (void)sx; (void)sy; (void)user;
  ++g_copy_rect_calls;
  g_last_copy_w = w;
  g_last_copy_h = h;
}

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_d3d8 <guest.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_d3d8();

  // the host's D3D11 backend binds its hooks here (same pattern as d3d9)
  d3d9_hooks hk;
  memset(&hk, 0, sizeof(hk));
  hk.width = 1920;
  hk.height = 1080;
  hk.create_tex = &hk_create_tex;
  hk.create_buf = &hk_create_buf;
  hk.lock = &hk_lock;
  hk.unlock = &hk_unlock;
  hk.release = &hk_release;
  hk.clear = &hk_clear;
  hk.present = &hk_present;
  hk.set_viewport = &hk_set_viewport;
  hk.set_texture = &hk_set_texture;
  hk.set_transform = &hk_set_transform;
  hk.set_fvf = &hk_set_fvf;
  hk.set_rs = &hk_set_rs;
  hk.set_sampler = &hk_set_sampler;
  hk.draw = &hk_draw;
  hk.copy_rect = &hk_copy_rect;
  trt_d3d9_set_hooks(&hk);

  printf("tiramisu D3D8 bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3d8 bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x1fff)\n", (unsigned long long)ret);

  CHECK(ret & 0x001u, "Direct3DCreate8 -> object");
  CHECK(ret & 0x002u, "GetAdapterCount >= 1");
  CHECK(ret & 0x004u, "CreateDevice succeeded (slot 15)");
  CHECK(ret & 0x008u, "texture LockRect/UnlockRect OK");
  CHECK(ret & 0x010u, "vertex buffer Lock/Unlock OK");
  CHECK(ret & 0x020u, "render state + transform + FVF accepted");
  CHECK(ret & 0x040u, "DrawPrimitiveUP + Present OK");
  CHECK(ret & 0x080u, "BeginScene/EndScene/Clear OK");
  CHECK(ret & 0x100u, "index buffer + SetIndices(base) + indexed draw OK");
  CHECK(ret & 0x200u, "GetDeviceCaps sane (D3DCAPS8 layout)");
  CHECK(ret & 0x400u, "CreateVertexShader -> DWORD handle");
  CHECK(ret & 0x800u, "CopyRects (D3D8-only) OK");
  CHECK(ret & 0x1000u,
        "caps detail: VS1.1/PS1.4/streams1/aniso16/no overrun");

  // host-side observation: the hooks actually fired
  CHECK(g_tex_created == 1, "hook: 1 texture created");
  CHECK(g_buf_created == 2, "hook: 2 buffers created (vb + ib)");
  CHECK(g_cleared >= 1, "hook: Clear reached the host");
  CHECK(g_presented == 1, "hook: Present reached the host");
  CHECK(g_rs_count >= 2, "hook: render states marshalled");
  CHECK(g_last_fvf == 0x42, "hook: FVF via shader handle = 0x42");
  CHECK(g_draw_count >= 2, "hook: both draws reached the host");
  CHECK(g_last_draw_prim == 4 /*TRIANGLELIST*/, "hook: prim type TRIANGLELIST");
  CHECK(g_last_base_index == 16, "hook: D3D8 SetIndices base vertex = 16");
  CHECK(g_vp_w == 1280.0f && g_vp_h == 720.0f,
        "hook: viewport = present params 1280x720");

  // Stateful D3D8 device getters/setters: Transform, Viewport, Material,
  // Light, LightEnable, ClipPlane, RenderState, ClipStatus, TSS, Palette, ValidateDevice.
  {
    typedef void*(TRT_GUEST_ABI * d3d8_create_fn)(u32);
    auto create8 = (d3d8_create_fn)trt_resolve_module(nullptr, "d3d8.dll",
                                                      "Direct3DCreate8", 0);
    void* d3d = create8 ? create8(220) : nullptr;
    void* dev = nullptr;
    if (d3d) {
      void** vt = *(void***)d3d;
      typedef int(TRT_GUEST_ABI * create_dev_fn)(void*, u32, u32, void*, u32,
                                                 void*, void**);
      u32 pp[16] = {1280, 720, 21, 1, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0};
      ((create_dev_fn)vt[15])(d3d, 0, 1, nullptr, 0x40, pp, &dev);
    }
    CHECK(dev != nullptr, "D3D8 stateful test: device created");
    if (dev) {
      void** dvt = *(void***)dev;
      // Transform (slots 37/38)
      typedef int(TRT_GUEST_ABI * set_xf_fn)(void*, u32, const void*);
      typedef int(TRT_GUEST_ABI * get_xf_fn)(void*, u32, void*);
      float m_in[16] = {2, 0, 0, 0, 0, 3, 0, 0, 0, 0, 4, 0, 5, 6, 7, 1};
      float m_out[16] = {};
      CHECK(((set_xf_fn)dvt[37])(dev, 256, m_in) == 0 &&
                ((get_xf_fn)dvt[38])(dev, 256, m_out) == 0 &&
                m_out[0] == 2.0f && m_out[14] == 7.0f,
            "D3D8 SetTransform/GetTransform round-trips");

      // Viewport (slots 40/41)
      typedef int(TRT_GUEST_ABI * set_vp_fn)(void*, const void*);
      typedef int(TRT_GUEST_ABI * get_vp_fn)(void*, void*);
      u32 vp_in[6] = {10, 20, 640, 480, 0, 0x3F800000u}, vp_out[6] = {};
      CHECK(((set_vp_fn)dvt[40])(dev, vp_in) == 0 &&
                ((get_vp_fn)dvt[41])(dev, vp_out) == 0 &&
                vp_out[0] == 10 && vp_out[2] == 640 && vp_out[3] == 480,
            "D3D8 SetViewport/GetViewport round-trips");

      // Material (42/43), Light (44/45), LightEnable (46/47), ClipPlane (48/49)
      typedef int(TRT_GUEST_ABI * set_mat_fn)(void*, const void*);
      typedef int(TRT_GUEST_ABI * get_mat_fn)(void*, void*);
      float mat_in[17] = {0.8f}; mat_in[16] = 16.0f;
      float mat_out[17] = {};
      CHECK(((set_mat_fn)dvt[42])(dev, mat_in) == 0 &&
                ((get_mat_fn)dvt[43])(dev, mat_out) == 0 &&
                mat_out[0] == 0.8f && mat_out[16] == 16.0f,
            "D3D8 SetMaterial/GetMaterial round-trips");

      typedef int(TRT_GUEST_ABI * set_light_fn)(void*, u32, const void*);
      typedef int(TRT_GUEST_ABI * get_light_fn)(void*, u32, void*);
      typedef int(TRT_GUEST_ABI * set_le_fn)(void*, u32, int);
      typedef int(TRT_GUEST_ABI * get_le_fn)(void*, u32, int*);
      u32 l_in[26] = {1}; l_in[10] = 0x55667788u;
      u32 l_out[26] = {};
      int en = 0;
      CHECK(((set_light_fn)dvt[44])(dev, 0, l_in) == 0 &&
                ((get_light_fn)dvt[45])(dev, 0, l_out) == 0 &&
                l_out[0] == 1 && l_out[10] == 0x55667788u &&
                ((set_le_fn)dvt[46])(dev, 0, 1) == 0 &&
                ((get_le_fn)dvt[47])(dev, 0, &en) == 0 && en == 1,
            "D3D8 SetLight/GetLight/LightEnable/GetLightEnable round-trips");

      typedef int(TRT_GUEST_ABI * set_cp_fn)(void*, u32, const float*);
      typedef int(TRT_GUEST_ABI * get_cp_fn)(void*, u32, float*);
      float cp_in[4] = {0, 1, 0, -2}, cp_out[4] = {};
      CHECK(((set_cp_fn)dvt[48])(dev, 0, cp_in) == 0 &&
                ((get_cp_fn)dvt[49])(dev, 0, cp_out) == 0 && cp_out[3] == -2.0f,
            "D3D8 SetClipPlane/GetClipPlane round-trips");

      // RenderState (50/51), ClipStatus (58/59), TSS (62/63), ValidateDevice (64), Palette (68/69)
      typedef int(TRT_GUEST_ABI * set_rs_fn)(void*, u32, u32);
      typedef int(TRT_GUEST_ABI * get_rs_fn)(void*, u32, u32*);
      u32 rs_val = 0;
      CHECK(((set_rs_fn)dvt[50])(dev, 22 /*CULLMODE*/, 3) == 0 &&
                ((get_rs_fn)dvt[51])(dev, 22, &rs_val) == 0 && rs_val == 3,
            "D3D8 SetRenderState/GetRenderState round-trips");

      typedef int(TRT_GUEST_ABI * set_cs_fn)(void*, const void*);
      typedef int(TRT_GUEST_ABI * get_cs_fn)(void*, void*);
      u32 cs_in[2] = {0xAAu, 0x55u}, cs_out[2] = {};
      CHECK(((set_cs_fn)dvt[58])(dev, cs_in) == 0 &&
                ((get_cs_fn)dvt[59])(dev, cs_out) == 0 &&
                cs_out[0] == 0xAAu && cs_out[1] == 0x55u,
            "D3D8 SetClipStatus/GetClipStatus round-trips");

      typedef int(TRT_GUEST_ABI * set_tss_fn)(void*, u32, u32, u32);
      typedef int(TRT_GUEST_ABI * get_tss_fn)(void*, u32, u32, u32*);
      u32 tss_val = 0;
      CHECK(((set_tss_fn)dvt[63])(dev, 0, 1, 4) == 0 &&
                ((get_tss_fn)dvt[62])(dev, 0, 1, &tss_val) == 0 && tss_val == 4,
            "D3D8 SetTextureStageState/GetTextureStageState round-trips");

      typedef int(TRT_GUEST_ABI * val_fn)(void*, u32*);
      u32 passes = 0;
      CHECK(((val_fn)dvt[64])(dev, &passes) == 0 && passes == 1u,
            "D3D8 ValidateDevice writes *pNumPasses = 1");

      typedef int(TRT_GUEST_ABI * set_pal_fn)(void*, u32);
      typedef int(TRT_GUEST_ABI * get_pal_fn)(void*, u32*);
      u32 pal = 0;
      CHECK(((set_pal_fn)dvt[68])(dev, 9) == 0 &&
                ((get_pal_fn)dvt[69])(dev, &pal) == 0 && pal == 9u,
            "D3D8 SetCurrentTexturePalette/GetCurrentTexturePalette round-trips");
    }
  }

  // ---- Wave 2 lane A: hardened D3D8 surfaces -------------------------------
  {
    typedef void*(TRT_GUEST_ABI * d3d8_create_fn)(u32);
    auto create8 = (d3d8_create_fn)trt_resolve_module(nullptr, "d3d8.dll",
                                                      "Direct3DCreate8", 0);
    void* d3d = create8 ? create8(220) : nullptr;
    void* dev = nullptr;
    void** vt = d3d ? *(void***)d3d : nullptr;
    if (d3d) {
      typedef int(TRT_GUEST_ABI * create_dev_fn)(void*, u32, u32, void*, u32,
                                                 void*, void**);
      u32 pp[14] = {};
      pp[0] = 1280; pp[1] = 720; pp[2] = 21; pp[3] = 1;
      ((create_dev_fn)vt[15])(d3d, 0, 1, nullptr, 0x40, pp, &dev);
    }
    CHECK(dev != nullptr, "D3D8 harden: device created");
    if (d3d && dev) {
      void** d = *(void***)dev;
      const int E_INVALID = (int)0x8876086C;

      // adapter modes (IDirect3D8 slots 6/7/8)
      typedef u32(TRT_GUEST_ABI * mode_count_fn)(void*, u32);
      typedef int(TRT_GUEST_ABI * enum_mode_fn)(void*, u32, u32, void*);
      const u32 mc = ((mode_count_fn)vt[6])(d3d, 0);
      u32 m0[4] = {}, mlast[4] = {}, mbad[4] = {};
      const int r0 = ((enum_mode_fn)vt[7])(d3d, 0, 0, m0);
      const int rl = ((enum_mode_fn)vt[7])(d3d, 0, mc - 1, mlast);
      const int rb = ((enum_mode_fn)vt[7])(d3d, 0, mc, mbad);
      u32 disp[4] = {};
      typedef int(TRT_GUEST_ABI * disp_mode_fn)(void*, u32, void*);
      ((disp_mode_fn)vt[8])(d3d, 0, disp);
      CHECK(mc > 1 && r0 == 0 && rl == 0 && rb == E_INVALID &&
                m0[0] == 1920 && m0[1] == 1080 && disp[0] == 1920 &&
                mlast[0] != 0 && mlast[2] == 60,
            "D3D8 adapter mode enumeration lists desktop + classic modes");
      typedef int(TRT_GUEST_ABI * chk_fmt_fn)(void*, u32, u32, u32, u32, u32,
                                              u32);
      CHECK(((chk_fmt_fn)vt[10])(d3d, 0, 1, 21, 0, 3, 21) == 0 &&
                ((chk_fmt_fn)vt[10])(d3d, 0, 1, 21, 0, 3, 0x1234) ==
                    (int)0x8876086A,
            "D3D8 CheckDeviceFormat accepts known formats, rejects unknown");
      typedef int(TRT_GUEST_ABI * chk_ms_fn)(void*, u32, u32, u32, int, u32);
      CHECK(((chk_ms_fn)vt[11])(d3d, 0, 1, 21, 1, 0) == 0 &&
                ((chk_ms_fn)vt[11])(d3d, 0, 1, 21, 1, 4) == (int)0x8876086A,
            "D3D8 CheckDeviceMultiSampleType: NONE ok, 4x unavailable");

      // creation parameters (slot 9), raster status (17)
      typedef int(TRT_GUEST_ABI * get_cp_fn)(void*, void*);
      u8 cp[24] = {};
      u32 beh = 0;
      memcpy(&beh, cp, 0);
      CHECK(((get_cp_fn)d[9])(dev, cp) == 0 && (memcpy(&beh, cp + 16, 4), beh) == 0x40u,
            "D3D8 GetCreationParameters returns BehaviorFlags");
      typedef int(TRT_GUEST_ABI * get_raster_fn)(void*, void*);
      u32 rast[2] = {9, 9};
      CHECK(((get_raster_fn)d[17])(dev, rast) == 0 && rast[0] == 0,
            "D3D8 GetRasterStatus fills D3DRASTER_STATUS");

      // texture: level count 0 => full chain, GetLevelDesc, GetSurfaceLevel
      typedef int(TRT_GUEST_ABI * create_tex_fn)(void*, u32, u32, u32, u32, u32,
                                                 u32, void**);
      void* tex = nullptr;
      ((create_tex_fn)d[20])(dev, 64, 32, 0, 0, 21, 1, &tex);
      CHECK(tex != nullptr, "D3D8 CreateTexture(levels=0) ok");
      if (tex) {
        void** t = *(void***)tex;
        typedef u32(TRT_GUEST_ABI * lvl_count_fn)(void*);
        CHECK(((lvl_count_fn)t[13])(tex) == 7u,
              "D3D8 texture levels=0 builds the full 7-level mip chain");
        typedef int(TRT_GUEST_ABI * lvl_desc_fn)(void*, u32, void*);
        u32 ld[8] = {};
        const int lrc = ((lvl_desc_fn)t[14])(tex, 2, ld);
        CHECK(lrc == 0 && ld[0] == 21 && ld[1] == 1 && ld[3] == 1 &&
                  ld[4] == 16u * 8u * 4u && ld[6] == 16 && ld[7] == 8,
              "D3D8 texture GetLevelDesc(2) = 16x8 X8R8G8B8 surface desc");
        CHECK(((lvl_desc_fn)t[14])(tex, 7, ld) == E_INVALID,
              "D3D8 texture GetLevelDesc rejects level >= count");
        typedef int(TRT_GUEST_ABI * get_surf_fn)(void*, u32, void**);
        void* surf = nullptr;
        const int src = ((get_surf_fn)t[15])(tex, 1, &surf);
        CHECK(src == 0 && surf, "D3D8 texture GetSurfaceLevel(1) returns a surface");
        if (surf) {
          void** sv = *(void***)surf;
          typedef int(TRT_GUEST_ABI * sdesc_fn)(void*, void*);
          u32 sd[8] = {};
          CHECK(((sdesc_fn)sv[12])(surf, sd) == 0 && sd[6] == 32 && sd[7] == 16 &&
                    sd[1] == 1,
                "D3D8 surface GetDesc (slot 12) reports 32x16 mip level");
          typedef int(TRT_GUEST_ABI * slock_fn)(void*, void*, const void*, u32);
          typedef int(TRT_GUEST_ABI * sunlock_fn)(void*);
          u8 lr[16] = {};
          int lk = ((slock_fn)sv[13])(surf, lr, nullptr, 0);
          u32 pitch = 0;
          void* bits = nullptr;
          memcpy(&pitch, lr, 4);
          memcpy(&bits, lr + 8, 8);
          CHECK(lk == 0 && pitch == 32u * 4u && bits,
                "D3D8 surface LockRect (slot 13) pitch = 128");
          if (bits) memset(bits, 0x5A, 16);
          CHECK(((sunlock_fn)sv[14])(surf) == 0, "D3D8 surface UnlockRect (slot 14)");
          // persistence through the parent texture's level 1
          typedef int(TRT_GUEST_ABI * tlock_fn)(void*, u32, void*, const void*, u32);
          typedef int(TRT_GUEST_ABI * tunlock_fn)(void*, u32);
          u8 lr2[16] = {};
          ((tlock_fn)t[16])(tex, 1, lr2, nullptr, 0);
          u8* b2 = nullptr;
          memcpy(&b2, lr2 + 8, 8);
          CHECK(b2 && b2[0] == 0x5A && b2[15] == 0x5A,
                "D3D8 surface writes persist into the texture mip level");
          ((tunlock_fn)t[17])(tex, 1);
          // container is the texture
          typedef int(TRT_GUEST_ABI * cont_fn)(void*, const void*, void**);
          void* cont = nullptr;
          CHECK(((cont_fn)sv[11])(surf, nullptr, &cont) == 0 && cont == tex,
                "D3D8 surface GetContainer returns the parent texture");
          typedef u32(TRT_GUEST_ABI * rel_fn)(void*);
          if (cont) ((rel_fn)(*(void***)cont)[2])(cont);
          typedef u32(TRT_GUEST_ABI * type_fn)(void*);
          CHECK(((type_fn)sv[10])(surf) == 1u, "D3D8 surface GetType = SURFACE");

          // private data round trip
          typedef int(TRT_GUEST_ABI * spd_fn)(void*, const void*, const void*,
                                              u32, u32);
          typedef int(TRT_GUEST_ABI * gpd_fn)(void*, const void*, void*, u32*);
          typedef int(TRT_GUEST_ABI * fpd_fn)(void*, const void*);
          u8 guid[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
          u32 pdata = 0xC0FFEE11u, got = 0, gsz = 4;
          const int sp = ((spd_fn)sv[4])(surf, guid, &pdata, 4, 0);
          const int gp = ((gpd_fn)sv[5])(surf, guid, &got, &gsz);
          u32 qsz = 0;
          const int gq = ((gpd_fn)sv[5])(surf, guid, nullptr, &qsz);
          const int fp = ((fpd_fn)sv[6])(surf, guid);
          const int fp2 = ((fpd_fn)sv[6])(surf, guid);
          CHECK(sp == 0 && gp == 0 && got == 0xC0FFEE11u && gsz == 4 &&
                    gq == 0 && qsz == 4 && fp == 0 && fp2 == (int)0x88760866,
                "D3D8 private data Set/Get/Free round-trips (NOTFOUND after free)");

          // priority
          typedef u32(TRT_GUEST_ABI * sprio_fn)(void*, u32);
          typedef u32(TRT_GUEST_ABI * gprio_fn)(void*);
          ((sprio_fn)t[7])(tex, 7);
          CHECK(((gprio_fn)t[8])(tex) == 7u, "D3D8 managed texture priority stored");
          // texture LOD: stored per texture, previous-value return, clamped
          // to the last mip level, default 0 (4-level + nonmanaged shapes in
          // the standalone block below)
          typedef u32(TRT_GUEST_ABI * slod_fn)(void*, u32);
          typedef u32(TRT_GUEST_ABI * glod_fn)(void*);
          CHECK(((glod_fn)t[12])(tex) == 0u,
                "D3D8 texture GetLOD defaults to 0");
          CHECK(((slod_fn)t[11])(tex, 3) == 0u,
                "D3D8 SetLOD returns the previous LOD (default 0)");
          CHECK(((glod_fn)t[12])(tex) == 3u, "D3D8 managed texture LOD stored");
          CHECK(((slod_fn)t[11])(tex, 99) == 3u,
                "D3D8 SetLOD returns the previous stored LOD (3)");
          CHECK(((glod_fn)t[12])(tex) == 6u,
                "D3D8 SetLOD clamps to the last mip level (6 of 7)");
          CHECK(((slod_fn)t[11])(tex, 1) == 6u,
                "D3D8 the stored value is the clamped one");
          CHECK(((glod_fn)t[12])(tex) == 1u,
                "D3D8 GetLOD reflects the latest SetLOD");

          // CopyRects between image surfaces
          typedef int(TRT_GUEST_ABI * img_fn)(void*, u32, u32, u32, void**);
          void *ia = nullptr, *ib2 = nullptr;
          ((img_fn)d[27])(dev, 8, 8, 21, &ia);
          ((img_fn)d[27])(dev, 8, 8, 21, &ib2);
          if (ia && ib2) {
            void** av = *(void***)ia;
            u8 lra[16] = {};
            ((slock_fn)av[13])(ia, lra, nullptr, 0);
            u8* pa = nullptr;
            memcpy(&pa, lra + 8, 8);
            for (int i = 0; i < 8 * 8; ++i) ((u32*)pa)[i] = 0xFF000000u | (u32)i;
            ((sunlock_fn)av[14])(ia);
            typedef int(TRT_GUEST_ABI * copy_fn)(void*, void*, const void*, u32,
                                                 void*, const void*);
            i32 rect[4] = {2, 2, 4, 4};
            i32 pt[2] = {5, 5};
            const int crc = ((copy_fn)d[28])(dev, ia, rect, 1, ib2, pt);
            void** bv = *(void***)ib2;
            u8 lrb[16] = {};
            ((slock_fn)bv[13])(ib2, lrb, nullptr, 0);
            u8* pb = nullptr;
            memcpy(&pb, lrb + 8, 8);
            const u32* pu = (const u32*)pb;
            CHECK(crc == 0 && pu[5 * 8 + 5] == (0xFF000000u | (2 * 8 + 2)) &&
                      pu[6 * 8 + 6] == (0xFF000000u | (3 * 8 + 3)) &&
                      pu[0] == 0,
                  "D3D8 CopyRects copies the requested sub-rect to the dest point");
            ((sunlock_fn)bv[14])(ib2);
            ((copy_fn)d[28])(dev, ia, nullptr, 0, ib2, nullptr);
            ((slock_fn)bv[13])(ib2, lrb, nullptr, 0);
            memcpy(&pb, lrb + 8, 8);
            CHECK(((const u32*)pb)[63] == (0xFF000000u | 63u),
                  "D3D8 CopyRects with 0 rects copies the whole surface");
            ((sunlock_fn)bv[14])(ib2);

            // GetFrontBuffer copies the back buffer into dest
            typedef int(TRT_GUEST_ABI * gbb_fn)(void*, u32, u32, void**);
            void* bb = nullptr;
            const int bbr = ((gbb_fn)d[16])(dev, 0, 0, &bb);
            u32 bd[8] = {};
            if (bb) ((sdesc_fn)(*(void***)bb)[12])(bb, bd);
            CHECK(bbr == 0 && bb && bd[6] == 1280 && bd[7] == 720 && bd[0] == 21,
                  "D3D8 GetBackBuffer surface desc = 1280x720 X8R8G8B8");
            if (bb) ((rel_fn)(*(void***)bb)[2])(bb);
            CHECK(((gbb_fn)d[16])(dev, 1, 0, &bb) == E_INVALID,
                  "D3D8 GetBackBuffer rejects index > 0");
          }
          ((rel_fn)sv[2])(surf);
        }
        // UpdateTexture between same-size textures
        void *t2 = nullptr, *t3 = nullptr;
        ((create_tex_fn)d[20])(dev, 16, 16, 1, 0, 21, 1, &t2);
        ((create_tex_fn)d[20])(dev, 16, 16, 1, 0, 21, 1, &t3);
        if (t2 && t3) {
          typedef int(TRT_GUEST_ABI * tlock_fn)(void*, u32, void*, const void*, u32);
          typedef int(TRT_GUEST_ABI * tunlock_fn)(void*, u32);
          u8 l[16] = {};
          ((tlock_fn)(*(void***)t2)[16])(t2, 0, l, nullptr, 0);
          u8* pb = nullptr;
          memcpy(&pb, l + 8, 8);
          memset(pb, 0x3C, 16 * 16 * 4);
          ((tunlock_fn)(*(void***)t2)[17])(t2, 0);
          typedef int(TRT_GUEST_ABI * upd_fn)(void*, void*, void*);
          const int ur = ((upd_fn)d[29])(dev, t2, t3);
          ((tlock_fn)(*(void***)t3)[16])(t3, 0, l, nullptr, 0);
          memcpy(&pb, l + 8, 8);
          CHECK(ur == 0 && pb[0] == 0x3C && pb[1023] == 0x3C,
                "D3D8 UpdateTexture copies source texels to the destination");
          ((tunlock_fn)(*(void***)t3)[17])(t3, 0);
        }
      }

      // texture LOD across shapes: a 4-level 16x16 texture clamps to 3 and
      // keeps previous-value returns; on a nonmanaged texture SetLOD is
      // ignored and returns 0 (D3D8 spec, matches the d3d9 reference block)
      {
        typedef u32(TRT_GUEST_ABI * slod_fn)(void*, u32);
        typedef u32(TRT_GUEST_ABI * glod_fn)(void*);
        typedef u32(TRT_GUEST_ABI * lvln_fn)(void*);
        typedef u32(TRT_GUEST_ABI * trel_fn)(void*);
        void* tl = nullptr;
        ((create_tex_fn)d[20])(dev, 16, 16, 4, 0, 21, 1, &tl);
        CHECK(tl != nullptr, "D3D8 4-level 16x16 texture created");
        if (tl) {
          void** tv = *(void***)tl;
          CHECK(((lvln_fn)tv[13])(tl) == 4u,
                "D3D8 explicit level count preserved (4)");
          CHECK(((glod_fn)tv[12])(tl) == 0u,
                "D3D8 4-level texture GetLOD defaults to 0");
          CHECK(((slod_fn)tv[11])(tl, 99) == 0u,
                "D3D8 SetLOD(99) returns the previous LOD (default 0)");
          CHECK(((glod_fn)tv[12])(tl) == 3u,
                "D3D8 SetLOD(99) clamps to 3 on a 4-level texture");
          CHECK(((slod_fn)tv[11])(tl, 2) == 3u,
                "D3D8 SetLOD returns the previous stored LOD (3)");
          CHECK(((glod_fn)tv[12])(tl) == 2u,
                "D3D8 GetLOD reflects the latest SetLOD (2)");
          ((trel_fn)(*(void***)tl)[2])(tl);
        }
        void* tn = nullptr;
        ((create_tex_fn)d[20])(dev, 16, 16, 4, 0, 21, 0, &tn);
        CHECK(tn != nullptr, "D3D8 default-pool texture created");
        if (tn) {
          void** nv = *(void***)tn;
          CHECK(((slod_fn)nv[11])(tn, 1) == 0u &&
                    ((slod_fn)nv[11])(tn, 2) == 0u &&
                    ((glod_fn)nv[12])(tn) == 0u,
                "D3D8 SetLOD is a no-op returning 0 on nonmanaged textures");
          ((trel_fn)(*(void***)tn)[2])(tn);
        }
      }

      // buffers: GetDesc reports size/usage/pool/fvf; locks persist per buffer
      typedef int(TRT_GUEST_ABI * cvb_fn)(void*, u32, u32, u32, u32, void**);
      void *vb1 = nullptr, *vb2 = nullptr;
      ((cvb_fn)d[23])(dev, 256, 8, 0x142, 1, &vb1);
      ((cvb_fn)d[24])(dev, 128, 0, 102, 2, &vb2);
      if (vb1 && vb2) {
        typedef int(TRT_GUEST_ABI * bdesc_fn)(void*, void*);
        u32 vd[6] = {}, id[5] = {};
        ((bdesc_fn)(*(void***)vb1)[13])(vb1, vd);
        ((bdesc_fn)(*(void***)vb2)[13])(vb2, id);
        CHECK(vd[0] == 100 && vd[1] == 6 && vd[2] == 8 && vd[3] == 1 &&
                  vd[4] == 256 && vd[5] == 0x142,
              "D3D8 vertex buffer GetDesc = size/usage/pool/FVF");
        CHECK(id[0] == 102 && id[1] == 7 && id[3] == 2 && id[4] == 128,
              "D3D8 index buffer GetDesc = INDEX32/size/pool");
        typedef int(TRT_GUEST_ABI * block_fn)(void*, u32, u32, void**, u32);
        typedef int(TRT_GUEST_ABI * bunlock_fn)(void*);
        void *p1 = nullptr, *p2 = nullptr;
        ((block_fn)(*(void***)vb1)[11])(vb1, 0, 0, &p1, 0);
        if (p1) memset(p1, 0x11, 256);
        ((bunlock_fn)(*(void***)vb1)[12])(vb1);
        ((block_fn)(*(void***)vb2)[11])(vb2, 0, 0, &p2, 0);
        if (p2) memset(p2, 0x22, 128);
        ((bunlock_fn)(*(void***)vb2)[12])(vb2);
        void* p1b = nullptr;
        ((block_fn)(*(void***)vb1)[11])(vb1, 4, 0, &p1b, 0);
        CHECK(p1 && p2 && p1 != p2 && p1b == (u8*)p1 + 4 &&
                  ((u8*)p1b)[0] == 0x11 && ((u8*)p2)[0] == 0x22,
              "D3D8 buffer locks are per-buffer, persistent, honor offset");
        ((bunlock_fn)(*(void***)vb1)[12])(vb1);

        // streams / indices getters
        typedef int(TRT_GUEST_ABI * sss_fn)(void*, u32, void*, u32);
        typedef int(TRT_GUEST_ABI * gss_fn)(void*, u32, void**, u32*);
        typedef int(TRT_GUEST_ABI * si_fn)(void*, void*, u32);
        typedef int(TRT_GUEST_ABI * gi_fn)(void*, void**, u32*);
        ((sss_fn)d[83])(dev, 0, vb1, 24);
        void* gvb = nullptr;
        u32 gstride = 0;
        CHECK(((gss_fn)d[84])(dev, 0, &gvb, &gstride) == 0 && gvb == vb1 &&
                  gstride == 24,
              "D3D8 GetStreamSource returns bound VB + stride");
        ((si_fn)d[85])(dev, vb2, 5);
        void* gib = nullptr;
        u32 gbase = 0;
        CHECK(((gi_fn)d[86])(dev, &gib, &gbase) == 0 && gib == vb2 && gbase == 5,
              "D3D8 GetIndices returns bound IB + BaseVertexIndex");

        // ProcessVertices: identity transforms map origin to viewport centre
        typedef int(TRT_GUEST_ABI * set_xf_fn)(void*, u32, const void*);
        typedef int(TRT_GUEST_ABI * set_vp_fn)(void*, const void*);
        typedef int(TRT_GUEST_ABI * set_vs_fn)(void*, u32);
        const float idm[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        ((set_xf_fn)d[37])(dev, 256, idm);
        ((set_xf_fn)d[37])(dev, 2, idm);
        ((set_xf_fn)d[37])(dev, 3, idm);
        u32 vpf[6] = {0, 0, 100, 50, 0, 0x3F800000u};
        ((set_vp_fn)d[40])(dev, vpf);
        ((set_vs_fn)d[76])(dev, 0x142);  // XYZ | DIFFUSE | TEX1
        ((sss_fn)d[83])(dev, 0, vb1, 24);
        void* ps = nullptr;
        ((block_fn)(*(void***)vb1)[11])(vb1, 0, 0, &ps, 0);
        float vin[6] = {0, 0, 0, 0, 0, 0};
        memcpy(ps, vin, sizeof(vin));
        ((bunlock_fn)(*(void***)vb1)[12])(vb1);
        void* dstvb = nullptr;
        ((cvb_fn)d[23])(dev, 24 * 4, 0, 0x004, 1, &dstvb);
        typedef int(TRT_GUEST_ABI * pv_fn)(void*, u32, u32, u32, void*, u32);
        const int pvr = dstvb ? ((pv_fn)d[74])(dev, 0, 0, 1, dstvb, 0) : -1;
        float vout[4] = {};
        if (dstvb) {
          void* pd = nullptr;
          ((block_fn)(*(void***)dstvb)[11])(dstvb, 0, 0, &pd, 0);
          memcpy(vout, pd, sizeof(vout));
          ((bunlock_fn)(*(void***)dstvb)[12])(dstvb);
        }
        CHECK(pvr == 0 && vout[0] == 50.f && vout[1] == 25.f && vout[3] == 1.f,
              "D3D8 ProcessVertices transforms XYZ into viewport space");
      }

      // cube + volume textures
      typedef int(TRT_GUEST_ABI * cube_fn)(void*, u32, u32, u32, u32, u32, void**);
      void* cube = nullptr;
      CHECK(((cube_fn)d[22])(dev, 16, 2, 0, 21, 1, &cube) == 0 && cube,
            "D3D8 CreateCubeTexture (slot 22)");
      if (cube) {
        void** c = *(void***)cube;
        typedef u32(TRT_GUEST_ABI * type_fn)(void*);
        typedef u32(TRT_GUEST_ABI * lc_fn)(void*);
        CHECK(((type_fn)c[10])(cube) == 5u && ((lc_fn)c[13])(cube) == 2u,
              "D3D8 cube texture type/level count");
        typedef int(TRT_GUEST_ABI * clock_fn)(void*, u32, u32, void*, const void*,
                                              u32);
        typedef int(TRT_GUEST_ABI * cunlock_fn)(void*, u32, u32);
        u8 l[16] = {};
        ((clock_fn)c[16])(cube, 3, 1, l, nullptr, 0);
        u32 pitch = 0;
        u8* bits = nullptr;
        memcpy(&pitch, l, 4);
        memcpy(&bits, l + 8, 8);
        if (bits) bits[0] = 0x77;
        ((cunlock_fn)c[17])(cube, 3, 1);
        typedef int(TRT_GUEST_ABI * cms_fn)(void*, u32, u32, void**);
        void* cs = nullptr;
        ((cms_fn)c[15])(cube, 3, 1, &cs);
        bool ok = pitch == 8u * 4u && cs;
        if (cs) {
          typedef int(TRT_GUEST_ABI * slock_fn)(void*, void*, const void*, u32);
          u8 l2[16] = {};
          ((slock_fn)(*(void***)cs)[13])(cs, l2, nullptr, 0);
          u8* b2 = nullptr;
          memcpy(&b2, l2 + 8, 8);
          ok = ok && b2 && b2[0] == 0x77 && b2 != bits ? true : (ok && b2 && b2[0] == 0x77);
          u32 sd[8] = {};
          typedef int(TRT_GUEST_ABI * sdesc_fn)(void*, void*);
          ((sdesc_fn)(*(void***)cs)[12])(cs, sd);
          ok = ok && sd[6] == 8 && sd[7] == 8;
        }
        CHECK(ok, "D3D8 cube LockRect(face 3, level 1) shares storage with GetCubeMapSurface");
        CHECK(((cms_fn)c[15])(cube, 6, 0, &cs) == E_INVALID,
              "D3D8 GetCubeMapSurface rejects face 6");
      }
      typedef int(TRT_GUEST_ABI * vol_fn)(void*, u32, u32, u32, u32, u32, u32,
                                          u32, void**);
      void* vol = nullptr;
      CHECK(((vol_fn)d[21])(dev, 8, 4, 2, 1, 0, 21, 1, &vol) == 0 && vol,
            "D3D8 CreateVolumeTexture (slot 21)");
      if (vol) {
        void** v = *(void***)vol;
        typedef u32(TRT_GUEST_ABI * type_fn)(void*);
        u32 ld[8] = {};
        typedef int(TRT_GUEST_ABI * ld_fn)(void*, u32, void*);
        ((ld_fn)v[14])(vol, 0, ld);
        CHECK(((type_fn)v[10])(vol) == 4u && ld[1] == 2 && ld[5] == 8 &&
                  ld[6] == 4 && ld[7] == 2 && ld[4] == 8u * 4u * 2u * 4u,
              "D3D8 volume texture GetLevelDesc = D3DVOLUME_DESC");
        typedef int(TRT_GUEST_ABI * gvl_fn)(void*, u32, void**);
        void* vl = nullptr;
        ((gvl_fn)v[15])(vol, 0, &vl);
        bool ok = vl != nullptr;
        if (vl) {
          void** vv = *(void***)vl;
          typedef int(TRT_GUEST_ABI * vlock_fn)(void*, void*, const void*, u32);
          u8 lb[16] = {};
          ((vlock_fn)vv[9])(vl, lb, nullptr, 0);
          u32 rp = 0, sp2 = 0;
          void* bits = nullptr;
          memcpy(&rp, lb, 4);
          memcpy(&sp2, lb + 4, 4);
          memcpy(&bits, lb + 8, 8);
          ok = ok && rp == 32 && sp2 == 128 && bits;
          typedef int(TRT_GUEST_ABI * vdesc_fn)(void*, void*);
          u32 vdd[8] = {};
          ((vdesc_fn)vv[8])(vl, vdd);
          ok = ok && vdd[7] == 2;
        }
        CHECK(ok, "D3D8 volume level LockBox pitches + GetDesc");
      }

      // render targets
      typedef int(TRT_GUEST_ABI * grt_fn)(void*, void**);
      typedef int(TRT_GUEST_ABI * srt_fn)(void*, void*, void*);
      void* rt = nullptr;
      typedef int(TRT_GUEST_ABI * crt_fn)(void*, u32, u32, u32, u32, int, void**);
      ((crt_fn)d[25])(dev, 64, 64, 21, 0, 1, &rt);
      void* got_rt = nullptr;
      ((grt_fn)d[32])(dev, &got_rt);
      const bool initial_bb = got_rt != nullptr;
      typedef u32(TRT_GUEST_ABI * rel_fn)(void*);
      if (got_rt) ((rel_fn)(*(void***)got_rt)[2])(got_rt);
      ((srt_fn)d[31])(dev, rt, nullptr);
      got_rt = nullptr;
      ((grt_fn)d[32])(dev, &got_rt);
      CHECK(initial_bb && rt && got_rt == rt,
            "D3D8 GetRenderTarget returns back buffer, then the SetRenderTarget surface");
      void* bbk = nullptr;
      typedef int(TRT_GUEST_ABI * gbb_fn)(void*, u32, u32, void**);
      ((gbb_fn)d[16])(dev, 0, 0, &bbk);
      ((srt_fn)d[31])(dev, bbk, nullptr);
      got_rt = nullptr;
      ((grt_fn)d[32])(dev, &got_rt);
      CHECK(got_rt == bbk, "D3D8 SetRenderTarget(backbuffer) restores the back buffer");
      typedef int(TRT_GUEST_ABI * gds_fn)(void*, void**);
      void* ds = nullptr;
      CHECK(((gds_fn)d[33])(dev, &ds) == (int)0x88760866 && ds == nullptr,
            "D3D8 GetDepthStencilSurface: NOTFOUND when no depth stencil");

      // MultiplyTransform
      typedef int(TRT_GUEST_ABI * set_xf_fn)(void*, u32, const void*);
      typedef int(TRT_GUEST_ABI * get_xf_fn)(void*, u32, void*);
      typedef int(TRT_GUEST_ABI * mul_xf_fn)(void*, u32, const void*);
      float sc[16] = {2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 2, 0, 0, 0, 0, 1};
      float tr[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 10, 20, 30, 1};
      ((set_xf_fn)d[37])(dev, 300, sc);
      const int mr = ((mul_xf_fn)d[39])(dev, 300, tr);
      float mo[16] = {};
      ((get_xf_fn)d[38])(dev, 300, mo);
      CHECK(mr == 0 && mo[0] == 2.f && mo[12] == 10.f && mo[13] == 20.f,
            "D3D8 MultiplyTransform concatenates scale then translation");

      // GetTexture
      typedef int(TRT_GUEST_ABI * stex_fn)(void*, u32, void*);
      typedef int(TRT_GUEST_ABI * gtex_fn)(void*, u32, void**);
      ((stex_fn)d[61])(dev, 2, tex);
      void* gt = nullptr;
      CHECK(((gtex_fn)d[60])(dev, 2, &gt) == 0 && gt == tex,
            "D3D8 GetTexture returns the bound texture");
      ((stex_fn)d[61])(dev, 2, nullptr);
      gt = tex;
      CHECK(((gtex_fn)d[60])(dev, 2, &gt) == 0 && gt == nullptr,
            "D3D8 GetTexture returns NULL after unbinding");

      // palette entries
      typedef int(TRT_GUEST_ABI * spal_fn)(void*, u32, const void*);
      typedef int(TRT_GUEST_ABI * gpal_fn)(void*, u32, void*);
      u8 pal_in[256 * 4], pal_out[256 * 4];
      for (int i = 0; i < 256 * 4; ++i) pal_in[i] = (u8)(i * 7);
      memset(pal_out, 0, sizeof(pal_out));
      CHECK(((spal_fn)d[66])(dev, 3, pal_in) == 0 &&
                ((gpal_fn)d[67])(dev, 3, pal_out) == 0 &&
                memcmp(pal_in, pal_out, sizeof(pal_in)) == 0,
            "D3D8 SetPaletteEntries/GetPaletteEntries round-trips 256 entries");

      // shaders: handles, selection, constants, declaration/function
      typedef int(TRT_GUEST_ABI * cvs_fn)(void*, const u32*, const u32*, u32*);
      typedef int(TRT_GUEST_ABI * cps_fn)(void*, const u32*, u32*);
      typedef int(TRT_GUEST_ABI * setvs_fn)(void*, u32);
      typedef int(TRT_GUEST_ABI * getvs_fn)(void*, u32*);
      typedef int(TRT_GUEST_ABI * delvs_fn)(void*, u32);
      const u32 decl[] = {0x20000000u, 0x40020000u, 0xFFFFFFFFu};
      const u32 vsc[] = {0xFFFE0101u, 0x00000001u, 0xC00F0000u, 0x90E40000u,
                         0xA0E40000u, 0x0000FFFFu};
      const u32 psc[] = {0xFFFF0101u, 0x00000001u, 0x800F0000u, 0x90E40000u,
                         0x0000FFFFu};
      u32 vs = 0, ps = 0;
      const int cvr = ((cvs_fn)d[75])(dev, decl, vsc, &vs);
      const int cpr = ((cps_fn)d[87])(dev, psc, &ps);
      CHECK(cvr == 0 && vs && (vs & 1u) && cpr == 0 && ps && !(ps & 1u),
            "D3D8 shader handles: VS has bit0 set, PS distinct");
      CHECK(((setvs_fn)d[76])(dev, vs) == 0, "D3D8 SetVertexShader(created VS)");
      u32 gvs = 0;
      CHECK(((getvs_fn)d[77])(dev, &gvs) == 0 && gvs == vs,
            "D3D8 GetVertexShader (slot 77) returns the created handle");
      CHECK(((setvs_fn)d[76])(dev, 0x2469u | 1u) == E_INVALID,
            "D3D8 SetVertexShader rejects an unknown shader handle");
      u32 gps = 0;
      ((setvs_fn)d[88])(dev, ps);
      CHECK(((getvs_fn)d[89])(dev, &gps) == 0 && gps == ps,
            "D3D8 GetPixelShader (slot 89) returns the created handle");

      typedef int(TRT_GUEST_ABI * sconst_fn)(void*, u32, const void*, u32);
      typedef int(TRT_GUEST_ABI * gconst_fn)(void*, u32, void*, u32);
      float cst[8] = {1, 2, 3, 4, 5, 6, 7, 8}, cgot[8] = {};
      CHECK(((sconst_fn)d[79])(dev, 10, cst, 2) == 0 &&
                ((gconst_fn)d[80])(dev, 10, cgot, 2) == 0 &&
                memcmp(cst, cgot, sizeof(cst)) == 0,
            "D3D8 VS constants Set/Get round-trip (slot 80)");
      CHECK(((sconst_fn)d[79])(dev, 255, cst, 2) == E_INVALID,
            "D3D8 SetVertexShaderConstant rejects out-of-range registers");
      float pc[4] = {9, 8, 7, 6}, pg[4] = {};
      CHECK(((sconst_fn)d[91])(dev, 1, pc, 1) == 0 &&
                ((gconst_fn)d[92])(dev, 1, pg, 1) == 0 && pg[3] == 6.f,
            "D3D8 PS constants Set/Get round-trip (slot 92)");
      typedef int(TRT_GUEST_ABI * gblob_fn)(void*, u32, void*, u32*);
      u32 dsz = 0, fsz = 0, psz = 0;
      ((gblob_fn)d[81])(dev, vs, nullptr, &dsz);
      ((gblob_fn)d[82])(dev, vs, nullptr, &fsz);
      ((gblob_fn)d[93])(dev, ps, nullptr, &psz);
      u32 dcopy[8] = {}, fcopy[8] = {};
      u32 dsz2 = sizeof(dcopy), fsz2 = sizeof(fcopy);
      ((gblob_fn)d[81])(dev, vs, dcopy, &dsz2);
      ((gblob_fn)d[82])(dev, vs, fcopy, &fsz2);
      CHECK(dsz == sizeof(decl) && fsz == sizeof(vsc) && psz == sizeof(psc) &&
                memcmp(dcopy, decl, sizeof(decl)) == 0 &&
                memcmp(fcopy, vsc, sizeof(vsc)) == 0,
            "D3D8 GetVertexShaderDeclaration/Function + GetPixelShaderFunction");
      CHECK(((delvs_fn)d[78])(dev, vs) == 0 && ((getvs_fn)d[77])(dev, &gvs) == 0 &&
                gvs == 0 && ((delvs_fn)d[78])(dev, vs) == E_INVALID,
            "D3D8 DeleteVertexShader (slot 78) frees the handle");
      CHECK(((delvs_fn)d[90])(dev, ps) == 0 && ((getvs_fn)d[89])(dev, &gps) == 0 &&
                gps == 0,
            "D3D8 DeletePixelShader (slot 90) frees the handle");

      // state blocks
      typedef int(TRT_GUEST_ABI * sb0_fn)(void*);
      typedef int(TRT_GUEST_ABI * sb1_fn)(void*, u32*);
      typedef int(TRT_GUEST_ABI * sbt_fn)(void*, u32);
      typedef int(TRT_GUEST_ABI * set_rs_fn)(void*, u32, u32);
      typedef int(TRT_GUEST_ABI * get_rs_fn)(void*, u32, u32*);
      ((set_rs_fn)d[50])(dev, 22, 3);
      u32 tok = 0;
      int b1 = ((sb0_fn)d[52])(dev);
      int b2 = ((sb0_fn)d[52])(dev);
      ((set_rs_fn)d[50])(dev, 22, 1);  // recorded only
      u32 mid = 0;
      ((get_rs_fn)d[51])(dev, 22, &mid);
      int e1 = ((sb1_fn)d[53])(dev, &tok);
      u32 after = 0;
      ((get_rs_fn)d[51])(dev, 22, &after);
      CHECK(b1 == 0 && b2 == E_INVALID && mid == 3 && e1 == 0 && tok != 0 &&
                after == 3,
            "D3D8 BeginStateBlock records without changing device state");
      ((set_rs_fn)d[50])(dev, 22, 2);
      int ap = ((sbt_fn)d[54])(dev, tok);
      u32 applied = 0;
      ((get_rs_fn)d[51])(dev, 22, &applied);
      CHECK(ap == 0 && applied == 1u, "D3D8 ApplyStateBlock replays recorded state");
      ((set_rs_fn)d[50])(dev, 22, 3);
      ((sbt_fn)d[55])(dev, tok);  // capture current (3) into the block
      ((set_rs_fn)d[50])(dev, 22, 1);
      ((sbt_fn)d[54])(dev, tok);
      u32 cap = 0;
      ((get_rs_fn)d[51])(dev, 22, &cap);
      CHECK(cap == 3u, "D3D8 CaptureStateBlock snapshots current values");
      CHECK(((sbt_fn)d[56])(dev, tok) == 0 && ((sbt_fn)d[54])(dev, tok) == E_INVALID,
            "D3D8 DeleteStateBlock invalidates the token");
      typedef int(TRT_GUEST_ABI * csb_fn)(void*, u32, u32*);
      u32 all_tok = 0;
      ((set_rs_fn)d[50])(dev, 19, 5);
      int cr = ((csb_fn)d[57])(dev, 1, &all_tok);
      ((set_rs_fn)d[50])(dev, 19, 2);
      ((sbt_fn)d[54])(dev, all_tok);
      u32 src = 0;
      ((get_rs_fn)d[51])(dev, 19, &src);
      CHECK(cr == 0 && all_tok && src == 5u,
            "D3D8 CreateStateBlock(ALL) captures and restores render state");
      CHECK(((csb_fn)d[57])(dev, 9, &all_tok) == E_INVALID,
            "D3D8 CreateStateBlock rejects invalid type");

      // additional swap chain
      typedef int(TRT_GUEST_ABI * casc_fn)(void*, void*, void**);
      void* swapc = nullptr;
      u32 spp[14] = {};
      spp[0] = 320; spp[1] = 240;
      const int scr = ((casc_fn)d[13])(dev, spp, &swapc);
      bool scok = scr == 0 && swapc;
      if (swapc) {
        void** sw = *(void***)swapc;
        typedef int(TRT_GUEST_ABI * swp_fn)(void*, const void*, const void*, void*,
                                            const void*);
        typedef int(TRT_GUEST_ABI * swb_fn)(void*, u32, u32, void**);
        void* sbb = nullptr;
        scok = scok && ((swp_fn)sw[3])(swapc, nullptr, nullptr, nullptr, nullptr) == 0 &&
               ((swb_fn)sw[4])(swapc, 0, 0, &sbb) == 0 && sbb;
      }
      CHECK(scok, "D3D8 CreateAdditionalSwapChain returns a working swap chain");

      // Reset: new back-buffer size, defaults restored
      typedef int(TRT_GUEST_ABI * reset_fn)(void*, void*);
      u32 rpp[14] = {};
      rpp[0] = 800; rpp[1] = 600; rpp[2] = 22;
      ((set_rs_fn)d[50])(dev, 22, 1);
      const int rr = ((reset_fn)d[14])(dev, rpp);
      void* rbb = nullptr;
      ((gbb_fn)d[16])(dev, 0, 0, &rbb);
      u32 rbd[8] = {};
      if (rbb) {
        typedef int(TRT_GUEST_ABI * sdesc_fn)(void*, void*);
        ((sdesc_fn)(*(void***)rbb)[12])(rbb, rbd);
      }
      u32 cull = 0;
      ((get_rs_fn)d[51])(dev, 22, &cull);
      u32 vpgot[6] = {};
      typedef int(TRT_GUEST_ABI * gvp_fn)(void*, void*);
      ((gvp_fn)d[41])(dev, vpgot);
      CHECK(rr == 0 && rbb && rbd[6] == 800 && rbd[7] == 600 && rbd[0] == 22 &&
                cull == 3u && vpgot[2] == 800 && vpgot[3] == 600,
            "D3D8 Reset resizes back buffer, restores defaults and viewport");
      CHECK(((reset_fn)d[14])(dev, nullptr) == E_INVALID,
            "D3D8 Reset rejects NULL present parameters");

      // scene nesting
      typedef int(TRT_GUEST_ABI * scene_fn)(void*);
      const int s1 = ((scene_fn)d[34])(dev);
      const int s2 = ((scene_fn)d[34])(dev);
      const int s3 = ((scene_fn)d[35])(dev);
      const int s4 = ((scene_fn)d[35])(dev);
      CHECK(s1 == 0 && s2 == E_INVALID && s3 == 0 && s4 == E_INVALID,
            "D3D8 BeginScene/EndScene reject mismatched nesting");

      // ---- Legacy D3D8 hardening: named failures, palettized pitch,
      // format-aware CPU Clear/GetFrontBuffer, and a 2x2 ARGB pattern copy ----
      {
        typedef int(TRT_GUEST_ABI * rsw_fn)(void*, void*);
        log_clear();
        CHECK(((rsw_fn)vt[3])(d3d, nullptr) == E_INVALID &&
                  log_has("d3d8: RegisterSoftwareDevice"),
              "Legacy8: RegisterSoftwareDevice answers INVALIDCALL + named log");

        typedef int(TRT_GUEST_ABI * chk_fmt_fn)(void*, u32, u32, u32, u32, u32, u32);
        log_clear();
        CHECK(((chk_fmt_fn)vt[10])(d3d, 0, 1, 21, 0, 3, 0x1234) == (int)0x8876086A &&
                  log_has("d3d8: CheckDeviceFormat(adapter_fmt=21 fmt=4660)"),
              "Legacy8: CheckDeviceFormat unknown format logs the refusal");
        typedef int(TRT_GUEST_ABI * chk_ms_fn)(void*, u32, u32, u32, int, u32);
        log_clear();
        CHECK(((chk_ms_fn)vt[11])(d3d, 0, 1, 21, 1, 4) == (int)0x8876086A &&
                  log_has("d3d8: CheckDeviceMultiSampleType"),
              "Legacy8: CheckDeviceMultiSampleType 4x logs the refusal");

        // texture/surface view helpers
        typedef int(TRT_GUEST_ABI * create_tex_fn)(void*, u32, u32, u32, u32, u32, u32, void**);
        typedef int(TRT_GUEST_ABI * get_surf_fn)(void*, u32, void**);
        typedef int(TRT_GUEST_ABI * slock_fn)(void*, void*, const void*, u32);
        typedef int(TRT_GUEST_ABI * sunlock_fn)(void*);
        typedef int(TRT_GUEST_ABI * img_fn)(void*, u32, u32, u32, void**);
        typedef int(TRT_GUEST_ABI * copy_fn)(void*, void*, const void*, u32, void*, const void*);
        typedef int(TRT_GUEST_ABI * lvl_desc_fn)(void*, u32, void*);
        typedef u32(TRT_GUEST_ABI * rel_fn)(void*);

        // 2x2 ARGB pattern: write into a 2x2 texture level, CopyRects to an
        // image surface, read it back: all four pixels keep alpha + BGRA order
        // and the backend copy_rect gets the real extent (not 0x0).
        void* pt = nullptr;
        ((create_tex_fn)d[20])(dev, 2, 2, 1, 0, 21, 1, &pt);
        CHECK(pt != nullptr, "Legacy8: 2x2 texture created");
        if (pt) {
          void** tv = *(void***)pt;
          void* srcsurf = nullptr;
          CHECK(((get_surf_fn)tv[15])(pt, 0, &srcsurf) == 0 && srcsurf,
                "Legacy8: GetSurfaceLevel(0) on 2x2 texture");
          if (srcsurf) {
            void** sv = *(void***)srcsurf;
            u8 lr[16] = {};
            const int lk = ((slock_fn)sv[13])(srcsurf, lr, nullptr, 0);
            u32 pitch = 0;
            u8* bits = nullptr;
            memcpy(&pitch, lr, 4);
            memcpy(&bits, lr + 8, 8);
            const u32 c00 = 0x11223344u, c10 = 0x55667788u;
            const u32 c01 = 0x99AABBCCu, c11 = 0xDDEEFF00u;
            if (lk == 0 && bits && pitch == 8) {
              memcpy(bits, &c00, 4);
              memcpy(bits + 4, &c10, 4);
              memcpy(bits + pitch, &c01, 4);
              memcpy(bits + pitch + 4, &c11, 4);
            }
            CHECK(lk == 0 && pitch == 8 && bits, "Legacy8: 2x2 surface LockRect pitch 8");
            ((sunlock_fn)sv[14])(srcsurf);

            void* img = nullptr;
            ((img_fn)d[27])(dev, 2, 2, 21, &img);
            if (img) {
              g_copy_rect_calls = 0;
              g_last_copy_w = g_last_copy_h = 0;
              CHECK(((copy_fn)d[28])(dev, srcsurf, nullptr, 0, img, nullptr) == 0,
                    "Legacy8: CopyRects 2x2 texture->image OK");
              CHECK(g_copy_rect_calls >= 1 && g_last_copy_w == 2 &&
                        g_last_copy_h == 2,
                    "Legacy8: CopyRects hands the backend the real 2x2 extent");
              void** iv = *(void***)img;
              u8 dlr[16] = {};
              ((slock_fn)iv[13])(img, dlr, nullptr, 0);
              u32 dpitch = 0;
              u8* dbits = nullptr;
              memcpy(&dpitch, dlr, 4);
              memcpy(&dbits, dlr + 8, 8);
              const u32 p00 = dbits ? *(const u32*)dbits : 0;
              const u32 p10 = dbits ? *(const u32*)(dbits + 4) : 0;
              const u32 p01 = dbits ? *(const u32*)(dbits + dpitch) : 0;
              const u32 p11 = dbits ? *(const u32*)(dbits + dpitch + 4) : 0;
              CHECK(p00 == c00 && p10 == c10 && p01 == c01 && p11 == c11,
                    "Legacy8: 2x2 CopyRects preserves all 4 ARGB pixels");
              CHECK(dbits && dbits[0] == 0x44 && dbits[1] == 0x33 &&
                        dbits[2] == 0x22 && dbits[3] == 0x11 &&
                        dbits[4] == 0x88 && dbits[7] == 0x55,
                    "Legacy8: A8R8G8B8 pixels are B,G,R,A in memory (no byte swap)");
              ((sunlock_fn)iv[14])(img);
              ((rel_fn)(*(void***)img)[2])(img);
            }
            // CopyRects format mismatch is a named refusal
            void* img21 = nullptr, *img22 = nullptr;
            ((img_fn)d[27])(dev, 2, 2, 21, &img21);
            ((img_fn)d[27])(dev, 2, 2, 22, &img22);
            if (img21 && img22) {
              log_clear();
              CHECK(((copy_fn)d[28])(dev, img21, nullptr, 0, img22, nullptr) == E_INVALID &&
                        log_has("CopyRects: format mismatch"),
                    "Legacy8: CopyRects format mismatch -> named INVALIDCALL");
            }
            if (img21) ((rel_fn)(*(void***)img21)[2])(img21);
            if (img22) ((rel_fn)(*(void***)img22)[2])(img22);
            ((rel_fn)sv[2])(srcsurf);
          }
          ((rel_fn)tv[2])(pt);
        }

        // Palettized P8 (D3DFMT_P8 = 41): 1 byte per texel; level size and
        // row pitch must be 1 bpp (the old path used 4 bpp and read 4x rows),
        // and index bytes must survive CopyRects unchanged.
        void* p8 = nullptr;
        ((create_tex_fn)d[20])(dev, 4, 2, 1, 0, 41, 1, &p8);
        CHECK(p8 != nullptr, "Legacy8: P8 palettized texture created");
        if (p8) {
          void** tv = *(void***)p8;
          u32 pd[8] = {};
          CHECK(((lvl_desc_fn)tv[14])(p8, 0, pd) == 0 && pd[0] == 41u &&
                    pd[4] == 8u && pd[6] == 4u && pd[7] == 2u,
                "Legacy8: P8 level desc is 4x2 with 8-byte level (1 bpp)");
          void* s8 = nullptr;
          ((get_surf_fn)tv[15])(p8, 0, &s8);
          if (s8) {
            void** sv = *(void***)s8;
            u8 lr[16] = {};
            ((slock_fn)sv[13])(s8, lr, nullptr, 0);
            u32 pitch = 0;
            u8* bits = nullptr;
            memcpy(&pitch, lr, 4);
            memcpy(&bits, lr + 8, 8);
            const u8 idx[8] = {0, 1, 2, 3, 4, 5, 6, 7};
            if (bits && pitch == 4) memcpy(bits, idx, 8);
            CHECK(pitch == 4u && bits, "Legacy8: P8 LockRect pitch = 4 (1 bpp)");
            ((sunlock_fn)sv[14])(s8);
            void* i8 = nullptr;
            ((img_fn)d[27])(dev, 4, 2, 41, &i8);
            if (i8) {
              CHECK(((copy_fn)d[28])(dev, s8, nullptr, 0, i8, nullptr) == 0,
                    "Legacy8: P8 CopyRects OK");
              void** iv = *(void***)i8;
              u8 dlr[16] = {};
              ((slock_fn)iv[13])(i8, dlr, nullptr, 0);
              u32 dpitch = 0;
              u8* dbits = nullptr;
              memcpy(&dpitch, dlr, 4);
              memcpy(&dbits, dlr + 8, 8);
              CHECK(dbits && dpitch == 4u && memcmp(dbits, idx, 8) == 0,
                    "Legacy8: P8 palette index bytes survive CopyRects (pitch 4)");
              ((sunlock_fn)iv[14])(i8);
              ((rel_fn)(*(void***)i8)[2])(i8);
            }
            ((rel_fn)sv[2])(s8);
          }
          ((rel_fn)tv[2])(p8);
        }

        // Clear mirrors into the target CPU store; GetFrontBuffer reads it
        // back with format conversion (A8 vertex alpha, R5G6B5 packing).
        typedef int(TRT_GUEST_ABI * clear_fn)(void*, u32, const void*, u32, u32, float, u32);
        typedef int(TRT_GUEST_ABI * gfb_fn)(void*, void*);
        typedef int(TRT_GUEST_ABI * reset_fn)(void*, void*);
        void* fbi = nullptr;
        ((img_fn)d[27])(dev, 800, 600, 21, &fbi);
        if (fbi) {
          ((clear_fn)d[36])(dev, 0, nullptr, 1u, 0xFF112233u, 1.0f, 0);
          log_clear();
          CHECK(((gfb_fn)d[30])(dev, fbi) == 0 &&
                    log_has("d3d8: GetFrontBuffer -> D3D_OK"),
                "Legacy8: Clear+GetFrontBuffer OK with named log");
          void** iv = *(void***)fbi;
          u8 dlr[16] = {};
          ((slock_fn)iv[13])(fbi, dlr, nullptr, 0);
          u32 dpitch = 0;
          u8* dbits = nullptr;
          memcpy(&dpitch, dlr, 4);
          memcpy(&dbits, dlr + 8, 8);
          const u32 p0 = dbits ? *(const u32*)dbits : 0;
          const u32 p1 = dbits ? *(const u32*)(dbits + 599 * dpitch + 799 * 4) : 0;
          CHECK(p0 == 0xFF112233u && p1 == 0xFF112233u &&
                    dbits && dbits[0] == 0x33 && dbits[3] == 0xFF,
                "Legacy8: GetFrontBuffer reflects the Clear colour (BGRA bytes)");
          ((sunlock_fn)iv[14])(fbi);
          ((rel_fn)(*(void***)fbi)[2])(fbi);
        }
        // 16-bit R5G6B5 backbuffer: Clear packs the colour into 16 bits and
        // GetFrontBuffer to a smaller 16-bit image surface keeps the packed
        // value (0xFF/0x80/0x40 -> R5G6B5 0xFC08) without overrunning rows.
        u32 rpp16[14] = {};
        rpp16[0] = 16; rpp16[1] = 16; rpp16[2] = 23;
        ((reset_fn)d[14])(dev, rpp16);
        ((clear_fn)d[36])(dev, 0, nullptr, 1u, 0x80FF8040u, 1.0f, 0);
        void* fb16 = nullptr;
        ((img_fn)d[27])(dev, 4, 4, 23, &fb16);
        if (fb16) {
          CHECK(((gfb_fn)d[30])(dev, fb16) == 0,
                "Legacy8: GetFrontBuffer 16-bit backbuffer -> smaller R5G6B5 dest");
          void** iv = *(void***)fb16;
          u8 dlr[16] = {};
          ((slock_fn)iv[13])(fb16, dlr, nullptr, 0);
          u32 dpitch = 0;
          u8* dbits = nullptr;
          memcpy(&dpitch, dlr, 4);
          memcpy(&dbits, dlr + 8, 8);
          const u16 px = dbits ? *(const u16*)dbits : 0;
          CHECK(px == 0xFC08u && dpitch == 8u,
                "Legacy8: 16-bit Clear/GetFrontBuffer packs R5G6B5 0xFC08 (pitch 8)");
          ((sunlock_fn)iv[14])(fb16);
          ((rel_fn)(*(void***)fb16)[2])(fb16);
        }
      }
    }
  }

  free(file);
  if (failures) {
    printf("RESULT: %d FAIL\n", failures);
    return 1;
  }
  printf("RESULT: ALL PASS\n");
  return 0;
}
