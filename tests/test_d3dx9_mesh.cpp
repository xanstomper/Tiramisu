// tiramisu/tests/test_d3dx9_mesh.cpp
// D3DX9 mesh/skinning/X-file/animation family (Wine dlls/d3dx9_36 mesh.c,
// skin.c, xfile.c, animation.c): the guest exercises all 34 functions
// through the IAT against a recording device vtable and returns a bitmask.
// The host also writes the .x file the guest loads by name (A and W forms)
// and checks trt_d3dx9_mesh_from_data directly.
#include "../src/trt/trt.h"
#include "d3dx_fixture.h"
#include "../src/trt/bridge_d3dx9.h"
#include "../src/trt/bridge_d3d9.h"
#include "../src/trt/bridge_d3dx9_mesh.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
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

const char* kXFile =
    "xof 0303txt 0032\n"
    "AnimTicksPerSecond { 100; }\n"
    "Frame Root {\n"
    " FrameTransformMatrix { 1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0,"
    "  0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0;; }\n"
    " Frame Arm {\n"
    "  Mesh Tri { 3; 0.0;0.0;0.0;, 1.0;0.0;0.0;, 0.0;1.0;0.0;;"
    "   1; 3;0,1,2;; }\n"
    " }\n"
    "}\n"
    "AnimationSet Walk { Animation { { Arm }"
    "  AnimationKey { 2; 2; 0; 3; 0.0,0.0,0.0;;, 100; 3; 4.0,0.0,0.0;;; }"
    " } }\n";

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
    printf("usage: test_d3dx9_mesh <guest.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  // the guest loads this by name through the A and W file forms
  if (FILE* f = fopen(fixture.file("tiramisu_d3dx9_mesh_test.x").c_str(), "wb")) {
    fwrite(kXFile, 1, strlen(kXFile), f);
    fclose(f);
  }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  fixture.mount();
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_d3dx9();

  printf("tiramisu D3DX9 mesh test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3dx9_mesh bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0xffffffff)\n",
         (unsigned long long)ret);

  static const char* kBits[32] = {
      "CreateMeshFVF quad: counts/stride/FVF",
      "CreateMesh from declaration (20-byte vertex)",
      "ComputeNormals: +Z on the quad",
      "ComputeTangentFrameEx: +X tangent, +Y binormal, mapping",
      "CreateBox 24v/12f, corner+normal, adjacency buffer",
      "CreateSphere 192 faces, pole position/normal",
      "CreateCylinder capped, radius1 at -length/2",
      "CreatePolygon hexagon radius == side",
      "CreateTorus 192 faces, outer radius",
      "CreateTeapot real geometry: spout/handle/lid extents",
      "Intersect hit: face, distance, hits buffer",
      "IntersectSubset: hit in subset 0, miss in subset 1",
      "OptimizeFaces cache order is a permutation, neighbours first",
      "OptimizeVertices first-use order",
      "WeldVertices removes exact duplicates (6 -> 4)",
      "ValidMesh accepts quad, rejects degenerate with errors",
      "CleanMesh drops the degenerate face",
      "TessellateNPatches 3 segments: 2 -> 18 faces + adjacency",
      "ConvertMeshSubsetToSingleStrip creates a real index buffer",
      "ID3DXMesh::DrawSubset uploads and draws through the device",
      "LoadMeshFromXInMemory: verts/uv/computed normal/material+texture",
      "D3DXFileCreate enum/data: Mesh nVertices via Lock",
      "LoadSkinMeshFromXof: Bone0 with 2 influences",
      "LoadMeshHierarchyFromXInMemory + FrameFind + controller",
      "CreateSkinInfoFVF + UpdateSkinnedMesh translates by bone",
      "CreateSkinInfo + ConvertToIndexedBlendedMesh weights/table",
      "CreateKeyframedAnimationSet: SRT midpoint + period",
      "CreateAnimationController AdvanceTime writes the matrix",
      "LoadMesh/Hierarchy FromXA and FromXW on a real file",
      "LoadMeshFromXResource missing resource is an honest error",
      "FrameDestroy walks frames and containers via the allocator",
      "invalid arguments fail honestly",
  };
  for (int i = 0; i < 32; ++i) CHECK(ret & ((u64)1 << i), kBits[i]);

  // host-side: the shared font-worker contract builds a real mesh
  {
    static const float verts[3][6] = {
        {0, 0, 0, 0, 0, 1}, {1, 0, 0, 0, 0, 1}, {0, 1, 0, 0, 0, 1}};
    static const unsigned short idx[3] = {0, 1, 2};
    void* mesh = nullptr;
    const int hr = trt_d3dx9_mesh_from_data((void*)0x1234, verts, 3, 0x012,
                                            idx, 1, &mesh);
    CHECK(hr == 0 && mesh != nullptr, "host: trt_d3dx9_mesh_from_data");
    CHECK(trt_d3dx9_mesh_from_data(nullptr, verts, 3, 0x012, idx, 1, &mesh) !=
              0,
          "host: mesh_from_data rejects a null device");
  }

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
