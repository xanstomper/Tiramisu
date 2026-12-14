// tiramisu/tests/test_d3dx9_effect.cpp
// D3DX9 effects / effect compiler / pool / constant tables (Wine
// dlls/d3dx9_36/effect.c + shader.c): the guest parses a real .fx through
// the IAT, round-trips parameters, applies pass states to a recording
// device, shares a pooled parameter, round-trips the compiler, reads the
// effect file this test writes, and parses/uploads a byte-exact CTAB.
// Returns a bitmask. Must FAIL on the old bridge and PASS on the new one.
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
    printf("usage: test_d3dx9_effect <guest.exe>\n");
    return 2;
  }
  // The effect the guest's FromFile forms read.
  FILE* fx = fopen(fixture.file("tiramisu_d3dx9_effect_test.fx").c_str(), "wb");
  if (!fx) { printf("cannot write the effect test file\n"); return 2; }
  fputs("float g_gain = 1.5;\n"
        "float4 PS() : COLOR { return g_gain; }\n"
        "technique FileTech { pass P { ZEnable = true;"
        " PixelShader = compile ps_2_0 PS(); } }\n",
        fx);
  fclose(fx);

  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  fixture.mount();
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_d3dx9();

  printf("tiramisu D3DX9 effect test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3dx9_effect bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x3ffff)\n", (unsigned long long)ret);

  CHECK(ret & (1u << 0), "CreateEffectEx parses .fx (10 params, 2 techniques, 2 functions)");
  CHECK(ret & (1u << 1), "parameter desc, semantic lookup, annotations");
  CHECK(ret & (1u << 2), "declared defaults (#define, vector, string, array)");
  CHECK(ret & (1u << 3), "set/get matrix, transpose, vector, array element");
  CHECK(ret & (1u << 4), "technique/pass/function descs, validation, parameter use");
  CHECK(ret & (1u << 5), "Begin/BeginPass apply render/sampler/texture state");
  CHECK(ret & (1u << 6), "effect pool shares a shared parameter");
  CHECK(ret & (1u << 7), "effect compiler: literals, effect round-trip, no fake bytecode without the host compiler");
  CHECK(ret & (1u << 8), "DisassembleEffect names techniques, passes, parameters");
  CHECK(ret & (1u << 9), "CreateEffectFromFile A/W and ExA/ExW");
  CHECK(ret & (1u << 10), "CreateEffectCompilerFromFile A/W");
  CHECK(ret & (1u << 11), "resource forms fail cleanly with no such resource");
  CHECK(ret & (1u << 12), "invalid arguments, missing file, binary .fxo named failures");
  CHECK(ret & (1u << 13), "CTAB Ex header, creator, enumeration");
  CHECK(ret & (1u << 14), "CTAB constant descs, defaults, sampler index, element");
  CHECK(ret & (1u << 15), "CTAB SetMatrix/Vector/Float/Defaults register uploads");
  CHECK(ret & (1u << 16), "struct members alias parameter storage");
  CHECK(ret & (1u << 17), "parameter blocks and CloneEffect");

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
