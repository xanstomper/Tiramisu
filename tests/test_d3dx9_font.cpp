// tiramisu/tests/test_d3dx9_font.cpp
// D3DX9 font/text/line/render-target port (Wine font.c, line.c, render.c,
// mesh.c CreateText): the guest creates a real bridge device and runs the
// seven functions through the IAT and their COM vtables, returning a
// bitmask; the host hooks verify the geometry and copies that actually
// reached the backend. Must FAIL on the old bridge and PASS on the new one.
//
// Build note for the coordinator: the guest imports d3dx9_43.dll
// (src/guest/d3dx9_font.def) and d3d9.dll, so it links d3dx9_font.lib and
// d3d9.lib; entry guest_d3dx9_font_main. CreateText needs the mesh
// worker's trt_d3dx9_mesh_from_data in libtrt.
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
int trt_bridge_register_d3d9(void);
int trt_bridge_register_d3dx9(void);
}

namespace {

struct extent { void* base; size_t len; };
extent g_extents[16];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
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
void linux_log(const char* line) { printf("  [trt] %s\n", line); }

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

// What the backend saw.
u32 g_next_handle = 0x1000;
int g_tex_created = 0;
int g_cube_created = 0;
int g_text_draws = 0;   // stride 28: XYZRHW|DIFFUSE|TEX1
int g_line_draws = 0;   // stride 20: XYZRHW|DIFFUSE
u32 g_text_tris = 0;
u32 g_line_tris = 0;
float g_first_text_x = -1.0f, g_first_text_y = -1.0f;
u32 g_first_text_color = 0;
int g_rt_binds = 0;
int g_copies = 0;
int g_fvf_text = 0, g_fvf_line = 0;

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_d3dx9_font <guest.exe>\n");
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
  trt_bridge_register_d3dx9();

  static d3d9_hooks hk{};
  hk.width = 1280;
  hk.height = 720;
  hk.create_tex = [](u32, u32, u32, u32, u32, void*) -> d3d9_handle {
    ++g_tex_created;
    return (d3d9_handle)(g_next_handle++);
  };
  hk.create_tex_ex = [](u32 kind, u32, u32, u32, u32, u32, u32, void*) -> u32 {
    if (kind == 8) ++g_cube_created;
    return g_next_handle++;
  };
  hk.create_buf = [](u32, u32, void*) -> d3d9_handle {
    return (d3d9_handle)(g_next_handle++);
  };
  // Null lock: the bridge's own CPU copy / scratch serves, which is what
  // the guest reads the atlas back through.
  hk.lock = [](d3d9_handle, u32, u32, u32, void*) -> void* { return nullptr; };
  hk.unlock = [](d3d9_handle, void*) {};
  hk.release = [](d3d9_handle, void*) {};
  hk.clear = [](u32, u32, float, u32, void*) {};
  hk.present = [](void*) {};  // CreateDevice refuses without a backend
  hk.set_viewport = [](const d3d9_viewport*, void*) {};
  hk.set_texture = [](u32, d3d9_handle, void*) {};
  hk.set_transform = [](u32, const float*, void*) {};
  hk.set_fvf = [](u32 fvf, void*) {
    if (fvf == 0x144u) ++g_fvf_text;
    if (fvf == 0x044u) ++g_fvf_line;
  };
  hk.set_rs = [](u32, u32, void*) {};
  hk.set_sampler = [](u32, u32, u32, void*) {};
  hk.draw = [](u32, d3d9_handle, d3d9_handle, u32, u32, u32, u32, u32, void*) {};
  hk.draw_up = [](u32 prim, const void* verts, u32 stride, u32, const void*, u32,
                  u32, u32 prim_count, void*) {
    if (prim != 4) return;  // triangle list
    if (stride == 28) {
      if (!g_text_draws && verts) {
        const float* v = (const float*)verts;
        g_first_text_x = v[0];
        g_first_text_y = v[1];
        g_first_text_color = ((const u32*)verts)[4];
      }
      ++g_text_draws;
      g_text_tris += prim_count;
    } else if (stride == 20) {
      ++g_line_draws;
      g_line_tris += prim_count;
    }
  };
  hk.set_render_target = [](u32, u32 handle, void*) {
    if (handle) ++g_rt_binds;
  };
  hk.set_depth_stencil = [](u32, void*) {};
  hk.copy_rect = [](u32, u32, int, int, u32, u32, int, int, int, int, void*) {
    ++g_copies;
  };
  hk.user = nullptr;
  trt_d3d9_set_hooks(&hk);

  printf("tiramisu D3DX9 font/line/render test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3dx9_font + d3d9 bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x7fff)\n", (unsigned long long)ret);

  CHECK(ret & 0x0001u, "CreateFontIndirectA + GetDescA + metrics");
  CHECK(ret & 0x0002u, "DrawTextA DT_CALCRECT measures exactly");
  CHECK(ret & 0x0004u, "DT_WORDBREAK wraps to three lines");
  CHECK(ret & 0x0008u, "DrawTextA draws, returns height drawn");
  CHECK(ret & 0x0010u, "GetGlyphData atlas has real 'A' coverage");
  CHECK(ret & 0x0020u, "CreateFontIndirectW + DrawTextW + GetDC");
  CHECK(ret & 0x0040u, "preload / lost / reset / QI, draws again");
  CHECK(ret & 0x0080u, "ID3DXLine state round-trips");
  CHECK(ret & 0x0100u, "line Begin/Draw/DrawTransform/End");
  CHECK(ret & 0x0200u, "RenderToSurface onto an RT, restored");
  CHECK(ret & 0x0400u, "RenderToSurface onto a plain surface");
  CHECK(ret & 0x0800u, "RenderToEnvMap cube faces");
  CHECK(ret & 0x1000u, "CreateTextA extruded mesh + adjacency");
  CHECK(ret & 0x2000u, "CreateTextW flat mesh");
  CHECK(ret & 0x4000u, "invalid arguments refused");

  // Host side: the geometry really reached the backend, at the position
  // and colour the guest asked for, and the plain-surface copy happened.
  printf("  backend: text %d draws/%u tris, line %d draws/%u tris, "
         "rt binds %d, copies %d, tex %d, cube %d\n",
         g_text_draws, g_text_tris, g_line_draws, g_line_tris, g_rt_binds,
         g_copies, g_tex_created, g_cube_created);
  CHECK(g_text_draws >= 3 && g_text_tris >= 30,
        "host: glyph quads submitted (XYZRHW|DIFFUSE|TEX1)");
  CHECK(g_first_text_x == 100.0f && g_first_text_y == 100.0f &&
            g_first_text_color == 0xFFFF8000u,
        "host: first glyph at the rect corner, in the asked colour");
  CHECK(g_line_draws == 2 && g_line_tris > 10,
        "host: dashed + transformed line ribbons submitted");
  CHECK(g_fvf_text > 0 && g_fvf_line > 0, "host: text and line FVFs set");
  CHECK(g_rt_binds >= 4, "host: render targets bound through the hook");
  CHECK(g_copies >= 1, "host: temporary target copied back to the surface");
  CHECK(g_cube_created == 1, "host: cube texture created");

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
