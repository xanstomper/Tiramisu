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
  u32 last_tex_bytes = 0;
  u32 last_upload_x = 0, last_upload_y = 0;
  u32 last_upload_w = 0, last_upload_h = 0;
  u32 last_tex_depth = 0;
  u32 last_tex_layer = 0;
  u32 tex_layers[8] = {};
  int fbo_syncs = 0;
  int read_px_calls = 0;
  u32 last_read_fbo = 0;
  int draws = 0;
  u32 last_prim = 0;
  u32 last_count = 0;
  u32 last_inst = 0;
  u8 last_indexed = 0;
  std::vector<u8> last_ps_cb0;
  int computes = 0;
  u32 last_gx = 0, last_gy = 0, last_gz = 0;
  // Clear-buffer value capture (glClearBufferfv/fi).
  float last_clear_rgba[4] = {};
  float last_clear_depth = 0.0f;
  int last_clear_stencil = 0;
  // DSA draw capture: the attrib records the draw hook actually received.
  u32 last_attrib_count = 0;
  u32 last_ibo = 0;
  struct { u32 location, vbo, offset, stride, components; } last_attribs[4] = {};
};

gl_obs g_obs;

void ob_clear(u32 mask, const float* rgba, float depth, int stencil, void*) {
  g_obs.clears++;
  g_obs.last_clear_mask = mask;
  if (rgba) memcpy(g_obs.last_clear_rgba, rgba, sizeof(g_obs.last_clear_rgba));
  g_obs.last_clear_depth = depth;
  g_obs.last_clear_stencil = stencil;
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
                u32, u32 layer, u32, void*) {
  g_obs.tex_syncs++;
  if (d) {
    g_obs.last_tex_w = d->w;
    g_obs.last_tex_h = d->h;
    g_obs.last_tex_fmt = d->fmt;
    g_obs.last_tex_bytes = bytes;
    g_obs.last_tex_depth = d->depth;
    g_obs.last_tex_layer = layer;
    if (layer < 8) g_obs.tex_layers[layer] = bytes;
    g_obs.last_upload_x = d->upload_x;
    g_obs.last_upload_y = d->upload_y;
    g_obs.last_upload_w = d->upload_w;
    g_obs.last_upload_h = d->upload_h;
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
  g_obs.last_attrib_count = cmd->attrib_count;
  g_obs.last_ibo = cmd->ibo_gl;
  for (u32 i = 0; i < cmd->attrib_count && i < 4; ++i) {
    if (!cmd->attribs) break;
    g_obs.last_attribs[i] = {cmd->attribs[i].location,
                             cmd->attribs[i].vbo_gl,
                             cmd->attribs[i].offset,
                             cmd->attribs[i].stride,
                             cmd->attribs[i].components};
  }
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
  static u8 blit_bytes[12]{};
  static int writes = 0;
  hk.read_pixels = [](u32 fbo, int x, int y, int w, int h, void* pixels, void*) {
    g_obs.read_px_calls++;
    g_obs.last_read_fbo = fbo;
    if (x != 7 || y != 5 || w != 2 || h != 1) return false;
    const u8 pair[]{10,20,30,255, 90,80,70,255};
    memcpy(pixels, pair, sizeof(pair));
    return true;
  };
  hk.write_pixels = [](u32, int x, int y, int w, int h, const void* pixels, void*) {
    if (x != 3 || y != 2 || w != 3 || h != 1) return false;
    memcpy(blit_bytes, pixels, sizeof(blit_bytes));
    ++writes;
    return true;
  };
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

    {
      auto render=(i32(TRT_GUEST_ABI*)(u32))gpa("glRenderMode");
      auto select=(void(TRT_GUEST_ABI*)(i32,u32*))gpa("glSelectBuffer");
      auto feedback=(void(TRT_GUEST_ABI*)(i32,u32,float*))gpa("glFeedbackBuffer");
      auto pass=(void(TRT_GUEST_ABI*)(float))gpa("glPassThrough");
      auto init=(void(TRT_GUEST_ABI*)())gpa("glInitNames");
      auto push=(void(TRT_GUEST_ABI*)(u32))gpa("glPushName");
      auto load=(void(TRT_GUEST_ABI*)(u32))gpa("glLoadName");
      auto pop=(void(TRT_GUEST_ABI*)())gpa("glPopName");
      auto begin=(void(TRT_GUEST_ABI*)(u32))gpa("glBegin");
      auto end=(void(TRT_GUEST_ABI*)())gpa("glEnd");
      auto point=(void(TRT_GUEST_ABI*)(float,float,float))gpa("glVertex3f");
      auto error=(u32(TRT_GUEST_ABI*)())gpa("glGetError");
      const bool ok=render&&select&&feedback&&pass&&init&&push&&load&&pop&&begin&&end&&point&&error;
      CHECK(ok,"legacy feedback and selection procedures");
      if (ok) {
        u32 hits[9]={}; hits[8]=0xabcdef;
        select(8,hits);
        render(0x1c02); init(); push(57);
        begin(0); point(0,0,-1); point(0,0,1); end();
        load(99); begin(0); point(2,0,0); end(); pop();
        CHECK(render(0x1c00)==1 && hits[0]==1 && !hits[1] && hits[2]==UINT32_MAX &&
              hits[3]==57 && hits[8]==0xabcdef,"clipped point excluded, name and depth range retained");
        select(3,hits); render(0x1c02); push(77);
        begin(0); point(0,0,0); end();
        CHECK(render(0x1c00)==-1 && hits[3]==57,"short selection buffer signals overflow");
        float buf[6]={};
        feedback(5,0x600,buf); render(0x1c01);
        pass(4.5f); begin(0); point(-1,-1,0); end();
        CHECK(render(0x1c00)==5 && buf[0]==0x700 && buf[1]==4.5f &&
              buf[2]==0x701 && !buf[3] && !buf[4] && !buf[5],"feedback emits token and window coordinates");
        feedback(0,0x600,nullptr); select(0,nullptr);
        render(0x1c02);
        CHECK(error()==0x502 && !error(),"selection requires a buffer and error clears on read");
        auto set=(void(TRT_GUEST_ABI*)(u32,const double*))gpa("glClipPlane");
        auto get=(void(TRT_GUEST_ABI*)(u32,double*))gpa("glGetClipPlane");
        double eq[]={0,1,0,-2},back[4]{};
        if (set && get) { set(0x3000,eq); get(0x3000,back); }
        CHECK(!memcmp(eq,back,sizeof(eq)),"eye plane round trip under identity");
      }
    }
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

      // Sampler completeness: full texture + sampler-object state.
      {
        auto set_texf = (void(TRT_GUEST_ABI*)(u32, u32, float))gpa("glTexParameterf");
        auto set_texfv = (void(TRT_GUEST_ABI*)(u32, u32, const float*))gpa("glTexParameterfv");
        auto get_texfv = (void(TRT_GUEST_ABI*)(u32, u32, float*))gpa("glGetTexParameterfv");
        auto gen_samp = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenSamplers");
        auto bind_samp = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glBindSampler");
        auto samp_i = (void(TRT_GUEST_ABI*)(u32, u32, int))gpa("glSamplerParameteri");
        auto samp_f = (void(TRT_GUEST_ABI*)(u32, u32, float))gpa("glSamplerParameterf");
        auto samp_fv = (void(TRT_GUEST_ABI*)(u32, u32, const float*))gpa("glSamplerParameterfv");
        auto get_samp_i = (void(TRT_GUEST_ABI*)(u32, u32, int*))gpa("glGetSamplerParameteriv");
        auto get_samp_f = (void(TRT_GUEST_ABI*)(u32, u32, float*))gpa("glGetSamplerParameterfv");
        auto is_samp = (u8(TRT_GUEST_ABI*)(u32))gpa("glIsSampler");
        auto get_int = (void(TRT_GUEST_ABI*)(u32, int*))gpa("glGetIntegerv");
        CHECK(set_texf && set_texfv && get_texfv && gen_samp && bind_samp &&
                  samp_i && samp_f && samp_fv && get_samp_i && get_samp_f &&
                  is_samp && get_int,
              "sampler parameter procs resolve");
        if (set_texf && gen_samp && samp_i && get_samp_i) {
          u32 tname = 0;
          gen_tex(1, &tname);
          bind_tex(texture_2d, tname);
          set_tex(texture_2d, 0x884C, 0x884E);  // COMPARE_MODE=REF_TO_TEXTURE
          set_tex(texture_2d, 0x884D, 0x0204);  // COMPARE_FUNC=GREATER
          set_texf(texture_2d, 0x84FE, 8.0f);   // MAX_ANISOTROPY
          set_texf(texture_2d, 0x8501, -1.5f);  // LOD_BIAS
          set_tex(texture_2d, 0x2803, 0x812D);  // WRAP_T=CLAMP_TO_BORDER
          const float border[4] = {0.25f, 0.5f, 0.75f, 1.0f};
          set_texfv(texture_2d, 0x1004, border);  // BORDER_COLOR
          int iv = 0;
          get_tex(texture_2d, 0x884D, &iv);
          CHECK(iv == 0x0204, "texture COMPARE_FUNC round-trips (not fixed LEQUAL)");
          float fv = 0;
          get_texfv(texture_2d, 0x84FE, &fv);
          CHECK(fv == 8.0f, "texture MAX_ANISOTROPY round-trips");
          get_texfv(texture_2d, 0x8501, &fv);
          CHECK(fv == -1.5f, "texture LOD_BIAS round-trips");
          float bc[4] = {};
          get_texfv(texture_2d, 0x1004, bc);
          CHECK(bc[0] == 0.25f && bc[1] == 0.5f && bc[2] == 0.75f && bc[3] == 1.0f,
                "texture BORDER_COLOR float round-trips");
          set_tex(texture_2d, 0x884D, 0x9999);
          CHECK(get_error() == 0x0500, "invalid COMPARE_FUNC -> GL_INVALID_ENUM");
          get_tex(texture_2d, 0x884D, &iv);
          CHECK(iv == 0x0204, "invalid COMPARE_FUNC leaves state unchanged");

          u32 sid = 0;
          gen_samp(1, &sid);
          CHECK(sid != 0 && is_samp(sid) == 1, "glGenSamplers + glIsSampler");
          samp_i(sid, min_filter, 0x2703);       // LINEAR_MIPMAP_LINEAR
          samp_i(sid, 0x2802, 0x8370);           // WRAP_S=MIRRORED_REPEAT
          samp_i(sid, 0x8072, 0x812F);           // WRAP_R=CLAMP_TO_EDGE
          samp_f(sid, 0x84FE, 4.0f);             // MAX_ANISOTROPY
          samp_f(sid, 0x813A, 1.0f);             // MIN_LOD
          samp_f(sid, 0x813B, 5.0f);             // MAX_LOD
          samp_i(sid, 0x884C, 0x884E);           // COMPARE_MODE
          samp_i(sid, 0x884D, 0x0201);           // COMPARE_FUNC=LESS
          const float sborder[4] = {1.0f, 0.0f, 0.0f, 1.0f};
          samp_fv(sid, 0x1004, sborder);
          get_samp_i(sid, 0x8072, &iv);
          CHECK(iv == 0x812F, "sampler object WRAP_R round-trips");
          get_samp_i(sid, 0x884D, &iv);
          CHECK(iv == 0x0201, "sampler object COMPARE_FUNC round-trips");
          get_samp_f(sid, 0x84FE, &fv);
          CHECK(fv == 4.0f, "sampler object MAX_ANISOTROPY round-trips");
          get_samp_f(sid, 0x813B, &fv);
          CHECK(fv == 5.0f, "sampler object MAX_LOD round-trips");
          float sbc[4] = {};
          get_samp_f(sid, 0x1004, sbc);
          CHECK(sbc[0] == 1.0f && sbc[3] == 1.0f,
                "sampler object BORDER_COLOR round-trips");
          samp_i(sid, 0x813C, 2);  // BASE_LEVEL: texture-only
          CHECK(get_error() == 0x0500,
                "sampler object BASE_LEVEL -> GL_INVALID_ENUM");
          bind_samp(0, sid);
          bind_samp(0, 0);
          int max_aniso = 0;
          get_int(0x84FF, &max_aniso);  // MAX_TEXTURE_MAX_ANISOTROPY_EXT
          CHECK(max_aniso == 16, "MAX_TEXTURE_MAX_ANISOTROPY_EXT=16");
          delete_tex(1, &tname);
        }
      }
    }

    // glTexImage3D (issue #31): Godot 3 looked the name up through
    // wglGetProcAddress, got NULL and called it -> pc=0. The name must
    // resolve to a real implementation, allocate a volume, and upload each
    // slice at its own z. Core names the bridge lacks resolve to a named
    // stub; vendor extensions still answer NULL so probing stays honest.
    {
      auto get_error = (u32(TRT_GUEST_ABI*)())resolve_gl("opengl32.dll", "glGetError");
      auto gen_tex = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenTextures");
      auto bind_tex = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glBindTexture");
      auto del_tex = (void(TRT_GUEST_ABI*)(int, const u32*))gpa("glDeleteTextures");
      using p_img3 = void(TRT_GUEST_ABI*)(u32, int, int, int, int, int, int,
                                         u32, u32, const void*);
      auto img3 = (p_img3)gpa("glTexImage3D");
      CHECK(img3 != nullptr,
            "glTexImage3D resolves (Godot 3 called NULL at pc=0, issue #31)");
      CHECK(resolve_gl("opengl32.dll", "glTexImage3D") != nullptr,
            "glTexImage3D is a static opengl32 import too");
      constexpr u32 texture_3d = 0x806F;
      constexpr u32 rgba8 = 0x1908, ubyte = 0x1401;
      u32 name = 0;
      gen_tex(1, &name);
      bind_tex(texture_3d, name);
      u8 volume[2 * 2 * 2 * 4];
      for (int z = 0; z < 2; ++z)
        for (int i = 0; i < 4; ++i) {
          volume[(z * 4 + i) * 4 + 0] = (u8)(z ? 10 : 200);
          volume[(z * 4 + i) * 4 + 1] = (u8)(z ? 20 : 100);
          volume[(z * 4 + i) * 4 + 2] = (u8)(z ? 30 : 50);
          volume[(z * 4 + i) * 4 + 3] = 255;
        }
      g_obs.tex_layers[0] = g_obs.tex_layers[1] = 0;
      img3(texture_3d, 0, (int)rgba8, 2, 2, 2, 0, rgba8, ubyte, volume);
      CHECK(g_obs.last_tex_depth == 2,
            "glTexImage3D allocates the volume with its real depth");
      CHECK(g_obs.tex_layers[0] == 16 && g_obs.tex_layers[1] == 16,
            "glTexImage3D uploads every slice (z=0 and z=1)");
      CHECK(get_error() == 0, "glTexImage3D leaves no GL error");
      del_tex(1, &name);

      // Named stubs: a core name the bridge does not implement must resolve
      // and report, not return NULL into the guest's call site.
      void* stub = gpa("glBeginQueryIndexed");
      CHECK(stub != nullptr,
            "an unimplemented GL core entry point resolves to a named stub");
      CHECK(gpa("glBindMultiTextureEXT") == nullptr,
            "a vendor extension still answers NULL (honest absence)");
      if (stub) {
        ((u64(TRT_GUEST_ABI*)())stub)();
        CHECK(get_error() == 0x0502,
              "the stub sets GL_INVALID_OPERATION instead of jumping to 0");
      }
    }

    // Godot 3.5 / Godot 4 GL-compat: the rest of the startup export surface
    // (3D textures, DSA vertex arrays, UBO block queries, clear/copy buffer,
    // primitive state, sync fences, limits) resolves and does real work.
    {
      auto get_error = (u32(TRT_GUEST_ABI*)())gpa("glGetError");
      if (!get_error) return 2;
      static const char* kGodotGlNames[] = {
          "glTexImage3D", "glTexSubImage3D", "glCopyTexSubImage3D",
          "glCompressedTexImage3D", "glCompressedTexSubImage3D",
          "glTexStorage1D", "glTexStorage3D", "glGetCompressedTexImage",
          "glDrawRangeElements", "glDrawElementsBaseVertex",
          "glPrimitiveRestartIndex", "glProvokingVertex",
          "glGenVertexArrays", "glBindVertexArray", "glDeleteVertexArrays",
          "glVertexArrayVertexBuffer", "glVertexArrayElementBuffer",
          "glVertexArrayAttribFormat", "glVertexArrayAttribIFormat",
          "glVertexArrayAttribLFormat", "glVertexArrayAttribBinding",
          "glVertexArrayBindingDivisor",
          "glVertexArrayEnableVertexAttribArray",
          "glVertexArrayDisableVertexAttribArray",
          "glVertexArrayVertexAttribOffset", "glVertexArrayVertexAttribIOffset",
          "glGetUniformBlockIndex", "glUniformBlockBinding",
          "glGetActiveUniformBlockiv", "glGetActiveUniformBlockName",
          "glBindBufferBase", "glBindBufferRange",
          "glMapBufferRange", "glUnmapBuffer",
          "glFenceSync", "glClientWaitSync", "glDeleteSync",
          "glDebugMessageCallback", "glDebugMessageControl", "glGetStringi",
          "glInvalidateFramebuffer", "glRenderbufferStorageMultisample",
          "glClearBufferfv", "glCopyBufferSubData", "glGetShaderSource",
          "glTransformFeedbackVaryings",
      };
      int missing_exports = 0;
      for (const char* n : kGodotGlNames) {
        if (gpa(n) == nullptr) {
          ++missing_exports;
          fprintf(stderr, "FAIL: export %s is NULL\n", n);
        }
      }
      CHECK(missing_exports == 0,
            "Godot 3.5/4 GL-compat export surface has no NULL names");

      auto gen_i = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenTextures");
      auto bind_t = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glBindTexture");
      auto gen_b = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenBuffers");
      auto bind_b = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glBindBuffer");
      auto buf_data = (void(TRT_GUEST_ABI*)(u32, i64, const void*, u32))gpa("glBufferData");
      auto gen_va = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenVertexArrays");
      auto bind_va = (void(TRT_GUEST_ABI*)(u32))gpa("glBindVertexArray");
      auto va_fmt = (void(TRT_GUEST_ABI*)(u32, u32, int, u32, u8, u32))gpa("glVertexArrayAttribFormat");
      auto va_bind = (void(TRT_GUEST_ABI*)(u32, u32, u32))gpa("glVertexArrayAttribBinding");
      auto va_vbuf = (void(TRT_GUEST_ABI*)(u32, u32, u32, i64, int))gpa("glVertexArrayVertexBuffer");
      auto va_div = (void(TRT_GUEST_ABI*)(u32, u32, u32))gpa("glVertexArrayBindingDivisor");
      auto va_ebo = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glVertexArrayElementBuffer");
      auto va_en = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glVertexArrayEnableVertexAttribArray");
      auto va_off = (void(TRT_GUEST_ABI*)(u32, u32, u32, int, u32, u8, int, i64))gpa("glVertexArrayVertexAttribOffset");
      auto draw_el = (void(TRT_GUEST_ABI*)(u32, int, u32, const void*))gpa("glDrawElements");
      auto mk_sh = (u32(TRT_GUEST_ABI*)(u32))gpa("glCreateShader");
      auto sh_src = (void(TRT_GUEST_ABI*)(u32, int, const char* const*, const int*))gpa("glShaderSource");
      auto cmp_sh = (void(TRT_GUEST_ABI*)(u32))gpa("glCompileShader");
      auto mk_pr = (u32(TRT_GUEST_ABI*)())gpa("glCreateProgram");
      auto att_sh = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glAttachShader");
      auto lnk_pr = (void(TRT_GUEST_ABI*)(u32))gpa("glLinkProgram");
      auto use_pr = (void(TRT_GUEST_ABI*)(u32))gpa("glUseProgram");
      auto get_pr = (void(TRT_GUEST_ABI*)(u32, u32, int*))gpa("glGetProgramiv");
      auto attr_loc = (int(TRT_GUEST_ABI*)(u32, const char*))gpa("glGetAttribLocation");
      auto sh_source = (void(TRT_GUEST_ABI*)(u32, int, int*, char*))gpa("glGetShaderSource");
      CHECK(gen_i && bind_t && gen_b && bind_b && buf_data && gen_va && bind_va &&
                va_fmt && va_bind && va_vbuf && va_div && va_ebo && va_en && va_off &&
                draw_el && mk_sh && sh_src && cmp_sh && mk_pr && att_sh && lnk_pr &&
                use_pr && get_pr && attr_loc && sh_source,
            "Godot DSA/shader test entry points resolve");
      if (!gen_i || !bind_t || !gen_b || !bind_b || !buf_data || !gen_va || !bind_va ||
          !va_fmt || !va_bind || !va_vbuf || !va_div || !va_ebo || !va_en || !va_off ||
          !draw_el || !mk_sh || !sh_src || !cmp_sh || !mk_pr || !att_sh || !lnk_pr ||
          !use_pr || !get_pr || !attr_loc || !sh_source) {
        // Nothing below is meaningful without these; fall through.
      } else {
        auto make_prog = [&](const char* vs_src, const char* fs_src) -> u32 {
          u32 vs = mk_sh(0x8B31u);
          const char* vs_arr[1] = {vs_src};
          sh_src(vs, 1, vs_arr, nullptr);
          cmp_sh(vs);
          u32 fs = mk_sh(0x8B30u);
          const char* fs_arr[1] = {fs_src};
          sh_src(fs, 1, fs_arr, nullptr);
          cmp_sh(fs);
          u32 p = mk_pr();
          att_sh(p, vs);
          att_sh(p, fs);
          lnk_pr(p);
          int linked = 0;
          get_pr(p, 0x8B82u, &linked);
          return linked == 1 ? p : 0;
        };

        // ---- DSA vertex arrays -----------------------------------------
        {
          (void)get_error();
          const char* vs_src =
              "#version 120\n"
              "attribute vec4 a_pos;\n"
              "void main() { gl_Position = a_pos; }\n";
          const char* fs_src =
              "#version 120\n"
              "void main() { gl_FragColor = vec4(1.0); }\n";
          u32 prog = make_prog(vs_src, fs_src);
          CHECK(prog != 0, "DSA test program links");
          if (prog) {
            const int loc = attr_loc(prog, "a_pos");
            CHECK(loc >= 0 && loc < 16, "DSA test program exposes a_pos");
            // 4 vertices of (x, y) floats; attribute 0 starts at byte 4 with
            // stride 8, so DSA + legacy offsets must be composed.
            const float verts[8] = {0, 0, 1, 0, 1, 1, 0, 1};
            const u16 idx[3] = {0, 1, 2};
            u32 vbo = 0, ebo = 0, va = 0;
            gen_b(1, &vbo);
            bind_b(0x8892u, vbo);
            buf_data(0x8892u, 32, verts, 0x88E4u);
            gen_b(1, &ebo);
            bind_b(0x8893u, ebo);
            buf_data(0x8893u, 6, idx, 0x88E4u);
            gen_va(1, &va);
            va_fmt(va, (u32)loc, 2, 0x1406u, 0, 0);   // FLOAT, 2 comps
            va_bind(va, (u32)loc, 0);                 // binding 0
            va_vbuf(va, 0, vbo, 4, 8);                // +4 bytes, stride 8
            va_div(va, 0, 0);
            va_ebo(va, ebo);
            va_en(va, (u32)loc);
            CHECK(get_error() == 0, "glVertexArray* DSA calls accepted");
            use_pr(prog);
            bind_va(va);
            g_obs.draws = 0;
            draw_el(0x0004u, 3, 0x1403u, nullptr);
            CHECK(g_obs.draws == 1 && g_obs.last_ibo == ebo,
                  "DSA element buffer reaches the indexed draw");
            CHECK(g_obs.last_attrib_count >= 1 &&
                      g_obs.last_attribs[0].vbo == vbo &&
                      g_obs.last_attribs[0].offset == 4 &&
                      g_obs.last_attribs[0].stride == 8 &&
                      g_obs.last_attribs[0].components == 2,
                  "DSA binding+format+offset fold into the draw attrib");
            // Validation: bad binding index / size / unbound VAO name.
            va_vbuf(va, 16, vbo, 0, 0);
            CHECK(get_error() == 0x501,
                  "glVertexArrayVertexBuffer rejects binding index 16");
            va_fmt(va, 0, 5, 0x1406u, 0, 0);
            CHECK(get_error() == 0x501,
                  "glVertexArrayAttribFormat rejects size 5");
            va_bind(0, 0, 0);
            CHECK(get_error() == 0x501,
                  "glVertexArrayAttribBinding rejects VAO 0");
            // Legacy EXT DSA offset variant: binding index == attrib index.
            u32 va2 = 0;
            gen_va(1, &va2);
            va_off(va2, vbo, (u32)loc, 2, 0x1406u, 0, 8, 12);
            va_en(va2, (u32)loc);
            CHECK(get_error() == 0, "glVertexArrayVertexAttribOffset accepted");
            bind_va(va2);
            g_obs.draws = 0;
            draw_el(0x0004u, 3, 0x1403u, nullptr);
            CHECK(g_obs.draws == 1 && g_obs.last_attribs[0].vbo == vbo &&
                      g_obs.last_attribs[0].offset == 12 &&
                      g_obs.last_attribs[0].stride == 8,
                  "EXT DSA vertex-attrib offset lands in the draw attrib");
            bind_va(0);
          }
        }

        // ---- glGetShaderSource ----------------------------------------
        {
          (void)get_error();
          u32 sh = mk_sh(0x8B31u);
          const char* src = "#version 120\nvoid main(){ gl_Position = vec4(1.0); }\n";
          const char* arr[1] = {src};
          sh_src(sh, 1, arr, nullptr);
          int len = 0;
          char buf[128] = {};
          sh_source(sh, (int)sizeof(buf), &len, buf);
          CHECK(len > 0 && strncmp(buf, "#version 120", 12) == 0,
                "glGetShaderSource returns the stored source");
        }

        // ---- UBO block queries ----------------------------------------
        {
          (void)get_error();
          const char* vs_src =
              "#version 330\n"
              "uniform Mat { mat4 u_mvp; };\n"
              "in vec4 a_pos;\n"
              "void main() { gl_Position = u_mvp * a_pos; }\n";
          const char* fs_src =
              "#version 330\n"
              "out vec4 f_col;\n"
              "void main() { f_col = vec4(1.0); }\n";
          u32 prog = make_prog(vs_src, fs_src);
          CHECK(prog != 0, "UBO block program links");
          if (prog) {
            auto gbi = (u32(TRT_GUEST_ABI*)(u32, const char*))gpa("glGetUniformBlockIndex");
            auto ubind = (void(TRT_GUEST_ABI*)(u32, u32, u32))gpa("glUniformBlockBinding");
            auto gbi_iv = (void(TRT_GUEST_ABI*)(u32, u32, u32, int*))gpa("glGetActiveUniformBlockiv");
            auto gbi_name = (void(TRT_GUEST_ABI*)(u32, u32, int, int*, char*))gpa("glGetActiveUniformBlockName");
            CHECK(gbi && ubind && gbi_iv && gbi_name, "UBO block query procs resolve");
            if (gbi && ubind && gbi_iv && gbi_name) {
              (void)get_error();
              u32 idx = gbi(prog, "Mat");
              CHECK(idx != 0xFFFFFFFFu, "glGetUniformBlockIndex finds the Mat block");
              ubind(prog, idx, 3);
              int v = -1;
              gbi_iv(prog, idx, 0x8A3Fu, &v);  // UNIFORM_BLOCK_BINDING
              CHECK(get_error() == 0 && v == 3,
                    "glGetActiveUniformBlockiv reports UNIFORM_BLOCK_BINDING");
              gbi_iv(prog, idx, 0x8A40u, &v);  // UNIFORM_BLOCK_DATA_SIZE
              CHECK(v >= 64, "glGetActiveUniformBlockiv reports DATA_SIZE >= 64");
              gbi_iv(prog, idx, 0x8A44u, &v);  // REFERENCED_BY_VERTEX_SHADER
              CHECK(v == 1, "glGetActiveUniformBlockiv reports VS reference");
              gbi_iv(prog, idx, 0x8A46u, &v);  // REFERENCED_BY_FRAGMENT_SHADER
              CHECK(v == 0, "glGetActiveUniformBlockiv clears FS reference");
              gbi_iv(prog, idx, 0x1234u, &v);
              CHECK(get_error() == 0x500,
                    "glGetActiveUniformBlockiv rejects unknown pname");
              int nlen = 0;
              char nb[32] = {};
              gbi_name(prog, idx, (int)sizeof(nb), &nlen, nb);
              CHECK(get_error() == 0 && strcmp(nb, "Mat") == 0 && nlen == 3,
                    "glGetActiveUniformBlockName returns the block name");
            }
          }
        }

        // ---- glClearBuffer{fv,fi} --------------------------------------
        {
          auto clr_fv = (void(TRT_GUEST_ABI*)(u32, int, const float*))gpa("glClearBufferfv");
          auto clr_fi = (void(TRT_GUEST_ABI*)(u32, int, float, int))gpa("glClearBufferfi");
          CHECK(clr_fv && clr_fi, "glClearBufferfv/fi resolve");
          if (clr_fv && clr_fi) {
            (void)get_error();
            const int clears0 = g_obs.clears;
            const float col[4] = {0.25f, 0.5f, 0.75f, 1.0f};
            clr_fv(0x1800u, 0, col);
            CHECK(get_error() == 0 && g_obs.clears == clears0 + 1 &&
                      g_obs.last_clear_mask == 1u && g_obs.last_clear_rgba[0] == 0.25f &&
                      g_obs.last_clear_rgba[1] == 0.5f && g_obs.last_clear_rgba[2] == 0.75f,
                  "glClearBufferfv clears COLOR with the given value");
            clr_fi(0x84F9u, 0, 0.5f, 7);
            CHECK(get_error() == 0 && g_obs.clears == clears0 + 2 &&
                      g_obs.last_clear_mask == 6u && g_obs.last_clear_depth == 0.5f &&
                      g_obs.last_clear_stencil == 7,
                  "glClearBufferfi clears DEPTH+STENCIL with the given values");
            clr_fv(0x1800u, 1, col);
            CHECK(g_obs.clears == clears0 + 2,
                  "glClearBufferfv drawbuffer > 0 does not clear the wrong buffer");
            clr_fv(0x9999u, 0, col);
            CHECK(get_error() == 0x500, "glClearBufferfv rejects unknown buffer");
          }
        }

        // ---- glCopyBufferSubData --------------------------------------
        {
          auto copybuf = (void(TRT_GUEST_ABI*)(u32, u32, i64, i64, i64))gpa("glCopyBufferSubData");
          auto getbuf = (void(TRT_GUEST_ABI*)(u32, i64, i64, void*))gpa("glGetBufferSubData");
          CHECK(copybuf && getbuf, "glCopyBufferSubData/GetBufferSubData resolve");
          if (copybuf && getbuf) {
            (void)get_error();
            u32 rb = 0, wb = 0;
            gen_b(1, &rb);
            gen_b(1, &wb);
            bind_b(0x8F36u, rb);  // GL_COPY_READ_BUFFER
            bind_b(0x8F37u, wb);  // GL_COPY_WRITE_BUFFER
            const u8 src[8] = {1, 2, 3, 4, 5, 6, 7, 8};
            buf_data(0x8F36u, 8, src, 0x88E8u);
            buf_data(0x8F37u, 8, nullptr, 0x88E8u);
            copybuf(0x8F36u, 0x8F37u, 0, 0, 8);
            u8 out[8] = {};
            getbuf(0x8F37u, 0, 8, out);
            CHECK(get_error() == 0 && memcmp(src, out, 8) == 0,
                  "glCopyBufferSubData copies bytes between COPY buffers");
            copybuf(0x8F36u, 0x8F37u, 4, 0, 8);
            CHECK(get_error() == 0x501,
                  "glCopyBufferSubData rejects an out-of-range range");
          }
        }

        // ---- glInvalidateFramebuffer ----------------------------------
        {
          auto inval = (void(TRT_GUEST_ABI*)(u32, int, const u32*))gpa("glInvalidateFramebuffer");
          CHECK(inval != nullptr, "glInvalidateFramebuffer resolves");
          if (inval) {
            (void)get_error();
            const u32 att = 0x8CE0u;  // GL_COLOR_ATTACHMENT0
            inval(0x8D40u, 1, &att);
            CHECK(get_error() == 0, "glInvalidateFramebuffer accepts COLOR_ATTACHMENT0");
            inval(0x8D40u, -1, nullptr);
            CHECK(get_error() == 0x501, "glInvalidateFramebuffer rejects negative count");
            inval(0x9999u, 0, nullptr);
            CHECK(get_error() == 0x500, "glInvalidateFramebuffer rejects bad target");
          }
        }

        // ---- primitive restart / provoking vertex state ---------------
        {
          auto pri = (void(TRT_GUEST_ABI*)(u32))gpa("glPrimitiveRestartIndex");
          auto pvi = (void(TRT_GUEST_ABI*)(u32))gpa("glProvokingVertex");
          auto geti = (void(TRT_GUEST_ABI*)(u32, int*))gpa("glGetIntegerv");
          CHECK(pri && pvi && geti, "glPrimitiveRestartIndex/glProvokingVertex resolve");
          if (pri && pvi && geti) {
            (void)get_error();
            pri(0xFFFFu);
            int v = 0;
            geti(0x8F9Eu, &v);  // GL_PRIMITIVE_RESTART_INDEX
            CHECK(get_error() == 0 && v == 0xFFFF,
                  "glPrimitiveRestartIndex stored and queryable");
            pvi(0x8E4Du);  // GL_FIRST_VERTEX_CONVENTION
            geti(0x8E3Eu, &v);  // GL_PROVOKING_VERTEX
            CHECK(get_error() == 0 && v == 0x8E4D,
                  "glProvokingVertex FIRST convention stored and queryable");
            pvi(0x1234u);
            CHECK(get_error() == 0x500, "glProvokingVertex rejects unknown mode");
          }
        }

        // ---- sync fences ----------------------------------------------
        {
          auto fence = (void*(TRT_GUEST_ABI*)(u32, u32))gpa("glFenceSync");
          auto wait = (u32(TRT_GUEST_ABI*)(void*, u32, u64))gpa("glClientWaitSync");
          auto getsync = (void(TRT_GUEST_ABI*)(void*, u32, int, int*, int*))gpa("glGetSynciv");
          auto del = (void(TRT_GUEST_ABI*)(void*))gpa("glDeleteSync");
          CHECK(fence && wait && getsync && del, "sync entry points resolve");
          if (fence && wait && getsync && del) {
            (void)get_error();
            void* f = fence(0x9117u, 0);
            CHECK(f != nullptr, "glFenceSync returns a non-NULL handle");
            int len = 0, status = 0;
            getsync(f, 0x9114u, 1, &len, &status);  // GL_SYNC_STATUS
            CHECK(get_error() == 0 && status == 0x9119,  // GL_SIGNALED
                  "glGetSynciv reports GL_SIGNALED for the emulated fence");
            CHECK(wait(f, 0, 0) == 0x911Au,  // GL_ALREADY_SIGNALED
                  "glClientWaitSync returns GL_ALREADY_SIGNALED");
            del(f);
            CHECK(get_error() == 0, "glDeleteSync accepted");
          }
        }

        // ---- startup state limits Godot reads -------------------------
        {
          auto geti = (void(TRT_GUEST_ABI*)(u32, int*))gpa("glGetIntegerv");
          if (geti) {
            (void)get_error();
            int v = 0, vp[2] = {0, 0};
            geti(0x8073u, &v);  // GL_MAX_3D_TEXTURE_SIZE
            CHECK(get_error() == 0 && v == 2048,
                  "GL_MAX_3D_TEXTURE_SIZE reports the D3D11 limit (2048)");
            geti(0x851Cu, &v);  // GL_MAX_CUBE_MAP_TEXTURE_SIZE
            CHECK(v == 16384, "GL_MAX_CUBE_MAP_TEXTURE_SIZE reports 16384");
            geti(0x0D3Au, vp);  // GL_MAX_VIEWPORT_DIMS (vec2)
            CHECK(vp[0] == 16384 && vp[1] == 16384,
                  "GL_MAX_VIEWPORT_DIMS reports a vec2");
          }
        }
      }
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
    u32 top = 0;
    CHECK(trt_gl_box_top(640,480,12,15,20,30,&top) && top == 435,
          "D3D readback uses full source height");
    CHECK(!trt_gl_box_top(640,480,630,15,20,30,&top) &&
          !trt_gl_box_top(640,480,0,2147483647,20,30,&top), "out-of-bounds readback refused");
    using BlitRegion = void (TRT_GUEST_ABI*)(int,int,int,int,int,int,int,int,u32,u32);
    if (auto blit = (BlitRegion)gpa("glBlitFramebufferEXT")) {
      blit(7,5,9,6,6,2,3,3,0x4000,0x2601);
      const u8 expected[]{90,80,70,255, 50,50,50,255, 10,20,30,255};
      CHECK(writes == 1 && !memcmp(blit_bytes,expected,sizeof(expected)), "linear color blit flips and scales offset rectangle");
      blit(7,5,9,6,3,2,6,3,0x4000,0x2600);
      CHECK(writes == 2 && blit_bytes[0] == 10 && blit_bytes[8] == 90, "nearest color blit preserves endpoints");
      blit(8,5,10,6,3,2,6,3,0x4000,0x2600);
      auto error = (u32 (TRT_GUEST_ABI*)())gpa("glGetError");
      CHECK(writes == 2 && error && error() == 0x502, "failed read never uploads black pixels");
    }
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
        "glFramebufferTextureLayer", "glBlitFramebufferEXT",
        "glIsRenderbufferEXT", "glDeleteRenderbuffersEXT",
        "glGetRenderbufferParameterivEXT", "glIsFramebufferEXT",
        "glFramebufferTexture1DEXT", "glFramebufferTexture3DEXT",
        "glLogicOp", "glFogCoordf", "glFogCoordfv", "glFogCoordd", "glFogCoorddv",
        "glPointParameterf", "glPointParameterfv", "glPointParameteri", "glPointParameteriv",
        "glLoadTransposeMatrixf", "glLoadTransposeMatrixd",
        "glMultTransposeMatrixf", "glMultTransposeMatrixd",
        "glMultiTexCoord4f", "glMultiTexCoord4fv", "glMultiTexCoord4d", "glMultiTexCoord4dv",
        "glMultiTexCoord4i", "glMultiTexCoord4iv", "glMultiTexCoord4s", "glMultiTexCoord4sv",
        "glGetTexParameterfv", "glGetTexLevelParameterfv",
        "glAreTexturesResident", "glPrioritizeTextures",
        "glRectd", "glRectdv", "glRectf", "glRectfv",
        "glRecti", "glRectiv", "glRects", "glRectsv",
        "glTexCoord1d", "glTexCoord1dv", "glTexCoord1f", "glTexCoord1fv",
        "glTexCoord1i", "glTexCoord1iv", "glTexCoord1s", "glTexCoord1sv",
        "glTexCoord2dv", "glTexCoord2i", "glTexCoord2iv", "glTexCoord2s", "glTexCoord2sv",
        "glTexCoord3d", "glTexCoord3dv", "glTexCoord3f", "glTexCoord3fv",
        "glVertex2dv", "glVertex2iv", "glVertex2s", "glVertex2sv",
        "glVertex3dv", "glVertex3i", "glVertex3iv", "glVertex3s",
        "glVertex3sv", "glVertex4d", "glVertex4dv", "glVertex4i",
        "glVertex4iv", "glVertex4s", "glVertex4sv", "glTexCoord4f",
        "glTexCoord4fv", "glTexCoord4d", "glTexCoord4dv", "glTexCoord4i",
        "glTexCoord4iv", "glTexCoord4s", "glTexCoord4sv",
        "glTexCoord3i", "glTexCoord3iv", "glTexCoord3s", "glTexCoord3sv",
        "glTexSubImage1D",
        "glVertexAttrib2sv", "glVertexAttrib3d", "glVertexAttrib3dv",
        "glVertexAttrib3fv", "glVertexAttrib3s", "glVertexAttrib3sv",
        "glVertexAttrib4Nbv", "glVertexAttrib4Niv", "glVertexAttrib4Nsv", "glVertexAttrib4Nub",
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
      bindtex(texture_2d,tid);
      u8 res = 0x5a;
      u32 all_res = ares(1, &tid, &res);
      CHECK(all_res == 1 && res == 0x5a, "all resident leaves GL output array untouched");
      auto glerr=(u32(TRT_GUEST_ABI*)())gpa("glGetError");
      u32 invalid_tex=0;
      CHECK(glerr && !ares(1,&invalid_tex,&res) && glerr()==0x501 && res==0x5a,
            "unknown texture rejected without partial writes");
      CHECK(glerr && !ares(~0u,&tid,&res) && glerr()==0x501,"negative count rejected before read");
      using Vector=void(TRT_GUEST_ABI*)(u32,const i32*);
      using Read=void(TRT_GUEST_ABI*)(u32,float*);
      auto fog=(Vector)gpa("glFogiv");
      auto ambient=(Vector)gpa("glLightModeliv");
      auto read=(Read)gpa("glGetFloatv");
      i32 iv[]={2147483647,0,1073741824,2147483647};
      float fv[4]={};
      CHECK(fog && ambient && read,"integer vector state entry points");
      if (fog && ambient && read) {
        fog(0xb66,iv); read(0xb66,fv);
        CHECK(fv[0]==1 && fv[1]==0 && fv[2]==0.5f && fv[3]==1,"normalized integer fog color");
        ambient(0xb53,iv); fv[2]=0; read(0xb53,fv);
        CHECK(fv[2]==0.5f,"normalized integer ambient light");
        i32 end=15; fog(0xb64,&end); read(0xb64,fv);
        CHECK(fv[0]==15,"integer fog distance is unscaled");
      }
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

    // OpenGL gap closure: functional tests for the 43 new entry points and
    // the audit fixes (getters, validation, uniform/attrib types, copy
    // context, pixel-format attrs, dispatch error, timer queries).
    {
      using p_tc1f = void (TRT_GUEST_ABI*)(float);
      using p_tc1d = void (TRT_GUEST_ABI*)(double);
      using p_tc1fv = void (TRT_GUEST_ABI*)(const float*);
      using p_tc1i = void (TRT_GUEST_ABI*)(i32);
      using p_tc1iv = void (TRT_GUEST_ABI*)(const i32*);
      using p_tc1s = void (TRT_GUEST_ABI*)(i16);
      using p_tc1sv = void (TRT_GUEST_ABI*)(const i16*);
      using p_tc2dv = void (TRT_GUEST_ABI*)(const double*);
      using p_tc2i = void (TRT_GUEST_ABI*)(i32, i32);
      using p_tc2iv = void (TRT_GUEST_ABI*)(const i32*);
      using p_tc2s = void (TRT_GUEST_ABI*)(i16, i16);
      using p_tc2sv = void (TRT_GUEST_ABI*)(const i16*);
      using p_tc3f = void (TRT_GUEST_ABI*)(float, float, float);
      using p_tc3d = void (TRT_GUEST_ABI*)(double, double, double);
      using p_tc3dv = void (TRT_GUEST_ABI*)(const double*);
      using p_tc3fv = void (TRT_GUEST_ABI*)(const float*);
      using p_tc3i = void (TRT_GUEST_ABI*)(i32, i32, i32);
      using p_tc3iv = void (TRT_GUEST_ABI*)(const i32*);
      using p_tc3s = void (TRT_GUEST_ABI*)(i16, i16, i16);
      using p_tc3sv = void (TRT_GUEST_ABI*)(const i16*);
      using p_rectf = void (TRT_GUEST_ABI*)(float, float, float, float);
      using p_rectd = void (TRT_GUEST_ABI*)(double, double, double, double);
      using p_rectdv = void (TRT_GUEST_ABI*)(const double*, const double*);
      using p_rectfv = void (TRT_GUEST_ABI*)(const float*, const float*);
      using p_recti = void (TRT_GUEST_ABI*)(i32, i32, i32, i32);
      using p_rectiv = void (TRT_GUEST_ABI*)(const i32*, const i32*);
      using p_rects = void (TRT_GUEST_ABI*)(i16, i16, i16, i16);
      using p_rectsv = void (TRT_GUEST_ABI*)(const i16*, const i16*);
      using p_va2sv = void (TRT_GUEST_ABI*)(u32, const i16*);
      using p_va3d = void (TRT_GUEST_ABI*)(u32, double, double, double);
      using p_va3dv = void (TRT_GUEST_ABI*)(u32, const double*);
      using p_va3fv = void (TRT_GUEST_ABI*)(u32, const float*);
      using p_va3s = void (TRT_GUEST_ABI*)(u32, i16, i16, i16);
      using p_va3sv = void (TRT_GUEST_ABI*)(u32, const i16*);
      using p_va4Nbv = void (TRT_GUEST_ABI*)(u32, const int8_t*);
      using p_va4Niv = void (TRT_GUEST_ABI*)(u32, const i32*);
      using p_va4Nsv = void (TRT_GUEST_ABI*)(u32, const i16*);
      using p_va4Nub = void (TRT_GUEST_ABI*)(u32, u8, u8, u8, u8);
      using p_geterr = u32 (TRT_GUEST_ABI*)();
      using p_getiv = void (TRT_GUEST_ABI*)(u32, int*);
      using p_getbv = void (TRT_GUEST_ABI*)(u32, u8*);
      using p_getdv = void (TRT_GUEST_ABI*)(u32, double*);
      using p_getfv = void (TRT_GUEST_ABI*)(u32, float*);
      using p_getstr = const u8* (TRT_GUEST_ABI*)(u32);
      using p_usepr = void (TRT_GUEST_ABI*)(u32);
      using p_disp = void (TRT_GUEST_ABI*)(u32, u32, u32);
      using p_copyctx = int (TRT_GUEST_ABI*)(void*, void*, u32);
      using p_pfarb = int (TRT_GUEST_ABI*)(void*, int, int, u32, const int*, int*);
      using p_loadmf = void (TRT_GUEST_ABI*)(const float*);
      using p_teximg1d = void (TRT_GUEST_ABI*)(u32, int, int, int, int, u32, u32, const void*);
      using p_texsub1d = void (TRT_GUEST_ABI*)(u32, int, int, int, u32, u32, const void*);
      using p_getteximg = void (TRT_GUEST_ABI*)(u32, int, u32, u32, void*);

      auto get_err = (p_geterr)gpa("glGetError");
      CHECK(get_err != nullptr, "glGetError resolves for gap-closure tests");
      if (get_err) {
        // Check values as well as resolution. Integer coordinates are not colors.
        using Blit = void (TRT_GUEST_ABI*)(int,int,int,int,int,int,int,int,u32,u32);
        if (auto blit = (Blit)gpa("glBlitFramebufferEXT")) {
          blit(0,0,1,1,0,0,1,1,0x4000,0x2602);
          CHECK(get_err() == 0x500, "blit rejects invalid filter");
          blit(0,0,1,1,0,0,1,1,0x8000,0x2600);
          CHECK(get_err() == 0x501, "blit rejects invalid mask");
          blit(-2147483647,0,2147483647,1,0,0,1,1,0x4000,0x2600);
          CHECK(get_err() == 0x505, "blit rejects unbounded staging allocation");
        }
        auto coords = (p_getfv)gpa("glGetFloatv");
        auto active = (void (TRT_GUEST_ABI*)(u32))gpa("glActiveTexture");
        if (active) active(0x84c0);
        auto check_coords = [&](const char* label) {
          float result[5]{0,0,0,0,71};
          if (coords) coords(0x0b03, result);
          CHECK(result[0] == -3 && result[1] == 7 && result[2] == 5 &&
                result[3] == 2 && result[4] == 71 && get_err() == 0, label);
        };
        auto exercise = [&]<class T>(const char* scalar, const char* vector) {
          T v[]{-3,7,5,2};
          auto fn = (void (TRT_GUEST_ABI*)(T,T,T,T))gpa(scalar);
          auto fv = (void (TRT_GUEST_ABI*)(const T*))gpa(vector);
          if (fn && fv) {
            fn(-3,7,5,2);
            check_coords(scalar);
            fn(0,0,0,1);
            fv(v);
            check_coords(vector);
          }
        };
        exercise.operator()<double>("glTexCoord4d","glTexCoord4dv");
        exercise.operator()<float>("glTexCoord4f","glTexCoord4fv");
        exercise.operator()<i32>("glTexCoord4i","glTexCoord4iv");
        exercise.operator()<i16>("glTexCoord4s","glTexCoord4sv");
        if (auto multi = (void (TRT_GUEST_ABI*)(u32,i32,i32,i32,i32))gpa("glMultiTexCoord4i")) {
          multi(0x84c0,-3,7,5,2);
          check_coords("multitexture integer coordinates retain magnitude");
        }
        // TexCoord 1/2/3 (all 21): call each form, expect no GL error.
        ((p_tc1f)gpa("glTexCoord1f"))(0.5f);
        ((p_tc1d)gpa("glTexCoord1d"))(0.5);
        { float v[1] = {0.25f}; ((p_tc1fv)gpa("glTexCoord1fv"))(v); }
        ((p_tc1i)gpa("glTexCoord1i"))(2);
        { i32 v[1] = {3}; ((p_tc1iv)gpa("glTexCoord1iv"))(v); }
        ((p_tc1s)gpa("glTexCoord1s"))(4);
        { i16 v[1] = {5}; ((p_tc1sv)gpa("glTexCoord1sv"))(v); }
        { double v[2] = {0.1, 0.2}; ((p_tc2dv)gpa("glTexCoord2dv"))(v); }
        ((p_tc2i)gpa("glTexCoord2i"))(1, 2);
        { i32 v[2] = {1, 2}; ((p_tc2iv)gpa("glTexCoord2iv"))(v); }
        ((p_tc2s)gpa("glTexCoord2s"))(1, 2);
        { i16 v[2] = {1, 2}; ((p_tc2sv)gpa("glTexCoord2sv"))(v); }
        ((p_tc3f)gpa("glTexCoord3f"))(0.1f, 0.2f, 0.3f);
        ((p_tc3d)gpa("glTexCoord3d"))(0.1, 0.2, 0.3);
        { double v[3] = {0.1, 0.2, 0.3}; ((p_tc3dv)gpa("glTexCoord3dv"))(v); }
        { float v[3] = {0.1f, 0.2f, 0.3f}; ((p_tc3fv)gpa("glTexCoord3fv"))(v); }
        ((p_tc3i)gpa("glTexCoord3i"))(1, 2, 3);
        { i32 v[3] = {1, 2, 3}; ((p_tc3iv)gpa("glTexCoord3iv"))(v); }
        ((p_tc3s)gpa("glTexCoord3s"))(1, 2, 3);
        { i16 v[3] = {1, 2, 3}; ((p_tc3sv)gpa("glTexCoord3sv"))(v); }
        CHECK(get_err() == 0, "glTexCoord 1/2/3 forms run with no GL error");

        // glRect* (all 8): draws its own quad; expect no GL error.
        ((p_rectf)gpa("glRectf"))(0.0f, 0.0f, 1.0f, 1.0f);
        ((p_rectd)gpa("glRectd"))(0.0, 0.0, 1.0, 1.0);
        { double a[2] = {0, 0}, b[2] = {1, 1}; ((p_rectdv)gpa("glRectdv"))(a, b); }
        { float a[2] = {0, 0}, b[2] = {1, 1}; ((p_rectfv)gpa("glRectfv"))(a, b); }
        ((p_recti)gpa("glRecti"))(0, 0, 1, 1);
        { i32 a[2] = {0, 0}, b[2] = {1, 1}; ((p_rectiv)gpa("glRectiv"))(a, b); }
        ((p_rects)gpa("glRects"))(0, 0, 1, 1);
        { i16 a[2] = {0, 0}, b[2] = {1, 1}; ((p_rectsv)gpa("glRectsv"))(a, b); }
        CHECK(get_err() == 0, "glRect* forms run with no GL error");

        // VertexAttrib* (all 10): set current generic attributes, no error.
        { i16 v[2] = {16384, 16384}; ((p_va2sv)gpa("glVertexAttrib2sv"))(0, v); }
        ((p_va3d)gpa("glVertexAttrib3d"))(0, 1.0, 2.0, 3.0);
        { double v[3] = {1.0, 2.0, 3.0}; ((p_va3dv)gpa("glVertexAttrib3dv"))(0, v); }
        { float v[3] = {1.0f, 2.0f, 3.0f}; ((p_va3fv)gpa("glVertexAttrib3fv"))(0, v); }
        ((p_va3s)gpa("glVertexAttrib3s"))(0, 1, 2, 3);
        { i16 v[3] = {1, 2, 3}; ((p_va3sv)gpa("glVertexAttrib3sv"))(0, v); }
        { int8_t v[4] = {64, 64, 64, 127}; ((p_va4Nbv)gpa("glVertexAttrib4Nbv"))(0, v); }
        { i32 v[4] = {1, 2, 3, 4}; ((p_va4Niv)gpa("glVertexAttrib4Niv"))(0, v); }
        { i16 v[4] = {1, 2, 3, 4}; ((p_va4Nsv)gpa("glVertexAttrib4Nsv"))(0, v); }
        ((p_va4Nub)gpa("glVertexAttrib4Nub"))(0, 255, 128, 0, 255);
        CHECK(get_err() == 0, "glVertexAttrib* forms run with no GL error");

        // glTexSubImage1D round-trip through glGetTexImage.
        {
          constexpr u32 tex_1d = 0x0DE0u, rgba = 0x1908u, ubyte = 0x1401u;
          auto teximg1d = (p_teximg1d)gpa("glTexImage1D");
          auto texsub1d = (p_texsub1d)gpa("glTexSubImage1D");
          auto getteximg = (p_getteximg)gpa("glGetTexImage");
          CHECK(teximg1d && texsub1d && getteximg, "glTexImage1D/glTexSubImage1D/glGetTexImage resolve");
          u8 base[16] = {10,20,30,255, 40,50,60,255, 70,80,90,255, 100,110,120,255};
          u8 sub[8] = {1,2,3,4, 5,6,7,8};
          u8 out[16] = {};
          teximg1d(tex_1d, 0, (int)rgba, 4, 0, rgba, ubyte, base);
          texsub1d(tex_1d, 0, 1, 2, rgba, ubyte, sub);
          getteximg(tex_1d, 0, rgba, ubyte, out);
          CHECK(memcmp(out, base, 4) == 0 && memcmp(out + 4, sub, 8) == 0 &&
                    memcmp(out + 12, base + 12, 4) == 0,
                "glTexSubImage1D replaces the sub-range only");
          CHECK(get_err() == 0, "glTexSubImage1D round-trip leaves no GL error");
        }

        // Audit fix L26: GL_POLYGON_OFFSET_FILL (0x8037) is 0, GL_CONTEXT_FLAGS
        // (0x821E) is 0 for a non-debug context.
        {
          auto get_iv = (p_getiv)gpa("glGetIntegerv");
          int v8037 = -1, v821e = -1;
          if (get_iv) { get_iv(0x8037u, &v8037); get_iv(0x821Eu, &v821e); }
          CHECK(v8037 == 0, "glGetIntegerv(GL_POLYGON_OFFSET_FILL) == 0");
          CHECK(v821e == 0, "glGetIntegerv(GL_CONTEXT_FLAGS) == 0 (non-debug)");
        }

        // Audit fix L27: multi-value getters return the full vector.
        {
          auto get_bv = (p_getbv)gpa("glGetBooleanv");
          auto get_dv = (p_getdv)gpa("glGetDoublev");
          auto get_fv = (p_getfv)gpa("glGetFloatv");
          auto load_mf = (p_loadmf)gpa("glLoadMatrixf");
          u8 vp[4] = {0xEE, 0xEE, 0xEE, 0xEE};
          if (get_bv) get_bv(0x0BA2u, vp);  // GL_VIEWPORT
          CHECK(vp[0] == 0 && vp[1] == 0 && vp[2] != 0 && vp[3] != 0,
                "glGetBooleanv(GL_VIEWPORT) writes all 4 values");
          double mv[16] = {};
          float id16[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
          if (load_mf) load_mf(id16);
          if (get_dv) get_dv(0x0BA6u, mv);  // GL_MODELVIEW_MATRIX
          CHECK(mv[0] == 1.0 && mv[5] == 1.0 && mv[10] == 1.0 && mv[15] == 1.0,
                "glGetDoublev(GL_MODELVIEW_MATRIX) writes all 16 doubles");
          float fmv[16] = {};
          if (get_fv) get_fv(0x0BA6u, fmv);
          CHECK(fmv[0] == 1.0f && fmv[15] == 1.0f,
                "glGetFloatv(GL_MODELVIEW_MATRIX) writes all 16 floats");
        }

        // Audit fix L13: timer queries return real monotonic results.
        {
          using p_genq = void (TRT_GUEST_ABI*)(int, u32*);
          using p_delq = void (TRT_GUEST_ABI*)(int, const u32*);
          using p_beginq = void (TRT_GUEST_ABI*)(u32, u32);
          using p_endq = void (TRT_GUEST_ABI*)(u32);
          using p_counterq = void (TRT_GUEST_ABI*)(u32, u32);
          using p_getqiv = void (TRT_GUEST_ABI*)(u32, u32, int*);
          using p_getqobj64 = void (TRT_GUEST_ABI*)(u32, u32, u64*);
          using p_isq = u8 (TRT_GUEST_ABI*)(u32);
          auto get_str = (p_getstr)gpa("glGetString");
          auto gen_q = (p_genq)gpa("glGenQueries");
          auto del_q = (p_delq)gpa("glDeleteQueries");
          auto begin_q = (p_beginq)gpa("glBeginQuery");
          auto end_q = (p_endq)gpa("glEndQuery");
          auto counter_q = (p_counterq)gpa("glQueryCounter");
          auto get_qiv = (p_getqiv)gpa("glGetQueryiv");
          auto get_qobj = (p_getqobj64)gpa("glGetQueryObjectui64v");
          auto is_q = (p_isq)gpa("glIsQuery");
          const u8* exts = get_str ? get_str(0x1F03u) : nullptr;  // GL_EXTENSIONS
          CHECK(exts && strstr((const char*)exts, "GL_ARB_timer_query") != nullptr,
                "GL_ARB_timer_query advertised with a working timer path");
          CHECK(gen_q && del_q && begin_q && end_q && counter_q && get_qiv &&
                    get_qobj && is_q,
                "timer query procs resolve");
          if (gen_q && del_q && begin_q && end_q && counter_q && get_qiv &&
              get_qobj && is_q) {
            u32 q[2] = {};
            gen_q(2, q);
            CHECK(q[0] != 0 && q[1] != 0 && is_q(q[0]) == 1,
                  "glGenQueries/glIsQuery track query objects");
            begin_q(0x88BFu, q[0]);  // GL_TIME_ELAPSED
            int current = 0, bits = 0;
            u64 available = 1;
            get_qiv(0x88BFu, 0x8865u, &current);  // GL_CURRENT_QUERY
            get_qiv(0x88BFu, 0x8864u, &bits);     // GL_QUERY_COUNTER_BITS
            get_qobj(q[0], 0x8867u, &available);
            CHECK(current == (int)q[0] && bits == 64 && available == 0,
                  "active timer query reports current id, 64 bits, unavailable");
            usleep(2000);
            end_q(0x88BFu);
            u64 elapsed = 0;
            get_qobj(q[0], 0x8867u, &available);
            get_qobj(q[0], 0x8866u, &elapsed);
            CHECK(available == 1 && elapsed > 0,
                  "GL_TIME_ELAPSED returns a nonzero monotonic duration");
            counter_q(q[1], 0x8E28u);  // GL_TIMESTAMP
            u64 stamp = 0;
            get_qobj(q[1], 0x8866u, &stamp);
            CHECK(stamp > 0, "glQueryCounter(GL_TIMESTAMP) returns a timestamp");
            del_q(2, q);
            CHECK(is_q(q[0]) == 0, "glDeleteQueries removes query objects");
            CHECK(get_err() == 0, "timer query round-trip leaves no GL error");
          }
        }

        // Audit fix L28: glDispatchCompute with no program is GL_INVALID_OPERATION.
        {
          auto use_pr = (p_usepr)gpa("glUseProgram");
          auto disp = (p_disp)gpa("glDispatchCompute");
          if (use_pr && disp) {
            use_pr(0);
            disp(1, 1, 1);
            CHECK(get_err() == 0x0502u, "glDispatchCompute with no program sets GL_INVALID_OPERATION");
          } else {
            CHECK(false, "glUseProgram/glDispatchCompute resolve for error test");
          }
        }

        // Audit fix L25: wglCopyContext copies context-local state.
        {
          auto copy_ctx = (p_copyctx)gpa("wglCopyContext");
          auto get_fv = (p_getfv)gpa("glGetFloatv");
          auto load_mf = (p_loadmf)gpa("glLoadMatrixf");
          CHECK(copy_ctx != nullptr, "wglCopyContext resolves");
          void* ctx2 = cctx_arb ? cctx_arb((void*)1, nullptr, nullptr) : nullptr;
          if (copy_ctx && ctx2 && get_fv && load_mf) {
            float m[16] = {2,0,0,0, 0,3,0,0, 0,0,4,0, 5,6,7,1};
            load_mf(m);
            CHECK(copy_ctx(ctx, ctx2, 0xFFFFFFFFu) == 1, "wglCopyContext returns 1");
            CHECK(mkcur((void*)1, ctx2) == 1, "wglMakeCurrent switches to copied context");
            float got[16] = {};
            get_fv(0x0BA6u, got);  // GL_MODELVIEW_MATRIX
            CHECK(got[0] == 2.0f && got[5] == 3.0f && got[10] == 4.0f &&
                      got[12] == 5.0f && got[13] == 6.0f && got[14] == 7.0f,
                  "wglCopyContext copied the modelview matrix");
            CHECK(mkcur((void*)1, ctx) == 1, "wglMakeCurrent switches back");
            delctx(ctx2);
          } else {
            CHECK(false, "wglCopyContext round-trip setup");
          }
        }

        // Audit fix L30: unknown pixel-format attribute fails the call.
        {
          auto pf_arb = (p_pfarb)gpa("wglGetPixelFormatAttribivARB");
          CHECK(pf_arb != nullptr, "wglGetPixelFormatAttribivARB resolves");
          if (pf_arb) {
            int attr_ok = 0x2001, val_ok = -1;
            CHECK(pf_arb((void*)1, 1, 0, 1, &attr_ok, &val_ok) == 1 && val_ok == 1,
                  "wglGetPixelFormatAttribivARB DRAW_TO_WINDOW == 1");
            int attr_bad = 0x9999, val_bad = -1;
            CHECK(pf_arb((void*)1, 1, 0, 1, &attr_bad, &val_bad) == 0,
                  "wglGetPixelFormatAttribivARB unknown attribute returns FALSE");
          }
        }

        // Shader path: real program validation + real uniform/attrib types.
        {
          using p_cs = u32 (TRT_GUEST_ABI*)(u32);
          using p_shsrc = void (TRT_GUEST_ABI*)(u32, int, const char* const*, const int*);
          using p_voidu = void (TRT_GUEST_ABI*)(u32);
          using p_u2 = void (TRT_GUEST_ABI*)(u32, u32);
          using p_getpr = void (TRT_GUEST_ABI*)(u32, u32, int*);
          using p_getau = void (TRT_GUEST_ABI*)(u32, u32, int, int*, int*, u32*, char*);
          using p_getaa = void (TRT_GUEST_ABI*)(u32, u32, int, int*, int*, u32*, char*);
          auto cr_sh = (p_cs)gpa("glCreateShader");
          auto sh_src = (p_shsrc)gpa("glShaderSource");
          auto cmp_sh = (p_voidu)gpa("glCompileShader");
          auto mk_prog = (u32 (TRT_GUEST_ABI*)(void))gpa("glCreateProgram");
          auto attach_sh = (p_u2)gpa("glAttachShader");
          auto link_pr = (p_voidu)gpa("glLinkProgram");
          auto val_pr = (p_voidu)gpa("glValidateProgram");
          auto get_pr_iv = (p_getpr)gpa("glGetProgramiv");
          auto get_au = (p_getau)gpa("glGetActiveUniform");
          auto get_aa = (p_getaa)gpa("glGetActiveAttrib");
          CHECK(cr_sh && sh_src && cmp_sh && mk_prog && attach_sh && link_pr &&
                    val_pr && get_pr_iv && get_au && get_aa,
                "shader validation test procs resolve");
          if (cr_sh && sh_src && cmp_sh && mk_prog && attach_sh && link_pr &&
              val_pr && get_pr_iv && get_au && get_aa) {
            const char* vs_src =
              "#version 120\n"
              "uniform int u_count;\n"
              "uniform vec3 u_color;\n"
              "uniform mat4 u_mvp;\n"
              "uniform sampler2D u_tex;\n"
              "attribute vec3 a_pos;\n"
              "varying vec2 v_uv;\n"
              "void main() {\n"
              "  vec4 t = texture2D(u_tex, vec2(0.0, 0.0));\n"
              "  v_uv = t.xy;\n"
              "  gl_Position = u_mvp * vec4(a_pos, 1.0) * float(u_count) + vec4(u_color, 0.0);\n"
              "}\n";
            const char* fs_src =
              "#version 120\n"
              "varying vec2 v_uv;\n"
              "void main() { gl_FragColor = vec4(v_uv, 0.0, 1.0); }\n";
            u32 vs = cr_sh(0x8B31u);  // GL_VERTEX_SHADER
            const char* vs_arr[1] = {vs_src};
            sh_src(vs, 1, vs_arr, nullptr);
            cmp_sh(vs);
            u32 fs = cr_sh(0x8B30u);  // GL_FRAGMENT_SHADER
            const char* fs_arr[1] = {fs_src};
            sh_src(fs, 1, fs_arr, nullptr);
            cmp_sh(fs);
            u32 prog = mk_prog();
            attach_sh(prog, vs);
            attach_sh(prog, fs);
            link_pr(prog);
            int linked = 0;
            get_pr_iv(prog, 0x8B82u, &linked);  // GL_LINK_STATUS
            CHECK(linked == 1, "gap-closure shader program links");
            if (linked == 1) {
              val_pr(prog);
              int valid = 0;
              get_pr_iv(prog, 0x8B83u, &valid);  // GL_VALIDATE_STATUS
              CHECK(valid == 1, "glValidateProgram sets VALIDATE_STATUS=1 for a linked program");
              // Uniform types must be real, not always GL_FLOAT.
              const struct { const char* name; u32 type; } want_u[4] = {
                {"u_count", 0x1404u},   // GL_INT
                {"u_color", 0x8B51u},   // GL_FLOAT_VEC3
                {"u_mvp", 0x8B5Cu},     // GL_FLOAT_MAT4
                {"u_tex", 0x8B5Eu},     // GL_SAMPLER_2D
              };
              for (int i = 0; i < 4; ++i) {
                char nm[64] = {}; int len = 0, sz = 0; u32 ty = 0;
                get_au(prog, (u32)i, (int)sizeof(nm), &len, &sz, &ty, nm);
                char lbl[96];
                snprintf(lbl, sizeof(lbl), "glGetActiveUniform(%s) type 0x%X", want_u[i].name, want_u[i].type);
                CHECK(strcmp(nm, want_u[i].name) == 0 && ty == want_u[i].type, lbl);
              }
              // Attribute type must be real, not always GL_FLOAT.
              char anm[64] = {}; int alen = 0, asz = 0; u32 aty = 0;
              get_aa(prog, 0, (int)sizeof(anm), &alen, &asz, &aty, anm);
              CHECK(strcmp(anm, "a_pos") == 0 && aty == 0x8B51u,
                    "glGetActiveAttrib(a_pos) type is GL_FLOAT_VEC3");
            }
          }
        }
      }
    }
    // Swarm hardening (Dec 18): null arrays, overflowing buffer ranges and
    // unpack-PBO offsets must be rejected instead of dereferenced.
    {
      auto get_err = (u32(TRT_GUEST_ABI*)())gpa("glGetError");
      auto draw_bufs = (void(TRT_GUEST_ABI*)(int, const u32*))gpa("glDrawBuffers");
      auto multi_arr = (void(TRT_GUEST_ABI*)(u32, const int*, const int*, int))gpa("glMultiDrawArrays");
      auto multi_el = (void(TRT_GUEST_ABI*)(u32, const int*, u32, const void* const*, int))gpa("glMultiDrawElements");
      CHECK(get_err && draw_bufs && multi_arr && multi_el, "hardening: DrawBuffers/MultiDraw procs resolve");
      if (get_err && draw_bufs && multi_arr && multi_el) {
        get_err();
        draw_bufs(2, nullptr);
        CHECK(get_err() == 0x501, "glDrawBuffers(n>0, NULL) -> GL_INVALID_VALUE, no crash");
        multi_arr(4, nullptr, nullptr, 3);
        CHECK(get_err() == 0x501, "glMultiDrawArrays(NULL arrays) -> GL_INVALID_VALUE, no crash");
        multi_el(4, nullptr, 0x1403, nullptr, 3);
        CHECK(get_err() == 0x501, "glMultiDrawElements(NULL arrays) -> GL_INVALID_VALUE, no crash");
        multi_arr(4, nullptr, nullptr, 0);
        CHECK(get_err() == 0, "glMultiDrawArrays(drawcount=0) with NULL arrays is a no-op");
      }
      auto gen_bufs = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenBuffers");
      auto bind_buf = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glBindBuffer");
      auto buf_data = (void(TRT_GUEST_ABI*)(u32, i64, const void*, u32))gpa("glBufferData");
      auto buf_sub = (void(TRT_GUEST_ABI*)(u32, i64, i64, const void*))gpa("glBufferSubData");
      auto get_sub = (void(TRT_GUEST_ABI*)(u32, i64, i64, void*))gpa("glGetBufferSubData");
      auto map_range = (void*(TRT_GUEST_ABI*)(u32, i64, i64, u32))gpa("glMapBufferRange");
      auto unmap = (u8(TRT_GUEST_ABI*)(u32))gpa("glUnmapBuffer");
      CHECK(gen_bufs && bind_buf && buf_data && buf_sub && get_sub && map_range && unmap,
            "hardening: buffer procs resolve");
      if (gen_bufs && bind_buf && buf_data && buf_sub && get_sub && map_range && unmap && get_err) {
        u32 bid = 0;
        gen_bufs(1, &bid);
        bind_buf(0x8892u, bid);
        u8 init[16];
        for (int i = 0; i < 16; ++i) init[i] = (u8)(0xA0 + i);
        buf_data(0x8892u, 16, init, 0x88E4u);
        u8 src[4] = {1, 2, 3, 4};
        buf_sub(0x8892u, 0x7FFFFFFFFFFFFFF0LL, 0x20, src);
        u8 back[16] = {};
        get_sub(0x8892u, 0, 16, back);
        CHECK(!memcmp(back, init, 16), "glBufferSubData with offset+size overflowing i64 leaves the buffer intact");
        get_sub(0x8892u, 0x7FFFFFFFFFFFFFF0LL, 0x20, back);
        CHECK(!memcmp(back, init, 16), "glGetBufferSubData with overflowing range writes nothing");
        CHECK(map_range(0x8892u, 0x7FFFFFFFFFFFFFF0LL, 0x20, 1) == nullptr,
              "glMapBufferRange with overflowing range returns NULL");
        void* ok_map = map_range(0x8892u, 4, 8, 1);
        CHECK(ok_map && !memcmp(ok_map, init + 4, 8), "glMapBufferRange still maps an in-range span");
        if (ok_map) unmap(0x8892u);
        buf_sub(0x8892u, 12, 4, src);
        get_sub(0x8892u, 0, 16, back);
        CHECK(!memcmp(back + 12, src, 4), "glBufferSubData still writes an in-range span");
        get_err();
      }
      // Unpack PBO: pixels is an offset. Out-of-range offsets used to be
      // dereferenced as client pointers.
      auto gen_tex = (void(TRT_GUEST_ABI*)(int, u32*))gpa("glGenTextures");
      auto bind_tex = (void(TRT_GUEST_ABI*)(u32, u32))gpa("glBindTexture");
      auto tex_img = (void(TRT_GUEST_ABI*)(u32, int, int, int, int, int, u32, u32, const void*))gpa("glTexImage2D");
      auto get_tex = (void(TRT_GUEST_ABI*)(u32, int, u32, u32, void*))gpa("glGetTexImage");
      CHECK(gen_tex && bind_tex && tex_img && get_tex, "hardening: texture procs resolve");
      if (gen_tex && bind_tex && tex_img && get_tex && gen_bufs && bind_buf && buf_data && get_err) {
        u32 tid = 0, pbo = 0;
        gen_tex(1, &tid);
        bind_tex(0x0DE1u, tid);
        u8 seed[16];
        for (int i = 0; i < 16; ++i) seed[i] = 0x5A;
        tex_img(0x0DE1u, 0, 0x1908, 2, 2, 0, 0x1908, 0x1401, seed);
        u8 pbo_px[16];
        for (int i = 0; i < 16; ++i) pbo_px[i] = (u8)(i * 3 + 1);
        gen_bufs(1, &pbo);
        bind_buf(0x88ECu /*GL_PIXEL_UNPACK_BUFFER*/, pbo);
        buf_data(0x88ECu, 16, pbo_px, 0x88E4u);
        get_err();
        tex_img(0x0DE1u, 0, 0x1908, 2, 2, 0, 0x1908, 0x1401, (const void*)(uintptr_t)0x1000u);
        CHECK(get_err() == 0x502, "glTexImage2D PBO offset past the buffer -> GL_INVALID_OPERATION, no crash");
        tex_img(0x0DE1u, 0, 0x1908, 2, 2, 0, 0x1908, 0x1401, (const void*)(uintptr_t)8u);
        CHECK(get_err() == 0x502, "glTexImage2D PBO offset with too few remaining bytes -> GL_INVALID_OPERATION");
        u8 got[16] = {};
        get_tex(0x0DE1u, 0, 0x1908, 0x1401, got);
        CHECK(!memcmp(got, seed, 16), "rejected PBO uploads leave the texture unchanged");
        tex_img(0x0DE1u, 0, 0x1908, 2, 2, 0, 0x1908, 0x1401, nullptr);
        get_tex(0x0DE1u, 0, 0x1908, 0x1401, got);
        CHECK(!memcmp(got, pbo_px, 16) && get_err() == 0, "glTexImage2D from PBO offset 0 still uploads");
        tex_img(0x0DE1u, 0, 0x1908, 1, 1, 0, 0x1908, 0x1401, (const void*)(uintptr_t)12u);
        get_tex(0x0DE1u, 0, 0x1908, 0x1401, got);
        CHECK(!memcmp(got, pbo_px + 12, 4) && get_err() == 0,
              "glTexImage2D from an in-range PBO offset still uploads");
        bind_buf(0x88ECu, 0);
      }

      // RGTC/BPTC are host-gated: no caps, no extension, no upload.
      {
        auto comp_img = (void(TRT_GUEST_ABI*)(u32, int, u32, int, int, int,
                                               int, const void*))
            gpa("glCompressedTexImage2D");
        auto comp_sub = (void(TRT_GUEST_ABI*)(u32, int, int, int, int, int,
                                               u32, int, const void*))
            gpa("glCompressedTexSubImage2D");
        auto get_str2 = (const u8*(TRT_GUEST_ABI*)(u32))gpa("glGetString");
        auto get_int = (void(TRT_GUEST_ABI*)(u32, int*))gpa("glGetIntegerv");
        auto get_level = (void(TRT_GUEST_ABI*)(u32, int, u32, int*))
            gpa("glGetTexLevelParameteriv");
        CHECK(comp_img && comp_sub && get_str2 && get_int && get_level,
              "compressed texture procs resolve");
        u32 bc_tid = 0;
        gen_tex(1, &bc_tid);
        bind_tex(0x0DE1u, bc_tid);
        u8 block[16] = {};
        const u8* exts0 = get_str2(0x1F03u);
        CHECK(exts0 && !strstr((const char*)exts0, "texture_compression_rgtc") &&
                  !strstr((const char*)exts0, "texture_compression_bptc"),
              "RGTC/BPTC not advertised without host caps");
        int ncomp = -1;
        get_int(0x86A2u, &ncomp);  // GL_NUM_COMPRESSED_TEXTURE_FORMATS
        CHECK(ncomp == 4, "only S3TC formats listed without host caps");
        get_err();
        comp_img(0x0DE1u, 0, TRT_GL_COMPRESSED_RG_RGTC2, 4, 4, 0, 16, block);
        CHECK(get_err() == 0x500,
              "RGTC upload without host caps -> GL_INVALID_ENUM");
        comp_img(0x0DE1u, 0, 0x93B0u /*ASTC 4x4*/, 4, 4, 0, 16, block);
        CHECK(get_err() == 0x500, "ASTC upload -> GL_INVALID_ENUM, not pixels");

        // Host reports every BC format sampleable.
        trt_gl_hooks hk_caps = hk;
        hk_caps.tex_fmt_caps = 0;
        for (u32 f = TRT_GL_TEX_BC1_SRGB; f <= TRT_GL_TEX_BC7_SRGB; ++f)
          hk_caps.tex_fmt_caps |= (1u << f);
        trt_gl_set_hooks(&hk_caps);
        const u8* exts1 = get_str2(0x1F03u);
        CHECK(exts1 && strstr((const char*)exts1, "GL_ARB_texture_compression_rgtc") &&
                  strstr((const char*)exts1, "GL_ARB_texture_compression_bptc"),
              "RGTC/BPTC advertised with host caps");
        get_int(0x86A2u, &ncomp);
        int fmts[16] = {};
        get_int(0x86A3u, fmts);  // GL_COMPRESSED_TEXTURE_FORMATS
        bool has_rgtc2 = false, has_bptc = false;
        for (int i = 0; i < ncomp && i < 16; ++i) {
          has_rgtc2 = has_rgtc2 || fmts[i] == (int)TRT_GL_COMPRESSED_RG_RGTC2;
          has_bptc = has_bptc || fmts[i] == (int)TRT_GL_COMPRESSED_RGBA_BPTC_UNORM;
        }
        CHECK(ncomp == 16 && has_rgtc2 && has_bptc,
              "compressed format list includes RGTC2 and BPTC with caps");

        get_err();
        comp_img(0x0DE1u, 0, TRT_GL_COMPRESSED_RG_RGTC2, 4, 4, 0, 16, block);
        CHECK(get_err() == 0 && g_obs.last_tex_fmt == TRT_GL_TEX_BC5 &&
                  g_obs.last_tex_bytes == 16,
              "RGTC2 uploads natively as BC5");
        int internal = 0, comp_size = 0, compressed = 0;
        get_level(0x0DE1u, 0, 0x1003u, &internal);
        get_level(0x0DE1u, 0, 0x86A0u, &comp_size);
        get_level(0x0DE1u, 0, 0x86A1u, &compressed);
        CHECK(internal == (int)TRT_GL_COMPRESSED_RG_RGTC2 &&
                  comp_size == 16 && compressed == 1,
              "level query reports RGTC2 internal format and size");
        comp_img(0x0DE1u, 0, TRT_GL_COMPRESSED_RGBA_BPTC_UNORM, 8, 4, 0, 8,
                 block);
        CHECK(get_err() == 0x501,
              "BPTC imageSize below block data -> GL_INVALID_VALUE");
        comp_img(0x0DE1u, 0, TRT_GL_COMPRESSED_RGBA_BPTC_UNORM, 8, 4, 0, 32,
                 block);
        CHECK(get_err() == 0 && g_obs.last_tex_fmt == TRT_GL_TEX_BC7 &&
                  g_obs.last_tex_bytes == 32,
              "BPTC uploads natively as BC7");
        comp_sub(0x0DE1u, 0, 4, 0, 4, 4, TRT_GL_COMPRESSED_RGBA_BPTC_UNORM,
                 16, block);
        CHECK(get_err() == 0 && g_obs.last_upload_x == 4 &&
                  g_obs.last_upload_w == 4 && g_obs.last_tex_bytes == 16,
              "compressed sub-image carries its rect to the host");
        comp_sub(0x0DE1u, 0, 0, 0, 4, 4, TRT_GL_COMPRESSED_RG_RGTC2, 16,
                 block);
        CHECK(get_err() == 0x502,
              "compressed sub-image format mismatch -> GL_INVALID_OPERATION");
        trt_gl_set_hooks(&hk);  // restore caps-less hooks
      }
    }

    // glReadPixels: RGBA/UBYTE framebuffer readback through the host hook,
    // with the bridge's validation (RGB-caller guard, size cap, silent
    // zero-size, read-FBO propagation).
    {
      using p_read = void(TRT_GUEST_ABI*)(int, int, int, int, u32, u32, void*);
      using p_geterr = u32(TRT_GUEST_ABI*)(void);
      using p_genf = void(TRT_GUEST_ABI*)(int, u32*);
      using p_bindf = void(TRT_GUEST_ABI*)(u32, u32);
      auto read_px = (p_read)resolve_gl("opengl32.dll", "glReadPixels");
      auto get_err = (p_geterr)resolve_gl("opengl32.dll", "glGetError");
      auto gen_fbs = (p_genf)gpa("glGenFramebuffers");
      auto bind_fb = (p_bindf)gpa("glBindFramebuffer");
      CHECK(read_px && get_err && gen_fbs && bind_fb,
            "glReadPixels readback entry points resolve");
      if (read_px && get_err && gen_fbs && bind_fb) {
        (void)get_err();
        u8 buf[8] = {1,1,1,1,1,1,1,1};
        const int calls0 = g_obs.read_px_calls;
        read_px(7, 5, 2, 1, 0x1908u, 0x1401u, buf);
        CHECK(get_err() == 0, "glReadPixels RGBA/UNSIGNED_BYTE accepted");
        const u8 expect[8] = {10,20,30,255, 90,80,70,255};
        CHECK(g_obs.read_px_calls == calls0 + 1 &&
                  !memcmp(buf, expect, sizeof(expect)),
              "glReadPixels delivered the hook's pixels to the caller");
        u32 fb = 0;
        gen_fbs(1, &fb);
        bind_fb(0x8D40u, fb);
        read_px(7, 5, 2, 1, 0x1908u, 0x1401u, buf);
        CHECK(get_err() == 0 && g_obs.last_read_fbo == fb,
              "glReadPixels passes the bound read FBO to the hook");
        bind_fb(0x8D40u, 0);
        buf[0] = 0x77;
        read_px(7, 5, 2, 1, 0x1907u, 0x1401u, buf);
        CHECK(get_err() == 0x502 && g_obs.read_px_calls == calls0 + 2 &&
                  buf[0] == 0x77,
              "glReadPixels rejects RGB before touching the caller");
        read_px(7, 5, 2, 1, 0x1908u, 0x1403u, buf);
        CHECK(get_err() == 0x502, "glReadPixels rejects non-UBYTE types");
        read_px(7, 5, 2, 1, 0x1908u, 0x1401u, nullptr);
        CHECK(get_err() == 0x502, "glReadPixels rejects NULL pixels");
        read_px(7, 5, -1, 1, 0x1908u, 0x1401u, buf);
        CHECK(get_err() == 0x501,
              "glReadPixels negative width -> GL_INVALID_VALUE");
        read_px(0, 0, 8192, 4096, 0x1908u, 0x1401u, buf);
        CHECK(get_err() == 0x502, "glReadPixels refuses > 16M-pixel reads");
        CHECK(g_obs.read_px_calls == calls0 + 2,
              "rejected reads never reach the host hook");
        u8 zero[4] = {9,9,9,9};
        read_px(7, 5, 0, 1, 0x1908u, 0x1401u, zero);
        CHECK(get_err() == 0 && zero[0] == 9 && g_obs.read_px_calls == calls0 + 2,
              "glReadPixels zero-width is a silent no-op");
      }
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
