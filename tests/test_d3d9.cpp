// tiramisu/tests/test_d3d9.cpp
// The D3D9 bridge: a guest goes through the full D3D9 lifecycle (device,
// texture, vertex/index buffers, locks, state, transform, draw, present)
// and the host hooks observe every GPU action.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_d3d9.h"
#include "../src/trt/bridge_d3d9_meta.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_d3d9(void);
u32 trt_d3d9_last_draw(void);
size_t trt_d3d9_generate_ffp_vs(u32 fvf, char* out, size_t cap);
size_t trt_d3d9_generate_ffp_ps(u32 tex_stage_mask, char* out, size_t cap);
size_t trt_d3d9_generate_ffp_vs_lit(u32 fvf, char* out, size_t cap);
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
int g_cleared = 0, g_presented = 0, g_released = 0;
u32 g_rs_count = 0, g_last_rs_state = 0, g_last_rs_value = 0;
u32 g_last_fvf = 0, g_last_stage = 0, g_last_tex_h = 0;
u32 g_draw_count = 0, g_last_draw_prim = 0, g_last_draw_count = 0;
float g_vp_w = 0, g_vp_h = 0;

d3d9_handle hk_create_tex(u32 w, u32 h, u32 levels, u32 usage, u32 fmt, void* user) {
  (void)w; (void)h; (void)levels; (void)usage; (void)fmt; (void)user;
  ++g_tex_created;
  return (d3d9_handle)(0x1000 + g_tex_created);
}
d3d9_handle hk_create_buf(u32 bytes, u32 is_index, void* user) {
  (void)bytes; (void)user;
  ++g_buf_created;
  (void)is_index;
  return (d3d9_handle)(0x2000 + g_buf_created);
}
void* hk_lock(d3d9_handle h, u32 level, u32 off, u32 bytes, void* user) {
  (void)h; (void)level; (void)off; (void)bytes; (void)user;
  return nullptr;  // defer to the bridge's scratch buffer
}
void hk_unlock(d3d9_handle h, void* user) { (void)h; (void)user; }
void hk_release(d3d9_handle h, void* user) { (void)h; (void)user; ++g_released; }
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
  (void)user;
  g_last_stage = stage;
  g_last_tex_h = (u32)h;
}
void hk_set_transform(u32 kind, const float* m, void* user) {
  (void)kind; (void)m; (void)user;
}
void hk_set_fvf(u32 fvf, void* user) { (void)fvf; (void)user; g_last_fvf = fvf; }
void hk_set_rs(u32 state, u32 value, void* user) {
  (void)user;
  ++g_rs_count;
  g_last_rs_state = state;
  g_last_rs_value = value;
}
void hk_set_sampler(u32 stage, u32 state, u32 value, void* user) {
  (void)stage; (void)state; (void)value; (void)user;
}
void hk_draw(u32 prim, d3d9_handle vb, d3d9_handle ib, u32 base_index,
             u32 min_index, u32 num_vertices, u32 start_index, u32 prim_count,
             void* user) {
  (void)vb; (void)ib; (void)base_index; (void)min_index; (void)num_vertices;
  (void)start_index; (void)user;
  ++g_draw_count;
  g_last_draw_prim = prim;
  g_last_draw_count = prim_count;
}

// ---- Wave 2B extension hooks (shaders, decls, render targets, scissor) ----
int g_shader_created = 0, g_shader_set = 0, g_shader_const_f = 0;
int g_decl_created = 0, g_decl_set = 0;
int g_rt_set = 0, g_scissor_set = 0;
u32 g_last_rt_handle = 0;

