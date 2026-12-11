// tiramisu/tests/test_opengl.cpp
// Verifies GLSL->HLSL compiler (120/330/430/compute), OpenGL fixed-function +
// immediate mode synthesis, core VAO/VBO/EBO/UBO/FBO/textures, SwapBuffers
// wiring, WGL extensions, and real PE64 guest execution (guest_opengl.exe).
#include "../src/trt/trt.h"
#include "../src/trt/glsl_hlsl.h"
#include "../src/trt/bridge_opengl32.h"
#include "../src/trt/x86_cpu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_gdi(void);
int trt_bridge_register_console_pack(void);
uint32_t x86_dispatch_import(x86_context*, int, const char*, const char*, int*, int*);
}

namespace {

int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg)                                                      \
  do {                                                                        \
    if (cond) {                                                               \
      ++g_pass;                                                               \
    } else {                                                                  \
      ++g_fail;                                                               \
      fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__);                 \
    }                                                                         \
  } while (0)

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
  if (g_extent_count < 16) g_extents[g_extent_count++] = {p, bytes};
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
  for (int i = 0; i < g_extent_count; ++i) {
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  }
}
void linux_log(const char* line) { printf("  [trt] %s\n", line); }

u8* read_file_bytes(const char* path, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  u8* buf = (u8*)malloc((size_t)n);
  *size = fread(buf, 1, (size_t)n, f);
  fclose(f);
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

struct gl_obs {
  int clears = 0;
  u32 last_clear_mask = 0;
  int swaps = 0;
  int compiles = 0;
  std::string last_vs_hlsl, last_ps_hlsl, last_cs_hlsl;
  int buf_syncs = 0;
  u32 last_buf_bytes = 0;
  int tex_syncs = 0;
  u32 last_tex_w = 0, last_tex_h = 0;
  int bgra_syncs = 0;
  u8 bgra_px[4] = {};
  u32 last_tex_fmt = 0;
  int fbo_syncs = 0;
  int draws = 0;
  u32 last_prim = 0;
  u32 last_count = 0;
  u32 last_inst = 0;
  u8 last_indexed = 0;
  std::vector<u8> last_ps_cb0;
  int computes = 0;
  u32 last_gx = 0, last_gy = 0, last_gz = 0;
};

gl_obs g_obs;

void ob_clear(u32 mask, const float*, float, int, void*) {
  g_obs.clears++;
  g_obs.last_clear_mask = mask;
}
void ob_swap(u64, void*) { g_obs.swaps++; }
u32 ob_compile(u32, const char* vs, u32 vsl, const char* ps, u32 psl,
               const char* cs, u32 csl, void*) {
  g_obs.compiles++;
  if (vs && vsl) g_obs.last_vs_hlsl.assign(vs, vsl);
  if (ps && psl) g_obs.last_ps_hlsl.assign(ps, psl);
  if (cs && csl) g_obs.last_cs_hlsl.assign(cs, csl);
  return 1;
}
u32 ob_sync_buf(u32, u32, const void*, u32 bytes, u32, void*) {
  g_obs.buf_syncs++;
  g_obs.last_buf_bytes = bytes;
  return 1;
}
u32 ob_sync_tex(u32, const trt_gl_tex_desc* d, const void* data, u32 bytes,
                u32, u32, u32, void*) {
  g_obs.tex_syncs++;
  if (d) {
    g_obs.last_tex_w = d->w;
    g_obs.last_tex_h = d->h;
    g_obs.last_tex_fmt = d->fmt;
    // Sonic 3D Blast: record the BGRA texture's uploaded bytes — the
    // old code swizzled them to RGBA before uploading into a BGRA
    // texture, turning blue into red.
    if (d->fmt == TRT_GL_TEX_BGRA8 && data && bytes >= 4) {
      memcpy(g_obs.bgra_px, data, 4);
      g_obs.bgra_syncs++;
    }
  }
  return 1;
}
u32 ob_sync_fbo(u32, const u32*, const u32*, const u32*, u32, u32, u32, void*) {
  g_obs.fbo_syncs++;
  return 1;
}
void ob_draw(const trt_gl_draw_cmd* cmd, void*) {
  g_obs.draws++;
  if (!cmd) return;
  g_obs.last_prim = cmd->prim_mode;
  g_obs.last_count = cmd->count;
  g_obs.last_inst = cmd->instance_count;
  g_obs.last_indexed = cmd->indexed;
  if (cmd->ps_cb0 && cmd->ps_cb0_bytes) {
    g_obs.last_ps_cb0.assign((const u8*)cmd->ps_cb0,
                             (const u8*)cmd->ps_cb0 + cmd->ps_cb0_bytes);
  }
}
void ob_dispatch(u32, u32 gx, u32 gy, u32 gz, const void*, u32,
                 const trt_gl_sampler_slot*, u32, const trt_gl_ubo_slot*, u32,
                 const u32*, u32, void*) {
  g_obs.computes++;
  g_obs.last_gx = gx; g_obs.last_gy = gy; g_obs.last_gz = gz;
}

void* resolve_gl(const char* mod, const char* sym) {
  return trt_resolve_module(nullptr, mod, sym, 0);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: test_opengl <guest_opengl.exe>\n");
    return 2;
  }

  // 1. Direct GLSL->HLSL compiler unit tests (compat, core, compute)
  {
    const char* vs120 = R"(
      #version 120
      varying vec2 v_uv;
      void main() {
        v_uv = gl_MultiTexCoord0.xy;
        gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;
      }
    )";
    glsl_compile_result rvs = glsl_to_hlsl(vs120, (u32)strlen(vs120), GLSL_STAGE_VERTEX);
    CHECK(rvs.ok, "GLSL 120 VS compiles to HLSL");
    CHECK(rvs.hlsl.find("gl_ModelViewProjectionMatrix") != std::string::npos,
          "GLSL 120 VS emits gl_ModelViewProjectionMatrix");
    CHECK(rvs.hlsl.find("TEXCOORD0") != std::string::npos,
          "GLSL 120 VS maps gl_Vertex to TEXCOORD0");
    CHECK(rvs.cb0_bytes >= 64, "GLSL 120 VS cbuffer includes mat4 (64B)");

    const char* cs430 = R"(
      #version 430
      layout(local_size_x = 8, local_size_y = 4, local_size_z = 1) in;
      layout(rgba8, binding = 0) uniform image2D img_out;
      void main() {
        ivec2 p = ivec2(gl_GlobalInvocationID.xy);
        imageStore(img_out, p, vec4(1.0, 0.0, 0.0, 1.0));
      }
    )";
    glsl_compile_result rcs = glsl_to_hlsl(cs430, (u32)strlen(cs430), GLSL_STAGE_COMPUTE);
    CHECK(rcs.ok, "GLSL 430 CS compiles to HLSL");
    CHECK(rcs.local_size[0] == 8 && rcs.local_size[1] == 4,
          "GLSL 430 CS parses local_size_x/y");
    CHECK(rcs.hlsl.find("numthreads(8, 4, 1)") != std::string::npos,
          "GLSL 430 CS emits [numthreads(8, 4, 1)]");
    CHECK(rcs.hlsl.find("register(u0)") != std::string::npos,
          "GLSL 430 CS binds image2D at register(u0)");
  }

  // 2. Boot runtime & attach OpenGL observer hooks
  trt_backend be{linux_alloc, linux_protect, linux_release, linux_log, nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_gdi();
  trt_bridge_register_console_pack();

  trt_gl_hooks hk{};
  hk.clear = &ob_clear;
  hk.swap_buffers = &ob_swap;
  hk.compile_program = &ob_compile;
  hk.sync_buffer = &ob_sync_buf;
  hk.sync_texture = &ob_sync_tex;
  hk.sync_fbo = &ob_sync_fbo;
  hk.draw = &ob_draw;
  hk.dispatch_compute = &ob_dispatch;
  trt_gl_set_hooks(&hk);

  // 3. Direct bridge tests: WGL ARB + FBO + UBO + Instanced + Compute + SwapBuffers
  {
    using p_gpa = void*(TRT_GUEST_ABI*)(const char*);
    using p_mk = int(TRT_GUEST_ABI*)(void*, void*);
    using p_del = int(TRT_GUEST_ABI*)(void*);
    using p_cctx = void*(TRT_GUEST_ABI*)(void*, void*, const int*);
    using p_cpf = int(TRT_GUEST_ABI*)(void*, const int*, const float*, u32, int*, u32*);
    using p_ext = const char*(TRT_GUEST_ABI*)(void*);
    using p_swap = int(TRT_GUEST_ABI*)(void*);

    auto gpa = (p_gpa)resolve_gl("opengl32.dll", "wglGetProcAddress");
    auto mkcur = (p_mk)resolve_gl("opengl32.dll", "wglMakeCurrent");
    auto delctx = (p_del)resolve_gl("opengl32.dll", "wglDeleteContext");
    auto cctx_arb = (p_cctx)(gpa ? gpa("wglCreateContextAttribsARB") : nullptr);
    auto cpf_arb = (p_cpf)(gpa ? gpa("wglChoosePixelFormatARB") : nullptr);
    auto ext_arb = (p_ext)(gpa ? gpa("wglGetExtensionsStringARB") : nullptr);
    auto fn_swap = (p_swap)resolve_gl("gdi32.dll", "SwapBuffers");

    CHECK(cctx_arb && cpf_arb && ext_arb && fn_swap, "WGL ARB & SwapBuffers resolved");
    int fmt = 0; u32 nfmt = 0;
    CHECK(cpf_arb((void*)1, nullptr, nullptr, 1, &fmt, &nfmt) == 1 && fmt == 1 && nfmt == 1,
          "wglChoosePixelFormatARB picks format 1");
    void* ctx = cctx_arb((void*)1, nullptr, nullptr);
    CHECK(ctx && mkcur((void*)1, ctx) == 1, "wglCreateContextAttribsARB creates & activates");
    bool rejected = false;
    std::thread conflicting([&] { rejected = !mkcur((void*)1, ctx) && !delctx(ctx); });
    conflicting.join();
    CHECK(rejected, "A WGL context current on another thread cannot be bound or deleted");
    CHECK(mkcur(nullptr, nullptr), "WGL clears the current thread's context");
    bool transferred = false;
    std::thread owner([&] { transferred = mkcur((void*)1, ctx) != 0; });
    owner.join();
    CHECK(transferred && mkcur((void*)1, ctx), "WGL releases a worker's binding when it exits");
    CHECK(strstr(ext_arb((void*)1), "WGL_ARB_create_context") != nullptr,
          "WGL extensions list WGL_ARB_create_context");

    constexpr u32 texture_2d = 0x0DE1, texture_cube = 0x8513;
    constexpr u32 min_filter = 0x2801, wrap_s = 0x2802;
    constexpr int nearest = 0x2600, default_min = 0x2702;
    constexpr int repeat = 0x2901, clamp_to_edge = 0x812F;
    using p_get_tex = void(TRT_GUEST_ABI*)(u32, u32, int*);
    auto get_tex = (p_get_tex)resolve_gl("opengl32.dll", "glGetTexParameteriv");
    CHECK(get_tex, "glGetTexParameteriv resolves as a static OpenGL import");
    if (get_tex) {
      auto set_tex = (void(TRT_GUEST_ABI*)(u32, u32, int))gpa("glTexParameteri");
      auto bind_tex = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glBindTexture");
      auto active_tex = (void(TRT_GUEST_ABI*)(u32))gpa("glActiveTexture");
      auto gen_tex = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenTextures");
      auto delete_tex = (void(TRT_GUEST_ABI*)(int, const u32*))gpa("glDeleteTextures");
      auto get_error = (u32(TRT_GUEST_ABI*)())resolve_gl("opengl32.dll", "glGetError");
      int value = -1;
      get_tex(texture_2d, min_filter, &value);
      CHECK(value == default_min, "default texture has the GL minification filter");
      set_tex(texture_2d, wrap_s, clamp_to_edge);
      get_tex(texture_cube, wrap_s, &value);
      CHECK(value == repeat, "default texture parameters are isolated by target");
      get_tex(texture_2d, wrap_s, &value);
      CHECK(value == clamp_to_edge, "default texture parameter changes can be read");

      u32 name = 0;
      gen_tex(1, &name);
      bind_tex(texture_2d, name);
      set_tex(texture_2d, min_filter, nearest);
      get_tex(texture_2d, min_filter, &value);
      CHECK(value == nearest && get_error() == 0, "query reads the bound texture's sampler state");
      active_tex(0x84C1);
      get_tex(texture_2d, min_filter, &value);
      CHECK(value == default_min, "query follows the active texture unit");
      active_tex(0x84C0);
      get_tex(texture_2d, 0, &value);
      CHECK(value == default_min && get_error() == 0x0500,
            "invalid texture parameters set GL_INVALID_ENUM without writing output");
      get_tex(0x8515, min_filter, &value);
      CHECK(value == default_min && get_error() == 0x0500,
            "a cube face is not a valid texture parameter target");

      x86_context guest{};
      constexpr u32 stack = 0x20000, output = 0x20100;
      bool mapped = x86_mem_commit(&guest, stack, 4096) == 0;
      CHECK(mapped, "commit stack and output for the PE32 texture query");
      if (mapped) {
        guest.regs.esp = stack;
        x86_mem_write32(&guest, stack + 4, texture_2d);
        x86_mem_write32(&guest, stack + 8, min_filter);
        x86_mem_write32(&guest, stack + 12, output);
        x86_mem_write32(&guest, output + 4, 0x6507CAFE);
        int nargs = -1, cdecl_call = -1;
        x86_dispatch_import(&guest, -1, "opengl32.dll", "glGetTexParameteriv",
                            &nargs, &cdecl_call);
        CHECK(nargs == 3 && cdecl_call == 0 &&
              x86_mem_read32(&guest, output) == nearest &&
              x86_mem_read32(&guest, output + 4) == 0x6507CAFE,
              "PE32 query marshals the three stdcall arguments and one GLint output");
      }
      x86_mem_free(&guest);
      delete_tex(1, &name);
      get_tex(texture_2d, wrap_s, &value);
      CHECK(value == clamp_to_edge, "query returns to default state when the bound texture is deleted");
    }

    // Blameless fixed-function set: scalar light/material variants, texgen,
    // texenv and color material must resolve as static imports and run.
    {
      using p_u2f = void(TRT_GUEST_ABI*)(u32, float);
      using p_u2i = void(TRT_GUEST_ABI*)(u32, int);
      using p_u3f = void(TRT_GUEST_ABI*)(u32, u32, float);
      using p_u3i = void(TRT_GUEST_ABI*)(u32, u32, int);
      using p_u3fv = void(TRT_GUEST_ABI*)(u32, u32, const float*);
      using p_u2u = void(TRT_GUEST_ABI*)(u32, u32);
      auto light_f = (p_u3f)resolve_gl("opengl32.dll", "glLightf");
      auto lmodel_f = (p_u2f)resolve_gl("opengl32.dll", "glLightModelf");
      auto lmodel_i = (p_u2i)resolve_gl("opengl32.dll", "glLightModeli");
      auto material_f = (p_u3f)resolve_gl("opengl32.dll", "glMaterialf");
      auto texgen_i = (p_u3i)resolve_gl("opengl32.dll", "glTexGeni");
      auto texgen_fv = (p_u3fv)resolve_gl("opengl32.dll", "glTexGenfv");
      auto texenv_fv = (p_u3fv)resolve_gl("opengl32.dll", "glTexEnvfv");
      auto color_mat = (p_u2u)resolve_gl("opengl32.dll", "glColorMaterial");
      CHECK(light_f && lmodel_f && lmodel_i && material_f && texgen_i &&
            texgen_fv && texenv_fv && color_mat,
            "Blameless fixed-function imports resolve");
      if (light_f && lmodel_f && lmodel_i && material_f && texgen_i &&
          texgen_fv && texenv_fv && color_mat) {
        auto get_error = (u32(TRT_GUEST_ABI*)())resolve_gl("opengl32.dll", "glGetError");
        constexpr u32 light0 = 0x4000, spot_cutoff = 0x1206;
        constexpr u32 two_side = 0x0B52, front_and_back = 0x0408;
        constexpr u32 shininess = 0x1601, texgen_s = 0x2000;
        constexpr u32 texgen_mode = 0x2500, object_linear = 0x2401;
        constexpr u32 texture_env = 0x2300, texture_env_mode = 0x2200;
        constexpr u32 decal = 0x2101, ambient_and_diffuse = 0x1602;
        light_f(light0, spot_cutoff, 45.0f);
        lmodel_f(two_side, 1.0f);
        lmodel_i(two_side, 0);
        material_f(front_and_back, shininess, 12.0f);
        texgen_i(texgen_s, texgen_mode, (int)object_linear);
        const float plane[4] = {1.0f, 0.0f, 0.0f, 0.0f};
        texgen_fv(texgen_s, 0x2501, plane);  // GL_OBJECT_PLANE: accepted, untracked
        const float mode_v[1] = {(float)decal};
        texenv_fv(texture_env, texture_env_mode, mode_v);
        color_mat(front_and_back, ambient_and_diffuse);
        CHECK(get_error() == 0, "fixed-function setters run without GL errors");

        x86_context guest{};
        constexpr u32 stack = 0x20000, value = 0x20100;
        bool mapped = x86_mem_commit(&guest, stack, 4096) == 0;
        CHECK(mapped, "commit stack and value for the PE32 texenv call");
        if (mapped) {
          guest.regs.esp = stack;
          x86_mem_write32(&guest, stack + 4, texture_env);
          x86_mem_write32(&guest, stack + 8, texture_env_mode);
          x86_mem_write32(&guest, stack + 12, value);
          float mv = (float)0x2100;  // GL_MODULATE
          u32 bits = 0;
          memcpy(&bits, &mv, 4);
          x86_mem_write32(&guest, value, bits);
          x86_mem_write32(&guest, value + 4, 0x6507CAFE);
          int nargs = -1, cdecl_call = -1;
          x86_dispatch_import(&guest, -1, "opengl32.dll", "glTexEnvfv",
                              &nargs, &cdecl_call);
          CHECK(nargs == 3 && cdecl_call == 0 &&
                x86_mem_read32(&guest, value + 4) == 0x6507CAFE,
                "PE32 glTexEnvfv marshals the float pointer argument");
        }
        x86_mem_free(&guest);
      }
    }

    // Compute + FBO + Instanced test
    using p_gen = void(TRT_GUEST_ABI*)(int, u32*);
    using p_bind = void(TRT_GUEST_ABI*)(u32, u32);
    using p_fbtex = void(TRT_GUEST_ABI*)(u32, u32, u32, u32, int);
    using p_drawi = void(TRT_GUEST_ABI*)(u32, int, u32, const void*, int);
    using p_cs = u32(TRT_GUEST_ABI*)(u32);
    using p_shsrc = void(TRT_GUEST_ABI*)(u32, int, const char* const*, const int*);
    using p_voidu = void(TRT_GUEST_ABI*)(u32);
    using p_u2 = void(TRT_GUEST_ABI*)(u32, u32);
    using p_disp = void(TRT_GUEST_ABI*)(u32, u32, u32);

    auto gen_fbos = (p_gen)gpa("glGenFramebuffers");
    auto bind_fbo = (p_bind)gpa("glBindFramebuffer");
    auto fb_tex2d = (p_fbtex)gpa("glFramebufferTexture2D");
    auto draw_el_i = (p_drawi)gpa("glDrawElementsInstanced");
    auto cr_sh = (p_cs)gpa("glCreateShader");
    auto sh_src = (p_shsrc)gpa("glShaderSource");
    auto cmp_sh = (p_voidu)gpa("glCompileShader");
    auto cr_pr = (p_cs)resolve_gl("opengl32.dll", "glGetError");
    (void)cr_pr;
    auto mk_prog = (u32(TRT_GUEST_ABI*)(void))gpa("glCreateProgram");
    auto attach_sh = (p_u2)gpa("glAttachShader");
    auto link_pr = (p_voidu)gpa("glLinkProgram");
    auto use_pr = (p_voidu)gpa("glUseProgram");
    auto disp_cs = (p_disp)gpa("glDispatchCompute");

    // FBO setup + compute shader
    u32 fbo = 0; gen_fbos(1, &fbo);
    bind_fbo(0x8D40u, fbo);
    fb_tex2d(0x8D40u, 0x8CE0u, 0x0DE1u, 1u, 0);
    auto fn_clear = (void(TRT_GUEST_ABI*)(u32))resolve_gl("opengl32.dll", "glClear");
    if (fn_clear) fn_clear(0x4000u);
    CHECK(g_obs.fbo_syncs >= 1, "glBindFramebuffer + glFramebufferTexture2D syncs FBO");
    const char* cs_code = "#version 430\nlayout(local_size_x=4) in;\nvoid main() {}\n";
    u32 cs = cr_sh(0x91B9u);
    sh_src(cs, 1, &cs_code, nullptr);
    cmp_sh(cs);
    u32 pr = mk_prog();
    attach_sh(pr, cs);
    link_pr(pr);
    use_pr(pr);
    disp_cs(8, 2, 1);
    CHECK(g_obs.computes == 1 && g_obs.last_gx == 8 && g_obs.last_gy == 2,
          "glDispatchCompute routed through hooks");

    // Check glDrawElementsInstanced with client uint8 indices + GLSL 330 shader
    const char* vs_inst = "#version 330 core\nlayout(location=0) in vec2 p;\nvoid main(){ gl_Position=vec4(p,0,1); }\n";
    const char* ps_inst = "#version 330 core\nout vec4 c;\nvoid main(){ c=vec4(1); }\n";
    u32 ivs = cr_sh(0x8B31u), ips = cr_sh(0x8B30u), ipr = mk_prog();
    sh_src(ivs, 1, &vs_inst, nullptr); cmp_sh(ivs);
    sh_src(ips, 1, &ps_inst, nullptr); cmp_sh(ips);
    attach_sh(ipr, ivs); attach_sh(ipr, ips); link_pr(ipr); use_pr(ipr);
    const u8 idx8[3] = {0, 1, 2};
    draw_el_i(4, 3, 0x1401u /*GL_UNSIGNED_BYTE*/, idx8, 5);
    CHECK(g_obs.last_indexed == 1 && g_obs.last_inst == 5 && g_obs.last_count == 3,
          "glDrawElementsInstanced + UBYTE->UINT conversion works");

    // Check gdi32!SwapBuffers triggers WGL hook
    int prev_swaps = g_obs.swaps;
    fn_swap((void*)1);
    CHECK(g_obs.swaps == prev_swaps + 1, "gdi32!SwapBuffers fires gl hooks swap_buffers");

    // Check GL_ARB_timer_query & glGetQueryObjectui64v + GLSL 1.20 post-call swizzle (OpenSpindrift CRT/levels)
    auto gl_str = (const u8*(TRT_GUEST_ABI*)(u32))resolve_gl("opengl32.dll", "glGetString");
    auto get_sh_iv = (void(TRT_GUEST_ABI*)(u32, u32, int*))gpa("glGetShaderiv");
    auto get_pr_iv = (void(TRT_GUEST_ABI*)(u32, u32, int*))gpa("glGetProgramiv");
    const u8* exts = gl_str ? gl_str(0x1F03u /*GL_EXTENSIONS*/) : nullptr;
    CHECK(exts && strstr((const char*)exts, "GL_ARB_timer_query") != nullptr &&
              gpa("glGetQueryObjectui64v") != nullptr &&
              gpa("glGetQueryObjectui64vEXT") != nullptr,
          "GL_ARB_timer_query & glGetQueryObjectui64v procs resolve");

    const char* vs120 =
        "#version 120\n"
        "#define QUAD_PLACE ftransform()\n"
        "#define QUAD_UV gl_MultiTexCoord0.xy\n"
        "varying vec2 uv;\n"
        "void main(){ uv = QUAD_UV; gl_Position = QUAD_PLACE; }\n";
    const char* fs120 =
        "#version 120\n"
        "#define HP\n"
        "#define MP\n"
        "uniform sampler2D tex;\n"
        "uniform vec3 lv;\n"
        "const MP mat3 M = mat3(1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0);\n"
        "vec3 levels(vec3 t){ vec3 c = t * lv, n = floor(c + 0.5); return mix(c, n, step(abs(c - n), vec3(0.25))); }\n"
        "varying HP vec2 uv;\n"
        "void main(){ gl_FragColor = vec4(M * levels(texture2D(tex, uv).rgb), 1.0); }\n";
    u32 ovs = cr_sh(0x8B31u), ofs = cr_sh(0x8B30u), opr = mk_prog();
    sh_src(ovs, 1, &vs120, nullptr); cmp_sh(ovs);
    sh_src(ofs, 1, &fs120, nullptr); cmp_sh(ofs);
    attach_sh(opr, ovs); attach_sh(opr, ofs); link_pr(opr);
    int cs_ok = 0, ls_ok = 0;
    get_sh_iv(ofs, 0x8B81u /*GL_COMPILE_STATUS*/, &cs_ok);
    get_pr_iv(opr, 0x8B82u /*GL_LINK_STATUS*/, &ls_ok);
    CHECK(cs_ok == 1 && ls_ok == 1,
          "GLSL 1.20 ftransform + mat3(9) + texture2D().rgb swizzle compiles without stall");

    // Verify GL_ARB_shader_objects handle namespace & queries + FBO attachment query
    auto cr_sh_arb = (u32(TRT_GUEST_ABI*)(u32))gpa("glCreateShaderObjectARB");
    auto mk_pr_arb = (u32(TRT_GUEST_ABI*)(void))gpa("glCreateProgramObjectARB");
    auto get_obj_iv = (void(TRT_GUEST_ABI*)(u32, u32, int*))gpa("glGetObjectParameterivARB");
    auto get_log_arb = (void(TRT_GUEST_ABI*)(u32, int, int*, char*))gpa("glGetInfoLogARB");
    auto del_obj_arb = (void(TRT_GUEST_ABI*)(u32))gpa("glDeleteObjectARB");
    auto get_fbo_att = (void(TRT_GUEST_ABI*)(u32, u32, u32, int*))gpa("glGetFramebufferAttachmentParameteriv");
    CHECK(cr_sh_arb && mk_pr_arb && get_obj_iv && get_log_arb && del_obj_arb && get_fbo_att &&
              gpa("glDebugMessageCallbackARB") != nullptr,
          "GL_ARB_shader_objects + FBO attachment procs resolve");
    u32 ash = cr_sh_arb(0x8B30u), apr = mk_pr_arb();
    CHECK(ash != 0 && apr != 0 && ash != apr,
          "ARB shader & program handles share unique ID namespace");
    sh_src(ash, 1, &fs120, nullptr); cmp_sh(ash);
    int arb_ok = 0, att_type = 0, att_name = 0;
    get_obj_iv(ash, 0x8B81u, &arb_ok);
    CHECK(arb_ok == 1, "glGetObjectParameterivARB reads shader COMPILE_STATUS");
    get_fbo_att(0x8D40u, 0x8CE0u, 0x8CD0u, &att_type);
    get_fbo_att(0x8D40u, 0x8CE0u, 0x8CD1u, &att_name);
    CHECK(att_type == 0x1702 && att_name == 1,
          "glGetFramebufferAttachmentParameteriv reports bound texture");
    del_obj_arb(apr);
    del_obj_arb(ash);

    // Legacy OpenGL 1.x entry points (WEBFISHING / SimCity 4)
    {
      const char* legacy_names[] = {
        "glColor3b", "glColor3bv", "glColor3d", "glColor3dv",
        "glColor3i", "glColor3iv", "glColor3s", "glColor3sv",
        "glColor3ubv", "glColor3ui", "glColor3uiv", "glColor3us", "glColor3usv",
        "glColor4b", "glColor4bv", "glColor4d", "glColor4dv",
        "glColor4i", "glColor4iv", "glColor4s", "glColor4sv",
        "glColor4ui", "glColor4uiv", "glColor4us", "glColor4usv",
        "glNormal3b", "glNormal3bv", "glNormal3d", "glNormal3dv",
        "glNormal3i", "glNormal3iv", "glNormal3s", "glNormal3sv",
        "glIndexd", "glIndexdv", "glIndexf", "glIndexfv",
        "glIndexi", "glIndexiv", "glIndexs", "glIndexsv",
        "glEdgeFlag", "glEdgeFlagv", "glRasterPos2d", "glRasterPos2dv",
        "glRasterPos2f", "glRasterPos2fv", "glRasterPos2i", "glRasterPos2iv",
        "glRasterPos2s", "glRasterPos2sv", "glRasterPos3d", "glRasterPos3dv",
        "glRasterPos3f", "glRasterPos3fv", "glRasterPos3i", "glRasterPos3iv",
        "glRasterPos3s", "glRasterPos3sv", "glRasterPos4d", "glRasterPos4dv",
        "glRasterPos4f", "glRasterPos4fv", "glRasterPos4i", "glRasterPos4iv",
        "glRasterPos4s", "glRasterPos4sv", "glBitmap",
        "glLogicOp", "glFogCoordf", "glFogCoordfv", "glFogCoordd", "glFogCoorddv",
        "glPointParameterf", "glPointParameterfv", "glPointParameteri", "glPointParameteriv",
        "glLoadTransposeMatrixf", "glLoadTransposeMatrixd",
        "glMultTransposeMatrixf", "glMultTransposeMatrixd",
        "glMultiTexCoord4f", "glMultiTexCoord4fv", "glMultiTexCoord4d", "glMultiTexCoord4dv",
        "glMultiTexCoord4i", "glMultiTexCoord4iv", "glMultiTexCoord4s", "glMultiTexCoord4sv",
        "glGetTexParameterfv", "glGetTexLevelParameterfv",
        "glAreTexturesResident", "glPrioritizeTextures",
      };
      bool all_ok = true;
      for (const char* nm : legacy_names) {
        if (!gpa(nm)) { all_ok = false; break; }
      }
      CHECK(all_ok, "legacy GL 1.x entry points resolve via wglGetProcAddress");

      using p_gentex = void (TRT_GUEST_ABI*)(u32, u32*);
      using p_bindtex = void (TRT_GUEST_ABI*)(u32, u32);
      using p_texpi = void (TRT_GUEST_ABI*)(u32, u32, int);
      using p_gettexpfv = void (TRT_GUEST_ABI*)(u32, u32, float*);
      using p_gettexlpfv = void (TRT_GUEST_ABI*)(u32, int, u32, float*);
      using p_ares = u32 (TRT_GUEST_ABI*)(u32, const u32*, u8*);
      using p_prio = void (TRT_GUEST_ABI*)(u32, const u32*, const float*);
      using p_c3b = void (TRT_GUEST_ABI*)(int8_t, int8_t, int8_t);
      using p_c4d = void (TRT_GUEST_ABI*)(double, double, double, double);
      using p_n3s = void (TRT_GUEST_ABI*)(i16, i16, i16);
      using p_idxf = void (TRT_GUEST_ABI*)(float);
      using p_ef = void (TRT_GUEST_ABI*)(u8);
      using p_rp2d = void (TRT_GUEST_ABI*)(double, double);
      using p_bmp = void (TRT_GUEST_ABI*)(u32, u32, float, float, float, float, const u8*);
      using p_lop = void (TRT_GUEST_ABI*)(u32);
      using p_fogf = void (TRT_GUEST_ABI*)(float);
      using p_ppf = void (TRT_GUEST_ABI*)(u32, float);
      using p_ltmf = void (TRT_GUEST_ABI*)(const float*);
      using p_mtc4sv = void (TRT_GUEST_ABI*)(u32, const i16*);

      auto gentex = (p_gentex)gpa("glGenTextures");
      auto bindtex = (p_bindtex)gpa("glBindTexture");
      auto texpi = (p_texpi)gpa("glTexParameteri");
      auto gettexpfv = (p_gettexpfv)gpa("glGetTexParameterfv");
      auto gettexlpfv = (p_gettexlpfv)gpa("glGetTexLevelParameterfv");
      auto ares = (p_ares)gpa("glAreTexturesResident");
      auto prio = (p_prio)gpa("glPrioritizeTextures");

      ((p_c3b)gpa("glColor3b"))(10, 20, 30);
      ((p_c4d)gpa("glColor4d"))(0.1, 0.2, 0.3, 1.0);
      ((p_n3s)gpa("glNormal3s"))(0, 0, 32767);
      ((p_idxf)gpa("glIndexf"))(1.0f);
      ((p_ef)gpa("glEdgeFlag"))(1);
      {
        using Query = void (TRT_GUEST_ABI*)(u32, double*);
        using Viewport = void (TRT_GUEST_ABI*)(int,int,int,int);
        using MatrixMode = void (TRT_GUEST_ABI*)(u32);
        using Identity = void (TRT_GUEST_ABI*)();
        using Translate = void (TRT_GUEST_ABI*)(float,float,float);
        auto get = (Query)gpa("glGetDoublev");
        auto viewport = (Viewport)gpa("glViewport");
        auto matrix = (MatrixMode)gpa("glMatrixMode");
        auto identity = (Identity)gpa("glLoadIdentity");
        auto position = (p_rp2d)gpa("glRasterPos2d");
        viewport(10, 20, 80, 40);
        double vec[17]{};
        vec[4] = 791.;
        get(0x0ba2, vec);
        bool vectors = vec[0] == 10 && vec[1] == 20 && vec[2] == 80 && vec[3] == 40;
        CHECK(vectors && vec[4] == 791., "double viewport query writes exactly four components");
        if (vectors) {
          matrix(0x1701); identity();
          matrix(0x1700); identity();
          ((Translate)gpa("glTranslatef"))(.5f, 0.f, 0.f);
          vec[16] = 712.;
          get(0x0ba6, vec);
          CHECK(vec[0] == 1 && vec[12] == .5 && vec[15] == 1 && vec[16] == 712.,
                "double modelview query returns all sixteen matrix components");
          position(0, 0);
          get(0x0b07, vec);
          CHECK(vec[0] == 70 && vec[1] == 40 && vec[2] == .5 && vec[3] == 1,
                "raster position is transformed and mapped to window coordinates");
          ((p_bmp)gpa("glBitmap"))(0, 0, 0, 0, 2, 3, nullptr);
          get(0x0b07, vec);
          CHECK(vec[0] == 72 && vec[1] == 43, "bitmap advances valid raster position");
          position(3, 0);
          get(0x0b08, vec);
          CHECK(vec[0] == 0, "homogeneous clipping invalidates raster position");
          position(-.5, 0);
          get(0x0b08, vec);
          CHECK(vec[0] == 1, "an in-bounds position restores raster validity");
          get(0x821b, vec);
          CHECK(vec[0] == 4, "typed scalar GL query completes with current context");
          identity();
        }
        viewport(0, 0, 1280, 720);
      }
      ((p_rp2d)gpa("glRasterPos2d"))(0.0, 0.0);
      using p_rp2f = void (TRT_GUEST_ABI*)(float, float);
      using p_rp2dv = void (TRT_GUEST_ABI*)(const double*);
      using p_rp3d = void (TRT_GUEST_ABI*)(double, double, double);
      using p_rp4f = void (TRT_GUEST_ABI*)(float, float, float, float);
      using p_rp4iv = void (TRT_GUEST_ABI*)(const i32*);
      ((p_rp2f)gpa("glRasterPos2f"))(1.0f, 2.0f);
      double rp2[2] = {3.0, 4.0};
      ((p_rp2dv)gpa("glRasterPos2dv"))(rp2);
      ((p_rp3d)gpa("glRasterPos3d"))(1.0, 2.0, 3.0);
      ((p_rp4f)gpa("glRasterPos4f"))(1.0f, 2.0f, 3.0f, 1.0f);
      i32 rp4i[4] = {1, 2, 3, 1};
      ((p_rp4iv)gpa("glRasterPos4iv"))(rp4i);
      ((p_bmp)gpa("glBitmap"))(0, 0, 0.0f, 0.0f, 1.0f, 2.0f, nullptr);
      ((p_lop)gpa("glLogicOp"))(0x1503);
      ((p_fogf)gpa("glFogCoordf"))(0.5f);
      ((p_ppf)gpa("glPointParameterf"))(0x8126u, 1.0f);
      float id4[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
      ((p_ltmf)gpa("glLoadTransposeMatrixf"))(id4);
      i16 tc4[4] = {0, 0, 0, 32767};
      ((p_mtc4sv)gpa("glMultiTexCoord4sv"))(0x84C0u, tc4);

      constexpr u32 texture_2d = 0x0DE1u;
      constexpr u32 min_filter = 0x2801u;
      constexpr int nearest = 0x2600;
      u32 tid = 0;
      gentex(1, &tid);
      u8 res = 0;
      u32 all_res = ares(1, &tid, &res);
      CHECK(all_res == 1 && res == 1, "glAreTexturesResident reports generated texture resident");
      float pr = 0.5f;
      prio(1, &tid, &pr);

      bindtex(texture_2d, tid);
      texpi(texture_2d, min_filter, nearest);
      float minf_out = 0.0f;
      gettexpfv(texture_2d, min_filter, &minf_out);
      CHECK(minf_out == (float)nearest, "glGetTexParameterfv returns GL_NEAREST");
      float w_out = -1.0f;
      gettexlpfv(texture_2d, 0, 0x1000u, &w_out);
      CHECK(w_out >= 0.0f, "glGetTexLevelParameterfv returns width");
    }

    mkcur(nullptr, nullptr);
    delctx(ctx);
  }

  // 4. Boot REAL PE64 guest (guest_opengl.exe)
  g_obs = {};
  size_t sz = 0;
  u8* file = read_file_bytes(argv[1], &sz);
  CHECK(file != nullptr, "read guest_opengl.exe");
  if (file) {
    trt_resolver rs{};
    trt_resolver_default(&rs);
    trt_image* img = nullptr;
    CHECK(trt_map_pe(&be, &rs, file, sz, &img) == TRT_OK, "trt_map_pe(guest_opengl.exe) OK");
    CHECK(trt_seal_image(&be, img) == TRT_OK, "trt_seal_image(guest_opengl.exe) OK");
    u64 bits = win64_call(img->base + img->entry_rva, 0, 0, 0);
    printf("  guest_opengl_main returned 0x%llx (compiles=%d draws=%d swaps=%d)\n",
           (unsigned long long)bits, g_obs.compiles, g_obs.draws, g_obs.swaps);
    CHECK((bits & 0xFFu) == 0xFFu, "guest_opengl_main passed all 8 bit checks (0xFF)");
    CHECK(g_obs.clears == 1 && g_obs.last_clear_mask == 3u, "PE64 guest clear COLOR|DEPTH");
    CHECK(g_obs.tex_syncs >= 1 && g_obs.last_tex_w == 2 && g_obs.last_tex_h == 2,
          "PE64 guest 2x2 RGBA texture uploaded");
    CHECK(g_obs.bgra_syncs >= 1,
          "PE64 guest GL_BGRA texture uploaded");
    CHECK(g_obs.bgra_px[0] == 0xFF && g_obs.bgra_px[1] == 0x00 &&
              g_obs.bgra_px[2] == 0x00 && g_obs.bgra_px[3] == 0xFF,
          "GL_BGRA upload keeps blue as blue (was red: 00 00 FF FF)");
    CHECK(g_obs.compiles >= 2, "PE64 guest compiled FF + GLSL 330 core shaders");
    CHECK(g_obs.draws == 2, "PE64 guest emitted FF GL_QUADS + GLSL 330 core VBO draw");
    CHECK(g_obs.swaps == 1, "PE64 guest SwapBuffers presented");
    trt_unmap(&be, img);
    free(file);
  }

  trt_gl_set_hooks(nullptr);
  printf("test_opengl: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
