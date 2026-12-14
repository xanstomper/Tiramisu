// tiramisu/tests/test_d3dx9_surface.cpp
// D3DX9 cube/volume/surface load+save, TX fill, normal maps, SH cube
// projection and FVF helpers (Wine dlls/d3dx9_36/texture.c + surface.c +
// volume.c + preshader.c + mesh.c): the guest runs them through the IAT
// with real pixel checks and returns a bitmask; the host additionally
// verifies every cube face upload, which the guest cannot read back
// because the d3d9 bridge shares one CPU copy across faces.
// Must FAIL on the old bridge and PASS on the new one.
#include "../src/trt/trt.h"
#include "d3dx_fixture.h"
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
int trt_bridge_register_d3d9(void);
int trt_bridge_register_res(void);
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


// Subresource uploads observed through the hooks (cube faces, mips).
struct upload { u32 handle, face, level; u8 px[4]; };
upload g_uploads[512];
int g_upload_count = 0;

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  D3dxFixture fixture;
  if (argc < 2) {
    printf("usage: test_d3dx9_surface <guest.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  fixture.mount();
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_res();
  trt_bridge_register_d3d9();
  trt_bridge_register_d3dx9();

  // No create/lock hooks: the bridge's own CPU copies serve the locks,
  // exactly as offline.  present is what CreateDevice requires, and
  // unlock_sub is how the host sees each cube face / mip upload.
  static d3d9_hooks hk{};
  hk.width = 1280;
  hk.height = 720;
  hk.present = [](void*) {};
  hk.unlock_sub = [](u32 handle, u32 face, u32 level, u32, u32,
                     const void* bits, u32 bytes, void*) {
    if (!bits || bytes < 4 || g_upload_count >= 512) return;
    upload& u = g_uploads[g_upload_count++];
    u.handle = handle;
    u.face = face;
    u.level = level;
    memcpy(u.px, bits, 4);
  };
  trt_d3d9_set_hooks(&hk);

  printf("tiramisu D3DX9 surface test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3dx9_surface bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0xffff)\n", (unsigned long long)ret);

  CHECK(ret & 0x0001u, "FVF/declaration helpers exact");
  CHECK(ret & 0x0002u, "LoadSurfaceFromMemory rect/key/conversion");
  CHECK(ret & 0x0004u, "LoadSurfaceFromFileInMemory BMP + info");
  CHECK(ret & 0x0008u, "POINT and LINEAR scaling");
  CHECK(ret & 0x0010u, "cube DDS in memory");
  CHECK(ret & 0x0020u, "volume DDS in memory, both slices");
  CHECK(ret & 0x0040u, "FillTextureTX preshader texels + constant");
  CHECK(ret & 0x0080u, "FillCubeTextureTX + FillVolumeTextureTX");
  CHECK(ret & 0x0100u, "ComputeNormalMap flat + gradient");
  CHECK(ret & 0x0200u, "SHProjectCubeMap constant cube");
  CHECK(ret & 0x0400u, "LoadVolumeFromMemory + FromVolume");
  CHECK(ret & 0x0800u, "SaveVolume DDS round trip + PNG");
  CHECK(std::filesystem::is_regular_file(fixture.file("ansi.bmp")) &&
        std::filesystem::is_regular_file(fixture.file("tiramisu-d3dx9-surface-test.bmp")) &&
        std::filesystem::is_regular_file(fixture.file("tiramisu-d3dx9-surface-test.dds")),
        "BMP A/W and DDS created on the mounted drive");
  CHECK(ret & 0x1000u, "file round trips surface/volume");
  CHECK(ret & 0x2000u, "cube/volume FromFile + FromFileEx");
  CHECK(ret & 0x4000u, "invalid arguments fail cleanly");
  CHECK(ret & 0x8000u, "DXT1 DDS decoded");

  // Host-side: the cube DDS faces are solid BGRA (f*30, 200-f*30,
  // 10+f*40, 255); each must have been uploaded at level 0.
  for (u32 f = 0; f < 6; ++f) {
    bool seen = false;
    for (int i = 0; i < g_upload_count; ++i) {
      const upload& u = g_uploads[i];
      if (u.face == f && u.level == 0 && u.px[0] == f * 30 &&
          u.px[1] == 200 - f * 30 && u.px[2] == 10 + f * 40 && u.px[3] == 255)
        seen = true;
    }
    char msg[64];
    snprintf(msg, sizeof(msg), "host: cube face %u uploaded with its pixels", f);
    CHECK(seen, msg);
  }

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