u32 hk_create_shader(u32 is_ps, u32 maj, u32 min, const char* hlsl,
                     u32 hlsl_len, const void* parsed, void* user) {
  (void)maj; (void)min; (void)user;
  // the bridge only calls this when MojoShader parsed cleanly and produced
  // HLSL; a null/empty output here would mean a broken shader reached us
  if (!hlsl || !hlsl_len || !parsed) return 0;
  ++g_shader_created;
  return (u32)(0x3000 + g_shader_created + (is_ps ? 0x100 : 0));
}
void hk_set_shader(u32 is_ps, u32 handle, void* user) {
  (void)is_ps; (void)handle; (void)user;
  ++g_shader_set;
}
void hk_set_shader_const_f(u32 is_ps, u32 start_reg, const float* data,
                           u32 vec4_count, void* user) {
  (void)is_ps; (void)start_reg; (void)data; (void)vec4_count; (void)user;
  ++g_shader_const_f;
}
u32 hk_create_decl(const void* elems, u32 count, void* user) {
  (void)elems; (void)user;
  if (!count) return 0;
  ++g_decl_created;
  return (u32)(0x4000 + g_decl_created);
}
void hk_set_decl(u32 handle, void* user) {
  (void)handle; (void)user;
  ++g_decl_set;
}
void hk_set_render_target(u32 slot, u32 handle, void* user) {
  (void)user;
  ++g_rt_set;
  if (slot == 0) g_last_rt_handle = handle;
}
void hk_set_scissor(int enabled, int left, int top, int right, int bottom,
                    void* user) {
  (void)enabled; (void)left; (void)top; (void)right; (void)bottom; (void)user;
  ++g_scissor_set;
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
    printf("usage: test_d3d9 <guest.exe>\n");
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
  trt_bridge_register_d3d9();

  // the host's D3D11 backend binds its hooks here (same pattern as audio)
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
  hk.create_shader = &hk_create_shader;
  hk.set_shader = &hk_set_shader;
  hk.set_shader_const_f = &hk_set_shader_const_f;
  hk.create_decl = &hk_create_decl;
  hk.set_decl = &hk_set_decl;
  hk.set_render_target = &hk_set_render_target;
  hk.set_scissor = &hk_set_scissor;
  trt_d3d9_set_hooks(&hk);

  printf("tiramisu D3D9 bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3d9 bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x7fff)\n", (unsigned long long)ret);

  CHECK(ret & 0x001u, "Direct3DCreate9 -> device");
  CHECK(ret & 0x002u, "GetAdapterCount >= 1");
  CHECK(ret & 0x004u, "CreateDevice succeeded");
  CHECK(ret & 0x008u, "texture LockRect/UnlockRect OK");
  CHECK(ret & 0x010u, "vertex buffer Lock/Unlock OK");
  CHECK(ret & 0x020u, "render state + transform accepted");
  CHECK(ret & 0x040u, "DrawPrimitiveUP + Present OK");
  CHECK(ret & 0x080u, "BeginScene/EndScene/Clear OK");
  CHECK(ret & 0x100u, "index buffer + indexed draw OK");
  CHECK(ret & 0x200u, "GetDeviceCaps sane");
  CHECK(ret & 0x400u, "D3D9Ex: CreateDeviceEx + ResetEx + PresentEx + "
                      "CheckDeviceState + GetDisplayModeEx OK");
  CHECK(ret & 0x800u, "render target: create + set/get + backbuffer restore");
  CHECK(ret & 0x1000u, "shaders + vertex declaration (XNA SpriteBatch path)");
  CHECK(ret & 0x2000u, "sampler state + scissor rect round-trip");
  CHECK(ret & 0x4000u,
        "caps detail: MRT4/streams8/SM3.0/aniso16/honest zeros/no overrun");

  // host-side observation: the hooks actually fired
  CHECK(g_tex_created == 2, "hook: 2 textures created (tex + render target)");
  CHECK(g_buf_created == 2, "hook: 2 buffers created (vb + ib)");
  CHECK(g_cleared >= 1, "hook: Clear reached the host");
  CHECK(g_presented == 2, "hook: Present + PresentEx reached the host");
  CHECK(g_rs_count >= 3, "hook: render states marshalled");
  CHECK(g_last_fvf == 0x42, "hook: FVF (XYZ|DIFFUSE) = 0x42");
  CHECK(g_draw_count >= 2, "hook: both draws reached the host");
  CHECK(g_last_draw_prim == 4 /*TRIANGLELIST*/, "hook: prim type TRIANGLELIST");
  CHECK(g_vp_w == 1280.0f && g_vp_h == 720.0f,
        "hook: viewport = present params 1280x720");
  CHECK(g_shader_created == 2, "hook: 2 shaders created (vs + ps, parsed OK)");
  CHECK(g_shader_set == 2, "hook: both shaders bound");
  CHECK(g_shader_const_f == 2, "hook: vs + ps constants marshalled");
  CHECK(g_decl_created == 1, "hook: 1 vertex declaration created");
  CHECK(g_decl_set == 1, "hook: vertex declaration bound");
  CHECK(g_rt_set == 2, "hook: render target set + restored");
  CHECK(g_scissor_set >= 1, "hook: scissor rect reached the host");

  // FFP synthetic HLSL generator scaffold
  char ffpbuf[256] = {};
  size_t ffplen = trt_d3d9_generate_ffp_vs(0x42, ffpbuf, sizeof(ffpbuf));
  CHECK(ffplen > 0 && strstr(ffpbuf, "POSITION") != nullptr,
        "FFP synthetic VS generated with POSITION");
  char ffpps[256] = {};
  size_t ffppsl = trt_d3d9_generate_ffp_ps(1, ffpps, sizeof(ffpps));
  CHECK(ffppsl > 0 && strstr(ffpps, "SV_TARGET") != nullptr,
        "FFP synthetic PS generated with SV_TARGET");
  char ffplit[512] = {};
  size_t ffplitl = trt_d3d9_generate_ffp_vs_lit(0x42, ffplit, sizeof(ffplit));
  CHECK(ffplitl > 0 && strstr(ffplit, "lightDir") != nullptr,
        "FFP lit VS generated with lighting");

  // Wave 2B MojoShader cbuffer reflection & packing check (vs_2_0 using c2)
  {
    static const u32 k_vs_c2[] = {
        0xFFFE0200u,                         // vs_2_0
        0x0200001Fu, 0x80000000u, 0x900F0000u, // dcl_position v0
        0x03000002u, 0xC00F0000u, 0x90E40000u, 0xA0E40002u, // add oPos, v0, c2
        0x0000FFFFu                          // end
    };
    u32 b_len = 0;
    const void* pd = trt_d3d9_mojo_parse(k_vs_c2, sizeof(k_vs_c2), &b_len);
    CHECK(pd != nullptr && b_len == sizeof(k_vs_c2),
          "Wave2B: mojo_parse parses vs_2_0 with c2 uniform");
    d3d9_mojo_layout lay{};
    u32 smask = 0;
    const u32 cb_sz = trt_d3d9_mojo_cb_info(pd, &smask);
    CHECK(trt_d3d9_mojo_extract(pd, &lay) == 1 && lay.f4_count == 1 &&
              cb_sz == 16 && lay.entry_count == 1 &&
              lay.entries[0].reg_index == 2 && lay.entries[0].cb_slot == 0,
          "Wave2B: mojo_extract maps c2 -> b0 slot 0 (16B)");
    float cf[512 * 4] = {};
    cf[2 * 4 + 0] = 11.0f;
    cf[2 * 4 + 1] = 22.0f;
    cf[2 * 4 + 2] = 33.0f;
    cf[2 * 4 + 3] = 44.0f;
    float packed[4] = {};
    CHECK(trt_d3d9_mojo_pack_cb(pd, cf, nullptr, nullptr, packed, sizeof(packed)) == 1 &&
              packed[0] == 11.0f && packed[1] == 22.0f &&
              packed[2] == 33.0f && packed[3] == 44.0f,
          "Wave2B: mojo_pack_cb packs c2 into b0 buffer cleanly");
    trt_d3d9_mojo_free(pd);
  }

  // Celeste: the guest's ps_2_0 texture shader parses cleanly (same bytes
  // the guest feeds CreatePixelShader) — extract() returns 0 on any parse
  // error, so this is the parse verdict, not just a non-null pointer.
  {
    static const u32 k_ps_tex[] = {
        0xFFFF0200u, 0x0200001Fu, 0x90000000u, 0xA00F0800u,
        0x0200001Fu, 0x80000000u, 0xB0030000u, 0x03000042u, 0x800F0000u,
        0xB0E40000u, 0xA0E40800u, 0x02000001u, 0x800F0800u, 0x80E40000u,
        0x0000FFFFu};
    u32 b_len = 0;
    const void* pd = trt_d3d9_mojo_parse(k_ps_tex, sizeof(k_ps_tex), &b_len);
    CHECK(pd != nullptr && b_len == sizeof(k_ps_tex),
          "Celeste: mojo_parse parses ps_2_0 texld shader");
    d3d9_mojo_layout lay{};
    u32 smask = 0;
    const u32 cb_sz = trt_d3d9_mojo_cb_info(pd, &smask);
    CHECK(trt_d3d9_mojo_extract(pd, &lay) == 1 && lay.f4_count == 0 &&
              cb_sz == 0 && smask == 1u,
          "Celeste: mojo_extract: ps uses sampler s0, no float constants");
    trt_d3d9_mojo_free(pd);
  }

  // Stateful device getters/setters: Material, Light, LightEnable, ClipPlane,
  // ClipStatus, TSS, SamplerState, Palette, GammaRamp, ValidateDevice.
  {
    typedef void*(TRT_GUEST_ABI * d3d9_create_fn)(u32);
    auto create9 = (d3d9_create_fn)trt_resolve_module(nullptr, "d3d9.dll",
                                                      "Direct3DCreate9", 0);
    void* d3d = create9 ? create9(32) : nullptr;
    void* dev = nullptr;
    if (d3d) {
      void** vt = *(void***)d3d;
      typedef int(TRT_GUEST_ABI * create_dev_fn)(void*, u32, u32, void*, u32,
                                                 void*, void**);
      u32 pp[16] = {800, 600, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0};
      ((create_dev_fn)vt[16])(d3d, 0, 1, nullptr, 0x40, pp, &dev);
    }
    CHECK(dev != nullptr, "D3D9 stateful test: device created");
    if (dev) {
      void** dvt = *(void***)dev;
      // GammaRamp (slots 21/22): identity default, then round-trip
      typedef void(TRT_GUEST_ABI * set_gamma_fn)(void*, u32, u32, const void*);
      typedef void(TRT_GUEST_ABI * get_gamma_fn)(void*, u32, void*);
      u16 ramp_in[3 * 256] = {}, ramp_out[3 * 256] = {};
      ((get_gamma_fn)dvt[22])(dev, 0, ramp_out);
      CHECK(ramp_out[0] == 0 && ramp_out[255] == 65535 && ramp_out[512 + 128] == 128 * 257,
            "D3D9 GetGammaRamp returns identity ramp by default");
      ramp_in[10] = 0x1234;
      ramp_in[767] = 0xBEEF;
      ((set_gamma_fn)dvt[21])(dev, 0, 0, ramp_in);
      ((get_gamma_fn)dvt[22])(dev, 0, ramp_out);
      CHECK(ramp_out[10] == 0x1234 && ramp_out[767] == 0xBEEF,
            "D3D9 SetGammaRamp/GetGammaRamp round-trips");

      // Material (slots 49/50)
      typedef int(TRT_GUEST_ABI * set_mat_fn)(void*, const void*);
      typedef int(TRT_GUEST_ABI * get_mat_fn)(void*, void*);
      float mat_in[17] = {0.5f, 0.25f, 0.75f, 1.0f};
      mat_in[16] = 32.0f;
      float mat_out[17] = {};
      CHECK(((set_mat_fn)dvt[49])(dev, mat_in) == 0 &&
                ((get_mat_fn)dvt[50])(dev, mat_out) == 0 &&
                mat_out[0] == 0.5f && mat_out[16] == 32.0f,
            "D3D9 SetMaterial/GetMaterial round-trips");
      CHECK(((get_mat_fn)dvt[50])(dev, nullptr) != 0,
            "D3D9 GetMaterial rejects null pointer");

      // Light & LightEnable (slots 51/52/53/54)
      typedef int(TRT_GUEST_ABI * set_light_fn)(void*, u32, const void*);
      typedef int(TRT_GUEST_ABI * get_light_fn)(void*, u32, void*);
      typedef int(TRT_GUEST_ABI * set_le_fn)(void*, u32, int);
      typedef int(TRT_GUEST_ABI * get_le_fn)(void*, u32, int*);
      u32 light_in[26] = {};
      light_in[0] = 3;  // D3DLIGHT_DIRECTIONAL
      light_in[25] = 0x11223344u;
      u32 light_out[26] = {};
      int enabled = -1;
      CHECK(((set_light_fn)dvt[51])(dev, 2, light_in) == 0 &&
                ((get_light_fn)dvt[52])(dev, 2, light_out) == 0 &&
                light_out[0] == 3 && light_out[25] == 0x11223344u,
            "D3D9 SetLight/GetLight round-trips");
      CHECK(((set_le_fn)dvt[53])(dev, 2, 1) == 0 &&
                ((get_le_fn)dvt[54])(dev, 2, &enabled) == 0 && enabled == 1,
            "D3D9 LightEnable/GetLightEnable round-trips");

      // ClipPlane (slots 55/56) & ClipStatus (slots 62/63)
      typedef int(TRT_GUEST_ABI * set_cp_fn)(void*, u32, const float*);
      typedef int(TRT_GUEST_ABI * get_cp_fn)(void*, u32, float*);
      float cp_in[4] = {1.0f, 0.0f, -1.0f, 4.0f}, cp_out[4] = {};
      CHECK(((set_cp_fn)dvt[55])(dev, 1, cp_in) == 0 &&
                ((get_cp_fn)dvt[56])(dev, 1, cp_out) == 0 &&
                cp_out[0] == 1.0f && cp_out[3] == 4.0f,
            "D3D9 SetClipPlane/GetClipPlane round-trips");
      typedef int(TRT_GUEST_ABI * set_cs_fn)(void*, const void*);
      typedef int(TRT_GUEST_ABI * get_cs_fn)(void*, void*);
      u32 cs_in[2] = {0x0Fu, 0xF0u}, cs_out[2] = {};
      CHECK(((set_cs_fn)dvt[62])(dev, cs_in) == 0 &&
                ((get_cs_fn)dvt[63])(dev, cs_out) == 0 &&
                cs_out[0] == 0x0Fu && cs_out[1] == 0xF0u,
            "D3D9 SetClipStatus/GetClipStatus round-trips");

      // TextureStageState (66/67), SamplerState (68/69), ValidateDevice (70), Palette (73/74)
      typedef int(TRT_GUEST_ABI * set_st_fn)(void*, u32, u32, u32);
      typedef int(TRT_GUEST_ABI * get_st_fn)(void*, u32, u32, u32*);
      u32 val = 0;
      CHECK(((set_st_fn)dvt[67])(dev, 1, 4, 7) == 0 &&
                ((get_st_fn)dvt[66])(dev, 1, 4, &val) == 0 && val == 7,
            "D3D9 SetTextureStageState/GetTextureStageState round-trips");
      CHECK(((set_st_fn)dvt[69])(dev, 2, 5, 2) == 0 &&
                ((get_st_fn)dvt[68])(dev, 2, 5, &val) == 0 && val == 2,
            "D3D9 SetSamplerState/GetSamplerState round-trips");
      typedef int(TRT_GUEST_ABI * val_fn)(void*, u32*);
      u32 passes = 0;
      CHECK(((val_fn)dvt[70])(dev, &passes) == 0 && passes == 1u,
            "D3D9 ValidateDevice writes *pNumPasses = 1");
      typedef int(TRT_GUEST_ABI * set_pal_fn)(void*, u32);
      typedef int(TRT_GUEST_ABI * get_pal_fn)(void*, u32*);
      u32 pal = 0;
      CHECK(((set_pal_fn)dvt[73])(dev, 5) == 0 &&
                ((get_pal_fn)dvt[74])(dev, &pal) == 0 && pal == 5u,
            "D3D9 SetCurrentTexturePalette/GetCurrentTexturePalette round-trips");
    }
  }

  // ---- Wave 2 Lane B: queries, state blocks, adapter checks, copies, Ex ----
  {
    typedef void*(TRT_GUEST_ABI * d3d9_create_fn)(u32);
    auto create9 = (d3d9_create_fn)trt_resolve_module(nullptr, "d3d9.dll",
                                                      "Direct3DCreate9", 0);
    void* d3d = create9 ? create9(32) : nullptr;
    void* dev = nullptr;
    void** vt = d3d ? *(void***)d3d : nullptr;
    if (d3d) {
      typedef int(TRT_GUEST_ABI * create_dev_fn)(void*, u32, u32, void*, u32,
                                                 void*, void**);
      u32 pp[16] = {640, 480, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0};
      ((create_dev_fn)vt[16])(d3d, 0, 1, nullptr, 0x40, pp, &dev);
    }
    CHECK(d3d && dev, "LaneB: device for extended checks");
    const int NA = (int)0x8876086A, IC = (int)0x8876086C;
    if (d3d && dev) {
      // Adapter checks (IDirect3D9 slots 6,7,9,10,11,12,13)
      typedef u32(TRT_GUEST_ABI * modecount_fn)(void*, u32, u32);
      typedef int(TRT_GUEST_ABI * enummodes_fn)(void*, u32, u32, u32, void*);
      CHECK(((modecount_fn)vt[6])(d3d, 0, 22) == 1 &&
                ((modecount_fn)vt[6])(d3d, 0, 23) == 1,
            "LaneB: GetAdapterModeCount = 1 for X8R8G8B8/R5G6B5");
      CHECK(((modecount_fn)vt[6])(d3d, 0, 75) == 0 &&
                ((modecount_fn)vt[6])(d3d, 0, 0x1234) == 0 &&
                ((modecount_fn)vt[6])(d3d, 3, 22) == 0,
            "LaneB: GetAdapterModeCount = 0 for depth/unknown formats or bad adapter");
      u32 mode[4] = {};
      CHECK(((enummodes_fn)vt[7])(d3d, 0, 22, 0, mode) == 0 && mode[0] == 1920 &&
                mode[1] == 1080 && mode[3] == 22,
            "LaneB: EnumAdapterModes returns the 1920x1080 mode");
      CHECK(((enummodes_fn)vt[7])(d3d, 0, 75, 0, mode) == IC,
            "LaneB: EnumAdapterModes rejects a depth format");
      CHECK(((enummodes_fn)vt[7])(d3d, 0, 22, 1, mode) == IC,
            "LaneB: EnumAdapterModes rejects mode index 1");

      typedef int(TRT_GUEST_ABI * chktype_fn)(void*, u32, u32, u32, u32, int);
      CHECK(((chktype_fn)vt[9])(d3d, 0, 1, 22, 22, 0) == 0,
            "LaneB: CheckDeviceType fullscreen X8->X8 OK");
      CHECK(((chktype_fn)vt[9])(d3d, 0, 1, 22, 21, 1) == 0,
            "LaneB: CheckDeviceType windowed X8->A8 OK");
      CHECK(((chktype_fn)vt[9])(d3d, 0, 1, 75, 22, 1) == NA,
            "LaneB: CheckDeviceType rejects D24S8 adapter format");
      CHECK(((chktype_fn)vt[9])(d3d, 0, 1, 22, 75, 0) == NA,
            "LaneB: CheckDeviceType rejects depth backbuffer");
      CHECK(((chktype_fn)vt[9])(d3d, 1, 1, 22, 22, 1) == IC,
            "LaneB: CheckDeviceType rejects adapter 1");

      typedef int(TRT_GUEST_ABI * chkfmt_fn)(void*, u32, u32, u32, u32, u32, u32);
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0, 3, 21) == 0,
            "LaneB: CheckDeviceFormat A8R8G8B8 texture OK");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0, 3, 0x31545844u) == 0,
            "LaneB: CheckDeviceFormat DXT1 texture OK");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0, 3, TRT_FOURCC_DXT2) == 0 &&
            ((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0, 3, TRT_FOURCC_DXT4) == 0 &&
            ((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0, 3, TRT_FOURCC_ATI1) == 0 &&
            ((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0, 3, TRT_FOURCC_ATI2) == 0,
            "CheckDeviceFormat DXT2/DXT4/ATI1/ATI2 textures OK");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0x00020000u, 3,
                                TRT_FOURCC_DXT4) == 0 &&
            ((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0x00020000u, 3,
                                TRT_FOURCC_ATI2) == NA,
            "QUERY_SRGBREAD: DXT4 yes, ATI2 (BC5, no sRGB view) no");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 1, 3, TRT_FOURCC_ATI2) == NA &&
            ((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 1, 3, TRT_FOURCC_DXT1) == NA,
            "compressed formats are not render targets");
      CHECK(trt_d3d9_row_pitch(64, TRT_FOURCC_ATI1) == 128 &&
            trt_d3d9_row_pitch(64, TRT_FOURCC_ATI2) == 256 &&
            trt_d3d9_row_pitch(64, TRT_FOURCC_DXT2) == 256 &&
            trt_d3d9_row_pitch(5, TRT_FOURCC_ATI1) == 16 &&
            trt_d3d9_row_pitch(5, TRT_FOURCC_DXT4) == 32,
            "row pitch is whole BC blocks for ATI/DXT2/DXT4");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 0, 3, 0x777) == NA,
            "LaneB: CheckDeviceFormat unknown format NOTAVAILABLE");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 2, 1, 21) == NA,
            "LaneB: CheckDeviceFormat DEPTHSTENCIL usage on colour format rejected");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 2, 1, 75) == 0,
            "LaneB: CheckDeviceFormat D24S8 depth surface OK");
      CHECK(((chkfmt_fn)vt[10])(d3d, 0, 1, 22, 1, 1, 75) == NA,
            "LaneB: CheckDeviceFormat RENDERTARGET usage on depth format rejected");

      typedef int(TRT_GUEST_ABI * chkms_fn)(void*, u32, u32, int, u32, u32, u32*);
      u32 q = 99;
      CHECK(((chkms_fn)vt[11])(d3d, 0, 1, 22, 1, 0, &q) == 0 && q == 1,
            "LaneB: CheckDeviceMultiSampleType NONE OK, 1 quality");
      q = 99;
      CHECK(((chkms_fn)vt[11])(d3d, 0, 1, 22, 1, 4, &q) == NA && q == 0,
            "LaneB: CheckDeviceMultiSampleType 4x NOTAVAILABLE, quality 0");

      typedef int(TRT_GUEST_ABI * chkds_fn)(void*, u32, u32, u32, u32, u32);
      CHECK(((chkds_fn)vt[12])(d3d, 0, 1, 22, 21, 75) == 0,
            "LaneB: CheckDepthStencilMatch A8 + D24S8 OK");
      CHECK(((chkds_fn)vt[12])(d3d, 0, 1, 22, 21, 21) == NA,
            "LaneB: CheckDepthStencilMatch colour depth-stencil rejected");
      typedef int(TRT_GUEST_ABI * chkconv_fn)(void*, u32, u32, u32, u32);
      CHECK(((chkconv_fn)vt[13])(d3d, 0, 1, 21, 22) == 0,
            "LaneB: CheckDeviceFormatConversion A8->X8 OK");
      CHECK(((chkconv_fn)vt[13])(d3d, 0, 1, 21, 75) == NA,
            "LaneB: CheckDeviceFormatConversion to depth rejected");

      void** dvt = *(void***)dev;
      typedef u32(TRT_GUEST_ABI * rel_fn)(void*);

      // GetCreationParameters (slot 9) / GetRasterStatus (slot 19)
      u32 cp[6] = {9, 9, 9, 9, 9, 9};
      typedef int(TRT_GUEST_ABI * getcp_fn)(void*, void*);
      CHECK(((getcp_fn)dvt[9])(dev, cp) == 0 && cp[0] == 0 && cp[1] == 1 &&
                cp[4] == 0x40,
            "LaneB: GetCreationParameters reports adapter/type/flags");
      CHECK(((getcp_fn)dvt[9])(dev, nullptr) == IC,
            "LaneB: GetCreationParameters rejects null");
      u32 rs[2] = {7, 7};
      typedef int(TRT_GUEST_ABI * getrst_fn)(void*, u32, void*);
      CHECK(((getrst_fn)dvt[19])(dev, 0, rs) == 0 && rs[0] == 0 && rs[1] == 0,
            "LaneB: GetRasterStatus fills D3DRASTER_STATUS");
      CHECK(((getrst_fn)dvt[19])(dev, 1, rs) == IC,
            "LaneB: GetRasterStatus rejects swapchain 1");

      // Queries (slot 118)
      typedef int(TRT_GUEST_ABI * cq_fn)(void*, u32, void**);
      CHECK(((cq_fn)dvt[118])(dev, 8, nullptr) == 0,
            "LaneB: CreateQuery(EVENT, NULL) reports supported");
      CHECK(((cq_fn)dvt[118])(dev, 4, nullptr) == NA,
            "LaneB: CreateQuery(VCACHE, NULL) reports NOTAVAILABLE");
      void* qe = (void*)0x1;
      CHECK(((cq_fn)dvt[118])(dev, 5, &qe) == NA && qe == nullptr,
            "LaneB: CreateQuery unsupported type fails and nulls out");
      qe = nullptr;
      CHECK(((cq_fn)dvt[118])(dev, 8, &qe) == 0 && qe,
            "LaneB: CreateQuery EVENT created");
      if (qe) {
        void** qvt = *(void***)qe;
        typedef u32(TRT_GUEST_ABI * q_u32_fn)(void*);
        typedef int(TRT_GUEST_ABI * q_issue_fn)(void*, u32);
        typedef int(TRT_GUEST_ABI * q_get_fn)(void*, void*, u32, u32);
        CHECK(((q_u32_fn)qvt[4])(qe) == 8, "LaneB: query GetType == EVENT");
        CHECK(((q_u32_fn)qvt[5])(qe) == 4, "LaneB: EVENT GetDataSize == 4");
        u32 v = 0;
        CHECK(((q_get_fn)qvt[7])(qe, &v, 4, 0) == 1,
              "LaneB: EVENT GetData before Issue returns S_FALSE");
        CHECK(((q_issue_fn)qvt[6])(qe, 2) == IC,
              "LaneB: EVENT Issue(BEGIN) is invalid");
        CHECK(((q_issue_fn)qvt[6])(qe, 1) == 0, "LaneB: EVENT Issue(END) OK");
        v = 0;
        CHECK(((q_get_fn)qvt[7])(qe, &v, 4, 1) == 0 && v == 1,
              "LaneB: EVENT GetData after END returns TRUE");
        CHECK(((q_get_fn)qvt[7])(qe, &v, 2, 1) == IC,
              "LaneB: EVENT GetData rejects undersized buffer");
        CHECK(((q_get_fn)qvt[7])(qe, nullptr, 0, 0) == 0,
              "LaneB: EVENT GetData(NULL) polls completion");
        void* qdev = nullptr;
        typedef int(TRT_GUEST_ABI * getdev_fn)(void*, void**);
        CHECK(((getdev_fn)qvt[3])(qe, &qdev) == 0 && (qdev == dev || (qdev && *(void***)qdev != *(void***)qe)),
              "LaneB: query GetDevice returns the device");
        if (qdev) ((rel_fn)(*(void***)qdev)[2])(qdev);
        CHECK(((rel_fn)qvt[2])(qe) == 0, "LaneB: query released to zero");
      }

      void* qo = nullptr;
      CHECK(((cq_fn)dvt[118])(dev, 9, &qo) == 0 && qo,
            "LaneB: CreateQuery OCCLUSION created");
      if (qo) {
        void** qvt = *(void***)qo;
        typedef int(TRT_GUEST_ABI * q_issue_fn)(void*, u32);
        typedef int(TRT_GUEST_ABI * q_get_fn)(void*, void*, u32, u32);
        typedef int(TRT_GUEST_ABI * drawup_fn)(void*, u32, u32, const void*, u32);
        float tri[3 * 4] = {};
        u32 n = 0;
        ((q_issue_fn)qvt[6])(qo, 2);
        ((q_issue_fn)qvt[6])(qo, 1);
        CHECK(((q_get_fn)qvt[7])(qo, &n, 4, 1) == 0 && n == 0,
              "LaneB: OCCLUSION with no draws reports 0 samples");
        ((q_issue_fn)qvt[6])(qo, 2);
        ((drawup_fn)dvt[83])(dev, 4, 2, tri, 16);
        ((q_issue_fn)qvt[6])(qo, 1);
        n = 0;
        CHECK(((q_get_fn)qvt[7])(qo, &n, 4, 1) == 0 && n > 0,
              "LaneB: OCCLUSION counts samples from draws between BEGIN/END");
        ((rel_fn)qvt[2])(qo);
      }

      void* qt = nullptr;
      CHECK(((cq_fn)dvt[118])(dev, 10, &qt) == 0 && qt,
            "LaneB: CreateQuery TIMESTAMP created");
      if (qt) {
        void** qvt = *(void***)qt;
        typedef int(TRT_GUEST_ABI * q_issue_fn)(void*, u32);
        typedef int(TRT_GUEST_ABI * q_get_fn)(void*, void*, u32, u32);
        typedef u32(TRT_GUEST_ABI * q_u32_fn)(void*);
        u64 t1 = 0, t2 = 0;
        CHECK(((q_u32_fn)qvt[5])(qt) == 8, "LaneB: TIMESTAMP GetDataSize == 8");
        ((q_issue_fn)qvt[6])(qt, 1);
        ((q_get_fn)qvt[7])(qt, &t1, 8, 1);
        ((q_issue_fn)qvt[6])(qt, 1);
        ((q_get_fn)qvt[7])(qt, &t2, 8, 1);
        CHECK(t1 > 0 && t2 >= t1, "LaneB: TIMESTAMP is monotonic and nonzero");
        ((rel_fn)qvt[2])(qt);
      }
      void* qf = nullptr, *qd = nullptr;
      ((cq_fn)dvt[118])(dev, 12, &qf);
      ((cq_fn)dvt[118])(dev, 11, &qd);
      if (qf && qd) {
        typedef int(TRT_GUEST_ABI * q_issue_fn)(void*, u32);
        typedef int(TRT_GUEST_ABI * q_get_fn)(void*, void*, u32, u32);
        u64 f = 0; u32 dj = 7;
        ((q_issue_fn)(*(void***)qf)[6])(qf, 1);
        ((q_issue_fn)(*(void***)qd)[6])(qd, 1);
        CHECK(((q_get_fn)(*(void***)qf)[7])(qf, &f, 8, 1) == 0 && f == 1000000000ull,
              "LaneB: TIMESTAMPFREQ reports 1 GHz (ns ticks)");
        CHECK(((q_get_fn)(*(void***)qd)[7])(qd, &dj, 4, 1) == 0 && dj == 0,
              "LaneB: TIMESTAMPDISJOINT reports FALSE");
      }
      if (qf) ((rel_fn)(*(void***)qf)[2])(qf);
      if (qd) ((rel_fn)(*(void***)qd)[2])(qd);

      // State blocks: recording must not touch live state; extended capture.
      {
        typedef int(TRT_GUEST_ABI * begin_fn)(void*);
        typedef int(TRT_GUEST_ABI * end_fn)(void*, void**);
        typedef int(TRT_GUEST_ABI * apply_fn)(void*);
        typedef int(TRT_GUEST_ABI * cap_fn)(void*);
        typedef int(TRT_GUEST_ABI * createsb_fn)(void*, u32, void**);
        typedef int(TRT_GUEST_ABI * setst_fn)(void*, u32, u32, u32);
        typedef int(TRT_GUEST_ABI * getst_fn)(void*, u32, u32, u32*);
        typedef int(TRT_GUEST_ABI * setxf_fn)(void*, u32, const void*);
        typedef int(TRT_GUEST_ABI * getxf_fn)(void*, u32, void*);
        typedef int(TRT_GUEST_ABI * setvp_fn)(void*, const void*);
        typedef int(TRT_GUEST_ABI * getvp_fn)(void*, void*);
        float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        float moved[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 5,6,7,1};
        ((setxf_fn)dvt[44])(dev, 2, ident);
        ((setst_fn)dvt[69])(dev, 0, 1, 1);
        u32 vp0[6] = {0, 0, 640, 480, 0, 0x3f800000};
        ((setvp_fn)dvt[47])(dev, vp0);

        void* rec = nullptr;
        CHECK(((begin_fn)dvt[60])(dev) == 0, "LaneB: BeginStateBlock OK");
        ((setst_fn)dvt[69])(dev, 0, 1, 3);      // sampler
        ((setst_fn)dvt[67])(dev, 0, 1, 5);      // texture stage
        ((setxf_fn)dvt[44])(dev, 2, moved);    // transform
        u32 vp1[6] = {10, 20, 100, 50, 0, 0x3f800000};
        ((setvp_fn)dvt[47])(dev, vp1);
        u32 sv = 0;
        ((getst_fn)dvt[68])(dev, 0, 1, &sv);
        float xf[16] = {};
        ((getxf_fn)dvt[45])(dev, 2, xf);
        u32 vpg[6] = {};
        ((getvp_fn)dvt[48])(dev, vpg);
        CHECK(sv == 1 && xf[12] == 0.0f && vpg[2] == 640,
              "LaneB: recording leaves live sampler/transform/viewport untouched");
        CHECK(((end_fn)dvt[61])(dev, &rec) == 0 && rec, "LaneB: EndStateBlock OK");
        ((getst_fn)dvt[68])(dev, 0, 1, &sv);
        CHECK(sv == 1, "LaneB: EndStateBlock does not apply recorded sampler");
        if (rec) {
          ((apply_fn)(*(void***)rec)[5])(rec);
          ((getst_fn)dvt[68])(dev, 0, 1, &sv);
          u32 tv = 0;
          ((getst_fn)dvt[66])(dev, 0, 1, &tv);
          ((getxf_fn)dvt[45])(dev, 2, xf);
          ((getvp_fn)dvt[48])(dev, vpg);
          CHECK(sv == 3 && tv == 5 && xf[12] == 5.0f && xf[13] == 6.0f &&
                    vpg[0] == 10 && vpg[2] == 100,
                "LaneB: recorded block Apply restores sampler/stage/transform/viewport");
          ((rel_fn)(*(void***)rec)[2])(rec);
        }

        // CreateStateBlock captures extended state and Capture refreshes it
        ((setst_fn)dvt[69])(dev, 1, 2, 4);
        void* all = nullptr;
        CHECK(((createsb_fn)dvt[59])(dev, 1, &all) == 0 && all,
              "LaneB: CreateStateBlock(ALL) OK");
        ((setst_fn)dvt[69])(dev, 1, 2, 9);
        if (all) {
          ((apply_fn)(*(void***)all)[5])(all);
          ((getst_fn)dvt[68])(dev, 1, 2, &sv);
          CHECK(sv == 4, "LaneB: ALL state block restores sampler state");
          ((setst_fn)dvt[69])(dev, 1, 2, 6);
          ((cap_fn)(*(void***)all)[4])(all);
          ((setst_fn)dvt[69])(dev, 1, 2, 8);
          ((apply_fn)(*(void***)all)[5])(all);
          ((getst_fn)dvt[68])(dev, 1, 2, &sv);
          CHECK(sv == 6, "LaneB: state block Capture refreshes sampler state");
          ((rel_fn)(*(void***)all)[2])(all);
        }
        // VERTEX state block must not capture pixel sampler state
        ((setst_fn)dvt[69])(dev, 2, 3, 2);
        void* vsb = nullptr;
        ((createsb_fn)dvt[59])(dev, 3, &vsb);
        ((setst_fn)dvt[69])(dev, 2, 3, 7);
        if (vsb) {
          ((apply_fn)(*(void***)vsb)[5])(vsb);
          ((getst_fn)dvt[68])(dev, 2, 3, &sv);
          CHECK(sv == 7, "LaneB: VERTEX state block leaves sampler state alone");
          ((rel_fn)(*(void***)vsb)[2])(vsb);
        }
        void* psb = nullptr;
        ((createsb_fn)dvt[59])(dev, 2, &psb);
        if (psb) {
          ((apply_fn)(*(void***)psb)[5])(psb);
          ((getst_fn)dvt[68])(dev, 2, 3, &sv);
          CHECK(sv == 7, "LaneB: PIXEL state block restores sampler state");
          ((rel_fn)(*(void***)psb)[2])(psb);
        }
        CHECK(((createsb_fn)dvt[59])(dev, 4, &psb) == IC,
              "LaneB: CreateStateBlock rejects invalid type");
        ((setvp_fn)dvt[47])(dev, vp0);
      }

      // Surface copies: UpdateSurface rect, StretchRect, GetRenderTargetData
      {
        typedef int(TRT_GUEST_ABI * cro_fn)(void*, u32, u32, u32, u32, void**, void*);
        typedef int(TRT_GUEST_ABI * lock_fn)(void*, void*, const void*, u32);
        typedef int(TRT_GUEST_ABI * unlock_fn)(void*);
        typedef int(TRT_GUEST_ABI * upd_fn)(void*, void*, const void*, void*, const void*);
        typedef int(TRT_GUEST_ABI * stretch_fn)(void*, void*, const void*, void*, const void*, u32);
        typedef int(TRT_GUEST_ABI * fill_fn)(void*, void*, const void*, u32);
        typedef int(TRT_GUEST_ABI * crt_fn)(void*, u32, u32, u32, u32, u32, int, void**, void**);
        typedef int(TRT_GUEST_ABI * grtd_fn)(void*, void*, void*);
        struct lr { i32 pitch; i32 pad; u8* bits; };
        void* a = nullptr, *b = nullptr;
        ((cro_fn)dvt[36])(dev, 4, 4, 21, 3, &a, nullptr);
        ((cro_fn)dvt[36])(dev, 4, 4, 21, 3, &b, nullptr);
        CHECK(a && b, "LaneB: offscreen surfaces created");
        if (a && b) {
          ((fill_fn)dvt[35])(dev, a, nullptr, 0xFFFFFFFFu);
          ((fill_fn)dvt[35])(dev, b, nullptr, 0x00000000u);
          i32 sr[4] = {1, 1, 3, 3};
          i32 dp[2] = {0, 0};
          CHECK(((upd_fn)dvt[30])(dev, a, sr, b, dp) == 0,
                "LaneB: UpdateSurface sub-rect OK");
          lr l{};
          ((lock_fn)(*(void***)b)[13])(b, &l, nullptr, 0);
          auto px = [&](int x, int y) { return *(u32*)(l.bits + y * l.pitch + x * 4); };
          CHECK(l.bits && px(0, 0) == 0xFFFFFFFFu && px(1, 1) == 0xFFFFFFFFu &&
                    px(2, 0) == 0 && px(0, 2) == 0 && px(3, 3) == 0,
                "LaneB: UpdateSurface copied only the 2x2 source rect");
          ((unlock_fn)(*(void***)b)[14])(b);
          i32 bad[4] = {2, 2, 9, 9};
          CHECK(((upd_fn)dvt[30])(dev, a, bad, b, nullptr) == IC,
                "LaneB: UpdateSurface rejects out-of-bounds source rect");
          i32 dpt[2] = {3, 3};
          CHECK(((upd_fn)dvt[30])(dev, a, sr, b, dpt) == IC,
                "LaneB: UpdateSurface rejects destination overflow");

          // StretchRect 4x4 -> 2x2 top-left of b? use fresh surfaces
          void* small = nullptr;
          ((cro_fn)dvt[36])(dev, 2, 2, 21, 3, &small, nullptr);
          ((fill_fn)dvt[35])(dev, a, nullptr, 0xFF336699u);
          if (small) {
            CHECK(((stretch_fn)dvt[34])(dev, a, nullptr, small, nullptr, 1) == 0,
                  "LaneB: StretchRect downscale OK");
            lr ls{};
            ((lock_fn)(*(void***)small)[13])(small, &ls, nullptr, 0);
            u32 sp = ls.bits ? *(u32*)ls.bits : 0;
            ((unlock_fn)(*(void***)small)[14])(small);
            CHECK(sp == 0xFF336699u, "LaneB: StretchRect downscale preserves solid colour");
            CHECK(((stretch_fn)dvt[34])(dev, small, nullptr, a, nullptr, 2) == 0,
                  "LaneB: StretchRect upscale (linear) OK");
            lr la{};
            ((lock_fn)(*(void***)a)[13])(a, &la, nullptr, 0);
            u32 ap = la.bits ? *(u32*)(la.bits + 3 * la.pitch + 3 * 4) : 0;
            ((unlock_fn)(*(void***)a)[14])(a);
            CHECK(ap == 0xFF336699u, "LaneB: StretchRect upscale preserves solid colour");
            CHECK(((stretch_fn)dvt[34])(dev, a, nullptr, small, nullptr, 3) == IC,
                  "LaneB: StretchRect rejects invalid filter");
            ((rel_fn)(*(void***)small)[2])(small);
          }
          ((rel_fn)(*(void***)a)[2])(a);
          ((rel_fn)(*(void***)b)[2])(b);
        }
        void* rt = nullptr, *sys = nullptr, *sys2 = nullptr;
        ((crt_fn)dvt[28])(dev, 4, 4, 21, 0, 0, 0, &rt, nullptr);
        ((cro_fn)dvt[36])(dev, 4, 4, 21, 3, &sys, nullptr);
        ((cro_fn)dvt[36])(dev, 2, 2, 21, 3, &sys2, nullptr);
        if (rt && sys && sys2) {
          ((fill_fn)dvt[35])(dev, rt, nullptr, 0xFF102030u);
          CHECK(((grtd_fn)dvt[32])(dev, rt, sys) == 0,
                "LaneB: GetRenderTargetData same size OK");
          lr l{};
          ((lock_fn)(*(void***)sys)[13])(sys, &l, nullptr, 0);
          u32 got = l.bits ? *(u32*)l.bits : 0;
          ((unlock_fn)(*(void***)sys)[14])(sys);
          CHECK(got == 0xFF102030u, "LaneB: GetRenderTargetData copied RT pixels");
          CHECK(((grtd_fn)dvt[32])(dev, rt, sys2) == IC,
                "LaneB: GetRenderTargetData rejects size mismatch");
          CHECK(((grtd_fn)dvt[32])(dev, rt, rt) == IC,
                "LaneB: GetRenderTargetData rejects src == dst");
        }
        if (rt) ((rel_fn)(*(void***)rt)[2])(rt);
        if (sys) ((rel_fn)(*(void***)sys)[2])(sys);
        if (sys2) ((rel_fn)(*(void***)sys2)[2])(sys2);
      }

      // Released objects are scrubbed from device bindings
      {
        typedef int(TRT_GUEST_ABI * settex_fn)(void*, u32, void*);
        typedef int(TRT_GUEST_ABI * gettex_fn)(void*, u32, void**);
        typedef int(TRT_GUEST_ABI * ctex_fn)(void*, u32, u32, u32, u32, u32, u32, void**, void*);
        void* t = nullptr;
        ((ctex_fn)dvt[23])(dev, 4, 4, 1, 0, 21, 1, &t, nullptr);
        if (t) {
          ((settex_fn)dvt[65])(dev, 3, t);
          ((rel_fn)(*(void***)t)[2])(t);
          void* got = (void*)0x1;
          ((gettex_fn)dvt[64])(dev, 3, &got);
          CHECK(got == nullptr, "LaneB: releasing a bound texture clears the stage");
        }
      }

      // D3D9 texture LOD: stored per texture on managed textures,
      // previous-value return, clamp to the last mip level; levels=0
      // expands to the full mip chain; non-managed textures no-op.
      {
        typedef int(TRT_GUEST_ABI * ctex_fn)(void*, u32, u32, u32, u32, u32, u32, void**, void*);
        typedef u32(TRT_GUEST_ABI * setlod_fn)(void*, u32);
        typedef u32(TRT_GUEST_ABI * getlod_fn)(void*);
        typedef u32(TRT_GUEST_ABI * lvln_fn)(void*);
        typedef u32(TRT_GUEST_ABI * rellod_fn)(void*);
        void* t0 = nullptr;
        ((ctex_fn)dvt[23])(dev, 64, 64, 0, 0, 21, 1, &t0, nullptr);
        CHECK(t0 != nullptr, "LaneB: levels=0 texture created");
        if (t0) {
          void** tv = *(void***)t0;
          CHECK(((lvln_fn)tv[13])(t0) == 7,
                "LaneB: levels=0 expands to the full 64x64 chain (7)");
          CHECK(((setlod_fn)tv[11])(t0, 3) == 0,
                "LaneB: SetLOD returns the previous LOD (default 0)");
          CHECK(((getlod_fn)tv[12])(t0) == 3,
                "LaneB: GetLOD returns the stored value");
          CHECK(((setlod_fn)tv[11])(t0, 9) == 3,
                "LaneB: SetLOD returns the previous stored LOD (3)");
          CHECK(((getlod_fn)tv[12])(t0) == 6,
                "LaneB: SetLOD clamps to the last mip level (6)");
          CHECK(((setlod_fn)tv[11])(t0, 1) == 6,
                "LaneB: the stored value is the clamped one");
          CHECK(((getlod_fn)tv[12])(t0) == 1,
                "LaneB: GetLOD reflects the latest SetLOD");
          ((rellod_fn)(*(void***)t0)[2])(t0);
        }
        void* t1 = nullptr;
        ((ctex_fn)dvt[23])(dev, 16, 16, 3, 0, 21, 1, &t1, nullptr);
        CHECK(t1 != nullptr, "LaneB: 3-level texture created");
        if (t1) {
          void** tv = *(void***)t1;
          CHECK(((lvln_fn)tv[13])(t1) == 3,
                "LaneB: explicit level count preserved");
          CHECK(((setlod_fn)tv[11])(t1, 99) == 0,
                "LaneB: SetLOD(99) returns the previous (0)");
          CHECK(((getlod_fn)tv[12])(t1) == 2,
                "LaneB: SetLOD(99) clamps to 2 on a 3-level texture");
          ((rellod_fn)(*(void***)t1)[2])(t1);
        }
        void* t2 = nullptr;
        ((ctex_fn)dvt[23])(dev, 32, 32, 0, 0, 21, 0, &t2, nullptr);
        CHECK(t2 != nullptr, "LaneB: D3DPOOL_DEFAULT texture created");
        if (t2) {
          void** tv = *(void***)t2;
          CHECK(((setlod_fn)tv[11])(t2, 3) == 0 &&
                    ((getlod_fn)tv[12])(t2) == 0,
                "LaneB: SetLOD on a non-managed texture is a no-op (prev 0)");
          CHECK(((setlod_fn)tv[11])(t2, 5) == 0 &&
                    ((getlod_fn)tv[12])(t2) == 0,
                "LaneB: non-managed LOD stays 0 after a second SetLOD");
          ((rellod_fn)(*(void***)t2)[2])(t2);
        }
      }

      // ---- Legacy D3D9 surface/texture/palette/readback hardening ----
      // GetContainer / GetLevelDesc / GetSurfaceLevel / GetPrivateData /
      // GetRenderTargetData / GetFrontBufferData / palette round-trips, plus
      // the format-aware pixel copy (2x2 ARGB pattern, byte order preserved).
      {
        typedef int(TRT_GUEST_ABI * ctex_fn)(void*, u32, u32, u32, u32, u32, u32, void**, void*);
        typedef int(TRT_GUEST_ABI * cro_fn)(void*, u32, u32, u32, u32, void**, void*);
        typedef int(TRT_GUEST_ABI * crt_fn)(void*, u32, u32, u32, u32, u32, int, void**, void**);
        typedef u32(TRT_GUEST_ABI * lvlcnt_fn)(void*);
        typedef int(TRT_GUEST_ABI * gld_fn)(void*, u32, void*);
        typedef int(TRT_GUEST_ABI * gsl_fn)(void*, u32, void**);
        typedef int(TRT_GUEST_ABI * cont_fn)(void*, const void*, void**);
        typedef int(TRT_GUEST_ABI * sdesc_fn)(void*, void*);
        typedef int(TRT_GUEST_ABI * lock_fn)(void*, void*, const void*, u32);
        typedef int(TRT_GUEST_ABI * unlock_fn)(void*);
        typedef int(TRT_GUEST_ABI * fill_fn)(void*, void*, const void*, u32);
        typedef int(TRT_GUEST_ABI * grtd_fn)(void*, void*, void*);
        typedef int(TRT_GUEST_ABI * gfb_fn)(void*, u32, void*);
        typedef int(TRT_GUEST_ABI * clear_fn)(void*, u32, const void*, u32, u32, float, u32);
        typedef int(TRT_GUEST_ABI * srt_fn)(void*, u32, void*);
        typedef int(TRT_GUEST_ABI * setpd_fn)(void*, const void*, const void*, u32, u32);
        typedef int(TRT_GUEST_ABI * getpd_fn)(void*, const void*, void*, u32*);
        typedef int(TRT_GUEST_ABI * freepd_fn)(void*, const void*);
        typedef u32(TRT_GUEST_ABI * rel_fn)(void*);
        typedef int(TRT_GUEST_ABI * setpal_fn)(void*, u32, const void*);
        typedef int(TRT_GUEST_ABI * getpal_fn)(void*, u32, void*);
        struct lr { i32 pitch; i32 pad; u8* bits; };

        // Named failures: RegisterSoftwareDevice + CreateAdditionalSwapChain
        typedef int(TRT_GUEST_ABI * rswd_fn)(void*, void*);
        log_clear();
        CHECK(((rswd_fn)(*(void***)d3d)[3])(d3d, nullptr) == IC &&
                  log_has("d3d9: RegisterSoftwareDevice"),
              "Legacy: RegisterSoftwareDevice answers INVALIDCALL with a named log");
        typedef int(TRT_GUEST_ABI * casc_fn)(void*, void*, void**);
        void* swapc = (void*)0x1;
        u32 spp[14] = {};
        spp[0] = 320; spp[1] = 240;
        log_clear();
        CHECK(((casc_fn)dvt[13])(dev, spp, &swapc) == NA && swapc == nullptr &&
                  log_has("d3d9: CreateAdditionalSwapChain"),
              "Legacy: CreateAdditionalSwapChain -> named D3DERR_NOTIMPL");
        log_clear();
        CHECK(((casc_fn)dvt[13])(dev, spp, &swapc) == NA &&
                  log_has("single console swapchain"),
              "Legacy: CreateAdditionalSwapChain log names the reason");

        // Texture GetLevelDesc / GetSurfaceLevel / GetContainer round-trip
        void* tex = nullptr;
        ((ctex_fn)dvt[23])(dev, 8, 4, 0, 0, 21, 1, &tex, nullptr);
        CHECK(tex != nullptr, "Legacy: 8x4 full-chain texture created");
        if (tex) {
          void** tv = *(void***)tex;
          CHECK(((lvlcnt_fn)tv[13])(tex) == 4,
                "Legacy: GetLevelCount == 4 on an 8x4 full chain");
          u32 d0[8] = {}, d1[8] = {};
          CHECK(((gld_fn)tv[17])(tex, 0, d0) == 0 && d0[0] == 21u &&
                    d0[6] == 8u && d0[7] == 4u,
                "Legacy: GetLevelDesc(0) reports fmt 21 8x4");
          CHECK(((gld_fn)tv[17])(tex, 1, d1) == 0 && d1[6] == 4u && d1[7] == 2u,
                "Legacy: GetLevelDesc(1) halves to 4x2");
          CHECK(((gld_fn)tv[17])(tex, 9, d1) == IC,
                "Legacy: GetLevelDesc rejects out-of-range level");
          void* s1 = nullptr;
          CHECK(((gsl_fn)tv[18])(tex, 1, &s1) == 0 && s1,
                "Legacy: GetSurfaceLevel(1) returns a surface");
          if (s1) {
            void** sv = *(void***)s1;
            u32 sd[8] = {};
            CHECK(((sdesc_fn)sv[12])(s1, sd) == 0 && sd[0] == 21u &&
                      sd[6] == 4u && sd[7] == 2u,
                  "Legacy: level-1 surface GetDesc matches the mip size");
            void* cont = nullptr;
            CHECK(((cont_fn)sv[11])(s1, nullptr, &cont) == 0 && cont == tex,
                  "Legacy: texture surface GetContainer returns its texture");
            if (cont) {
              // GetContainer took a reference on the texture; drop ours + it.
              ((rel_fn)(*(void***)cont)[2])(cont);
            }
            ((rel_fn)sv[2])(s1);
          }
          CHECK(((gsl_fn)tv[18])(tex, 9, &s1) == IC,
                "Legacy: GetSurfaceLevel rejects out-of-range level");
          CHECK(((rel_fn)tv[2])(tex) == 0,
                "Legacy: texture released (surface reference held it first)");
        }

        // Standalone surface GetContainer -> device; private data round-trip
        void* surf = nullptr;
        ((cro_fn)dvt[36])(dev, 4, 4, 21, 3, &surf, nullptr);
        CHECK(surf != nullptr, "Legacy: offscreen surface created");
        if (surf) {
          void** sv = *(void***)surf;
          void* cont = nullptr;
          const int crc = ((cont_fn)sv[11])(surf, nullptr, &cont);
          // The container is the device (the Ex singleton when one exists,
          // since its vtable is a superset): probe a device-only slot.
          bool dev_ok = crc == 0 && cont && cont != surf;
          if (dev_ok) {
            typedef u32(TRT_GUEST_ABI * nsc_fn)(void*);
            dev_ok = ((nsc_fn)(*(void***)cont)[15])(cont) == 1u;
          }
          CHECK(dev_ok,
                "Legacy: standalone surface GetContainer returns the device");
          if (cont) ((rel_fn)(*(void***)cont)[2])(cont);

          u8 guid[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                         0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01};
          u8 blob[4] = {0xDE, 0xAD, 0xBE, 0xEF};
          u32 sz = 0;
          log_clear();
          CHECK(((getpd_fn)sv[5])(surf, guid, nullptr, &sz) == (int)0x88760866 &&
                    log_has("d3d9: GetPrivateData -> D3DERR_NOTFOUND"),
                "Legacy: GetPrivateData on an unset guid -> named NOTFOUND");
          CHECK(((setpd_fn)sv[4])(surf, guid, blob, 4, 0) == 0,
                "Legacy: surface SetPrivateData OK");
          sz = 0;
          CHECK(((getpd_fn)sv[5])(surf, guid, nullptr, &sz) == 0 && sz == 4,
                "Legacy: GetPrivateData(NULL) reports the blob size");
          u8 small[2] = {};
          sz = sizeof(small);
          CHECK(((getpd_fn)sv[5])(surf, guid, small, &sz) == (int)0x88760867 &&
                    sz == 4,
                "Legacy: GetPrivateData undersized buffer -> named MOREDATA");
          u8 out[4] = {};
          sz = sizeof(out);
          CHECK(((getpd_fn)sv[5])(surf, guid, out, &sz) == 0 && sz == 4 &&
                    memcmp(out, blob, 4) == 0,
                "Legacy: surface GetPrivateData round-trips the blob");
          CHECK(((freepd_fn)sv[6])(surf, guid) == 0 &&
                    ((freepd_fn)sv[6])(surf, guid) == (int)0x88760866,
                "Legacy: FreePrivateData drops the entry, second free NOTFOUND");
          ((rel_fn)sv[2])(surf);
        }

        // Palette entries round-trip (slot 71/72)
        u8 pal_in[256 * 4], pal_out[256 * 4];
        for (u32 i = 0; i < sizeof(pal_in); ++i) pal_in[i] = (u8)(i * 7u);
        memset(pal_out, 0, sizeof(pal_out));
        CHECK(((setpal_fn)dvt[71])(dev, 3, pal_in) == 0 &&
                  ((getpal_fn)dvt[72])(dev, 3, pal_out) == 0 &&
                  memcmp(pal_in, pal_out, sizeof(pal_in)) == 0,
              "Legacy: SetPaletteEntries/GetPaletteEntries round-trip");
        CHECK(((getpal_fn)dvt[72])(dev, 256, pal_out) == IC,
              "Legacy: GetPaletteEntries rejects palette number 256");

        // 2x2 ARGB pattern: ColorFill with rects, read back via
        // GetRenderTargetData; every pixel keeps alpha + BGRA byte order.
        void* rt = nullptr, *sys = nullptr;
        ((crt_fn)dvt[28])(dev, 2, 2, 21, 0, 0, 0, &rt, nullptr);
        ((cro_fn)dvt[36])(dev, 2, 2, 21, 3, &sys, nullptr);
        CHECK(rt && sys, "Legacy: 2x2 RT + 2x2 offscreen created");
        if (rt && sys) {
          const u32 c00 = 0x11223344u, c10 = 0x55667788u;
          const u32 c01 = 0x99AABBCCu, c11 = 0xDDEEFF00u;
          i32 r00[4] = {0, 0, 1, 1}, r10[4] = {1, 0, 2, 1};
          i32 r01[4] = {0, 1, 1, 2}, r11[4] = {1, 1, 2, 2};
          ((fill_fn)dvt[35])(dev, rt, r00, c00);
          ((fill_fn)dvt[35])(dev, rt, r10, c10);
          ((fill_fn)dvt[35])(dev, rt, r01, c01);
          ((fill_fn)dvt[35])(dev, rt, r11, c11);
          CHECK(((grtd_fn)dvt[32])(dev, rt, sys) == 0,
                "Legacy: GetRenderTargetData 2x2 pattern copy OK");
          lr l{};
          ((lock_fn)(*(void***)sys)[13])(sys, &l, nullptr, 0);
          const u8* b = l.bits;
          const u32 p00 = b ? *(const u32*)b : 0;
          const u32 p10 = b ? *(const u32*)(b + 4) : 0;
          const u32 p01 = b ? *(const u32*)(b + l.pitch) : 0;
          const u32 p11 = b ? *(const u32*)(b + l.pitch + 4) : 0;
          CHECK(p00 == c00 && p10 == c10 && p01 == c01 && p11 == c11,
                "Legacy: 2x2 GetRenderTargetData preserves all 4 ARGB pixels");
          CHECK(b && b[0] == 0x44 && b[1] == 0x33 && b[2] == 0x22 && b[3] == 0x11 &&
                    b[4] == 0x88 && b[7] == 0x55,
                "Legacy: A8R8G8B8 pixels are B,G,R,A in memory (no byte swap)");
          ((unlock_fn)(*(void***)sys)[14])(sys);
        }
        if (rt) ((rel_fn)(*(void***)rt)[2])(rt);
        if (sys) ((rel_fn)(*(void***)sys)[2])(sys);

        // Format-converting readback: X8R8G8B8 RT -> A8R8G8B8 surface forces
        // opaque alpha and keeps colour channels.
        void* rt22 = nullptr, *sys21 = nullptr;
        ((crt_fn)dvt[28])(dev, 2, 2, 22, 0, 0, 0, &rt22, nullptr);
        ((cro_fn)dvt[36])(dev, 2, 2, 21, 3, &sys21, nullptr);
        if (rt22 && sys21) {
          ((fill_fn)dvt[35])(dev, rt22, nullptr, 0x12345678u);
          CHECK(((grtd_fn)dvt[32])(dev, rt22, sys21) == 0,
                "Legacy: GetRenderTargetData X8 -> A8 conversion OK");
          lr l{};
          ((lock_fn)(*(void***)sys21)[13])(sys21, &l, nullptr, 0);
          u32 px = l.bits ? *(const u32*)l.bits : 0;
          ((unlock_fn)(*(void***)sys21)[14])(sys21);
          // 0x12345678 is A=0x12 R=0x34 G=0x56 B=0x78; X8 has no alpha, so
          // the A8 destination gets A=0xFF with R/G/B untouched.
          CHECK(px == 0xFF345678u,
                "Legacy: X8->A8 readback sets opaque alpha, keeps RGB order");
        }
        if (rt22) ((rel_fn)(*(void***)rt22)[2])(rt22);
        if (sys21) ((rel_fn)(*(void***)sys21)[2])(sys21);

        // GetFrontBufferData: Clear(target) then copy-through to a display-
        // sized offscreen surface; both the cleared colour and the named log.
        void* fb = nullptr;
        ((cro_fn)dvt[36])(dev, 640, 480, 21, 3, &fb, nullptr);
        if (fb) {
          ((srt_fn)dvt[37])(dev, 0, nullptr);  // render target = backbuffer
          log_clear();
          CHECK(((clear_fn)dvt[43])(dev, 0, nullptr, 1u, 0xA1B2C3D4u, 1.0f, 0) == 0,
                "Legacy: Clear(TARGET) on the backbuffer OK");
          CHECK(((gfb_fn)dvt[33])(dev, 0, fb) == 0 &&
                    log_has("d3d9: GetFrontBufferData -> D3D_OK"),
                "Legacy: GetFrontBufferData copy-through returns D3D_OK + log");
          lr l{};
          ((lock_fn)(*(void***)fb)[13])(fb, &l, nullptr, 0);
          const u32 p0 = l.bits ? *(const u32*)l.bits : 0;
          const u32 p1 = l.bits ? *(const u32*)(l.bits + 479 * l.pitch + 639 * 4) : 0;
          ((unlock_fn)(*(void***)fb)[14])(fb);
          CHECK(p0 == 0xA1B2C3D4u && p1 == 0xA1B2C3D4u,
                "Legacy: GetFrontBufferData reflects the cleared backbuffer");
          log_clear();
          CHECK(((gfb_fn)dvt[33])(dev, 1, fb) == IC &&
                    log_has("GetFrontBufferData: swapchain != 0"),
                "Legacy: GetFrontBufferData rejects swapchain 1 (named)");
          ((rel_fn)(*(void***)fb)[2])(fb);
        }
      }
    }
    if (dev) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)dev)[2])(dev);

    // Ex device: GPU thread priority, frame latency, WaitForVBlank
    typedef int(TRT_GUEST_ABI * create9ex_fn)(u32, void**);
    auto createex = (create9ex_fn)trt_resolve_module(nullptr, "d3d9.dll",
                                                     "Direct3DCreate9Ex", 0);
    void* d3dex = nullptr;
    if (createex) createex(32, &d3dex);
    void* devex = nullptr;
    if (d3dex) {
      typedef int(TRT_GUEST_ABI * cdex_fn)(void*, u32, u32, void*, u32, void*, void*, void**);
      u32 pp[16] = {640, 480, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0};
      ((cdex_fn)(*(void***)d3dex)[20])(d3dex, 0, 1, nullptr, 0x40, pp, nullptr, &devex);
    }
    CHECK(devex != nullptr, "LaneB: Ex device created");
    if (devex) {
      void** xvt = *(void***)devex;
      typedef int(TRT_GUEST_ABI * setp_fn)(void*, i32);
      typedef int(TRT_GUEST_ABI * getp_fn)(void*, i32*);
      i32 pr = 99;
      CHECK(((getp_fn)xvt[122])(devex, &pr) == 0 && pr == 0,
            "LaneB: GetGPUThreadPriority defaults to 0");
      CHECK(((setp_fn)xvt[123])(devex, -3) == 0 &&
                ((getp_fn)xvt[122])(devex, &pr) == 0 && pr == -3,
            "LaneB: SetGPUThreadPriority/GetGPUThreadPriority round-trip");
      CHECK(((setp_fn)xvt[123])(devex, 8) == (int)0x8876086C &&
                ((setp_fn)xvt[123])(devex, -8) == (int)0x8876086C,
            "LaneB: SetGPUThreadPriority rejects out-of-range values");
      ((getp_fn)xvt[122])(devex, &pr);
      CHECK(pr == -3, "LaneB: rejected GPU priority leaves stored value");
      CHECK(((getp_fn)xvt[122])(devex, nullptr) == (int)0x8876086C,
            "LaneB: GetGPUThreadPriority rejects null");
      typedef int(TRT_GUEST_ABI * setlat_fn)(void*, u32);
      CHECK(((setlat_fn)xvt[126])(devex, 2) == 0 &&
                ((setlat_fn)xvt[126])(devex, 0) == 0 &&
                ((setlat_fn)xvt[126])(devex, 16) == 0,
            "LaneB: SetMaximumFrameLatency accepts 0..16");
      CHECK(((setlat_fn)xvt[126])(devex, 17) == (int)0x8876086C,
            "LaneB: SetMaximumFrameLatency rejects > 16");
      typedef int(TRT_GUEST_ABI * vblank_fn)(void*, u32);
      CHECK(((vblank_fn)xvt[124])(devex, 0) == 0 &&
                ((vblank_fn)xvt[124])(devex, 1) == (int)0x8876086C,
            "LaneB: WaitForVBlank OK on swapchain 0, invalid on 1");
      typedef int(TRT_GUEST_ABI * presentex_fn)(void*, const void*, const void*, const void*, const void*, u32);
      const int before = g_presented;
      CHECK(((presentex_fn)xvt[121])(devex, 0, 0, 0, 0, 0) == 0 && g_presented == before + 1,
            "LaneB: PresentEx reaches the host present hook");
      // Legacy D3D9Ex hardening: residency answers OK truthfully, and the
      // unsupported convolution/compose paths fail with a named log.
      typedef int(TRT_GUEST_ABI * crr_fn)(void*, void**, u32);
      log_clear();
      CHECK(((crr_fn)xvt[125])(devex, nullptr, 0) == 0 &&
                log_has("d3d9: CheckResourceResidency(0 resources) -> D3D_OK"),
            "Legacy: CheckResourceResidency(0) -> D3D_OK with named log");
      CHECK(((crr_fn)xvt[125])(devex, nullptr, 2) == (int)0x8876086C,
            "Legacy: CheckResourceResidency rejects null array with count");
      typedef int(TRT_GUEST_ABI * kern_fn)(void*, u32, u32, const float*, const float*);
      log_clear();
      CHECK(((kern_fn)xvt[119])(devex, 4, 4, nullptr, nullptr) == NA &&
                log_has("d3d9: SetConvolutionMonoKernel"),
            "Legacy: SetConvolutionMonoKernel -> named D3DERR_NOTIMPL");
      typedef int(TRT_GUEST_ABI * comp_fn)(void*, void*, void*, void*, u32, void*, u32, i32, i32);
      log_clear();
      CHECK(((comp_fn)xvt[120])(devex, nullptr, nullptr, nullptr, 0, nullptr, 0, 0, 0) == NA &&
                log_has("d3d9: ComposeRects"),
            "Legacy: ComposeRects -> named D3DERR_NOTIMPL");
    }
  }

  // LaneB: resource priority + auto-gen mip filter are per-object stores.
  // res_SetPriority/GetPriority (resource vtbl 7/8, shared by every resource
  // type) and the base-texture auto-gen filter pair (texture vtbl 14/15) must
  // hold per-object state with spec defaults (priority 0; filter
  // D3DTEXF_LINEAR), and SetAutoGenFilterType must honour the HRESULT
  // contract (D3D_OK, or D3DERR_INVALIDCALL for D3DTEXF_NONE / non-enum).
  {
    typedef void*(TRT_GUEST_ABI * d3d9_create_fn)(u32);
    auto create9 = (d3d9_create_fn)trt_resolve_module(nullptr, "d3d9.dll",
                                                      "Direct3DCreate9", 0);
    void* d3d = create9 ? create9(32) : nullptr;
    void* dev = nullptr;
    if (d3d) {
      void** vt = *(void***)d3d;
      typedef int(TRT_GUEST_ABI * create_dev_fn)(void*, u32, u32, void*, u32,
                                                 void*, void**);
      u32 pp[16] = {800, 600, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0};
      ((create_dev_fn)vt[16])(d3d, 0, 1, nullptr, 0x40, pp, &dev);
    }
    CHECK(dev != nullptr, "LaneB: priority/autogen test device created");
    if (dev) {
      void** dvt = *(void***)dev;
      typedef int(TRT_GUEST_ABI * ctex_fn)(void*, u32, u32, u32, u32, u32, u32,
                                           void**, void*);
      typedef int(TRT_GUEST_ABI * cvb_fn)(void*, u32, u32, u32, u32, void**, void*);
      typedef u32(TRT_GUEST_ABI * setpri_fn)(void*, u32);
      typedef u32(TRT_GUEST_ABI * getpri_fn)(void*);
      typedef u32(TRT_GUEST_ABI * setagf_fn)(void*, u32);
      typedef u32(TRT_GUEST_ABI * getagf_fn)(void*);
      typedef void(TRT_GUEST_ABI * genmip_fn)(void*);
      typedef u32(TRT_GUEST_ABI * rel_fn)(void*);
      void* tex = nullptr;
      void* vb = nullptr;
      // MANAGED pool (1): real D3D9 priority semantics centre on managed
      // resources; the bridge accepts any pool (it does not model pools).
      ((ctex_fn)dvt[23])(dev, 4, 4, 1, 0, 21, 1, &tex, nullptr);
      ((cvb_fn)dvt[26])(dev, 16, 0, 0x42, 1, &vb, nullptr);
      CHECK(tex != nullptr && vb != nullptr,
            "LaneB: priority/autogen texture + vertex buffer created");
      if (tex && vb) {
        void** tvt = *(void***)tex;
        void** bvt = *(void***)vb;
        // Priority (resource slots 7/8): default 0; Set returns previous.
        CHECK(((getpri_fn)tvt[8])(tex) == 0,
              "LaneB: texture GetPriority defaults to 0");
        CHECK(((setpri_fn)tvt[7])(tex, 7) == 0,
              "LaneB: texture SetPriority(7) returns previous 0");
        CHECK(((getpri_fn)tvt[8])(tex) == 7,
              "LaneB: texture GetPriority == 7 after Set");
        CHECK(((setpri_fn)tvt[7])(tex, 3) == 7,
              "LaneB: texture SetPriority(3) returns previous 7");
        CHECK(((getpri_fn)tvt[8])(tex) == 3,
              "LaneB: texture GetPriority == 3");
        // Same store on a vertex buffer; state is per-object.
        CHECK(((getpri_fn)bvt[8])(vb) == 0,
              "LaneB: vertex buffer GetPriority defaults to 0");
        CHECK(((setpri_fn)bvt[7])(vb, 9) == 0,
              "LaneB: vertex buffer SetPriority(9) returns previous 0");
        CHECK(((getpri_fn)bvt[8])(vb) == 9 &&
                  ((getpri_fn)tvt[8])(tex) == 3,
              "LaneB: priority stores are per-object (vb 9, tex still 3)");
        // Auto-gen mip filter (base-texture slots 14/15): default LINEAR(2);
        // Set returns an HRESULT (D3D_OK), not the previous value.
        CHECK(((getagf_fn)tvt[15])(tex) == 2,
              "LaneB: GetAutoGenFilterType defaults to D3DTEXF_LINEAR(2)");
        CHECK(((setagf_fn)tvt[14])(tex, 1) == 0,
              "LaneB: SetAutoGenFilterType(POINT=1) returns D3D_OK");
        CHECK(((getagf_fn)tvt[15])(tex) == 1,
              "LaneB: GetAutoGenFilterType == 1 after Set");
        CHECK(((setagf_fn)tvt[14])(tex, 3) == 0,
              "LaneB: SetAutoGenFilterType(ANISOTROPIC=3) returns D3D_OK");
        CHECK(((getagf_fn)tvt[15])(tex) == 3,
              "LaneB: GetAutoGenFilterType == 3");
        // D3DTEXF_NONE and non-enum values fail D3DERR_INVALIDCALL and
        // leave the stored filter untouched.
        CHECK(((setagf_fn)tvt[14])(tex, 0) == 0x8876086Cu,
              "LaneB: SetAutoGenFilterType rejects D3DTEXF_NONE");
        CHECK(((setagf_fn)tvt[14])(tex, 9) == 0x8876086Cu,
              "LaneB: SetAutoGenFilterType rejects non-enum 9");
        CHECK(((getagf_fn)tvt[15])(tex) == 3,
              "LaneB: rejected filters leave stored value 3");
        // GenerateMipSubLevels: honest no-op (no autogen mip model, no mip
        // pixel store -- see bridge_d3d9.cpp audit); must not disturb state.
        ((genmip_fn)tvt[16])(tex);
        CHECK(((getagf_fn)tvt[15])(tex) == 3,
              "LaneB: GenerateMipSubLevels no-op leaves filter store intact");
        ((rel_fn)tvt[2])(tex);
        ((rel_fn)bvt[2])(vb);
      } else {
        if (tex) ((rel_fn)(*(void***)tex)[2])(tex);
        if (vb) ((rel_fn)(*(void***)vb)[2])(vb);
      }
    }
    if (dev) ((u32(TRT_GUEST_ABI*)(void*))(*(void***)dev)[2])(dev);
  }

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
