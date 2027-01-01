// tiramisu/tests/test_d3dx9_io.cpp
// D3DX9 IO port (Wine dlls/d3dx9_36/shader.c + texture.c): the guest runs
// the new shader-query / image-info / check / buffer functions through the
// IAT and returns a bitmask; the host verifies FillTexture's pixels in the
// lock buffer. Must FAIL on the old bridge and PASS on the new one.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_d3dx9.h"
#include "../src/trt/bridge_d3d9.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_d3dx9(void);
int TRT_GUEST_ABI dx_CreateTextureFromFileInMemory(void* dev, const void* data,
                                                   u32 bytes, void** out_tex);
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

// FillTexture writes through the hooks' lock buffer; the host reads it back.
u8 g_fill_store[64 * 64 * 4];

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_d3dx9_io <guest.exe>\n");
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
  trt_bridge_register_d3dx9();

  static d3d9_hooks hk{};
  hk.create_tex = [](u32, u32, u32 levels, u32, u32, void*) -> d3d9_handle {
    (void)levels;
    return (d3d9_handle)0x1001;
  };
  hk.lock = [](d3d9_handle, u32, u32, u32, void*) -> void* {
    return g_fill_store;
  };
  hk.unlock = [](d3d9_handle, void*) {};
  hk.user = nullptr;
  trt_d3d9_set_hooks(&hk);
  memset(g_fill_store, 0, sizeof(g_fill_store));

  printf("tiramisu D3DX9 IO test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3dx9_io bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x7ff)\n", (unsigned long long)ret);

  CHECK(ret & 0x001u, "GetShaderSize (vs_3_0 + CTAB comment + END = 88)");
  CHECK(ret & 0x002u, "FindShaderComment finds CTAB");
  CHECK(ret & 0x004u, "GetShaderSamplers counts 1 sampler (g_tex)");
  CHECK(ret & 0x008u, "GetShaderInputSemantics dcl_position -> POSITION/0");
  CHECK(ret & 0x010u, "GetImageInfo BMP 4x4 32bpp -> A8R8G8B8");
  CHECK(ret & 0x020u, "GetImageInfo PNG 8x6 -> A8R8G8B8");
  CHECK(ret & 0x040u, "CheckTextureRequirements clamps 0->1, 16384->8192");
  CHECK(ret & 0x080u, "GetDriverLevel == 900");
  CHECK(ret & 0x100u, "GetPixel/VertexShaderProfile ps_3_0/vs_3_0");
  CHECK(ret & 0x200u, "CreateBuffer(64) -> GetBufferSize == 64");
  CHECK(ret & 0x400u, "FillTexture runs");

  // host-side: the fill callback wrote red (B=0,G=0,R=255,A=255) into the
  // first texel of the 4x4 texture through the hooks' lock buffer.
  CHECK(g_fill_store[0] == 0 && g_fill_store[1] == 0 &&
            g_fill_store[2] == 255 && g_fill_store[3] == 255,
        "host: FillTexture pixel 0 is red (A8R8G8B8)");
  CHECK(g_fill_store[60] == 0 && g_fill_store[61] == 0 &&
            g_fill_store[62] == 255 && g_fill_store[63] == 255,
        "host: FillTexture last texel is red");

  // File-texture upload (PNG decodes to RGBA; D3DFMT_A8R8G8B8 must hold
  // B,G,R,A). A 2x2 PNG whose first texel is pure red must reach the lock
  // buffer as 00 00 FF FF, not FF 00 00 FF.
  {
    static const u8 png[] = {
        0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,
        0x49,0x48,0x44,0x52,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x02,
        0x08,0x06,0x00,0x00,0x00,0x72,0xb6,0x0d,0x24,0x00,0x00,0x00,
        0x12,0x49,0x44,0x41,0x54,0x78,0xda,0x63,0xf8,0xcf,0xc0,0xf0,
        0x1f,0x0c,0x81,0x34,0x18,0x00,0x00,0x49,0xc8,0x09,0xf7,0x03,
        0xd9,0x64,0xf1,0x00,0x00,0x00,0x00,0x49,0x45,0x4e,0x44,0xae,
        0x42,0x60,0x82,
    };
    memset(g_fill_store, 0, sizeof(g_fill_store));
    void* png_tex = nullptr;
    const int png_hr =
        dx_CreateTextureFromFileInMemory(nullptr, png, sizeof(png), &png_tex);
    CHECK(png_hr == 0 && png_tex != nullptr, "PNG file texture -> handle");
    CHECK(g_fill_store[0] == 0x00 && g_fill_store[1] == 0x00 &&
              g_fill_store[2] == 0xFF && g_fill_store[3] == 0xFF,
          "PNG red texel uploads BGRA (blue swap would be FF 00 00 FF)");
  }

  // 24-bpp BMP: rows are 4-byte aligned (stride 12 for 4 px) and store
  // B,G,R. The old path forced bpp=4 and memcpy'd 16 bytes/row, so pixel
  // 0 picked up a neighbor byte as alpha and every later row drifted.
  {
    static const u8 bmp[70] = {
        0x42, 0x4d, 0x46, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x36, 0x00, 0x00, 0x00, 0x28, 0x00,
        0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x01, 0x00,
        0x00, 0x00, 0x01, 0x00, 0x18, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xff, 0x00, 0xff, 0x00, 0xff, 0x00, 0x00, 0xff,
        0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
    };
    static const u8 want[16] = {
        0x00,0x00,0xFF,0xFF,  // red
        0x00,0xFF,0x00,0xFF,  // green
        0xFF,0x00,0x00,0xFF,  // blue
        0xFF,0xFF,0xFF,0xFF,  // white
    };
    memset(g_fill_store, 0, sizeof(g_fill_store));
    void* bmp_tex = nullptr;
    const int bmp_hr =
        dx_CreateTextureFromFileInMemory(nullptr, bmp, sizeof(bmp), &bmp_tex);
    CHECK(bmp_hr == 0 && bmp_tex != nullptr, "BMP file texture -> handle");
    CHECK(memcmp(g_fill_store, want, sizeof(want)) == 0,
          "24-bpp BMP texels upload BGRA with stride and alpha intact");
  }

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
