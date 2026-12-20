// tiramisu/tests/test_d3dx9.cpp
// D3DX9: the guest runs exact matrix math, texture creation from a BMP,
// sprite lifecycle, shader assembly — all through the IAT.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_d3dx.h"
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

// ---- d3d9 hook observation ----
int g_tex_count = 0;
int g_lock_count = 0;

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

// Exercise the bound host compiler contract independently of the SM2
// assembler. The fixture supplies blobs, not a GPU or a real HLSL compiler.
namespace compiler_contract {
struct Blob {
  void** vt;
  const void* data;
  size_t size;
  int releases;
};
u32 TRT_GUEST_ABI release(void* b) { ++static_cast<Blob*>(b)->releases; return 0; }
void* TRT_GUEST_ABI data(void* b) { return const_cast<void*>(static_cast<Blob*>(b)->data); }
size_t TRT_GUEST_ABI size(void* b) { return static_cast<Blob*>(b)->size; }
void* vt[] = {nullptr, nullptr, (void*)release, (void*)data, (void*)size};
constexpr u32 ps[] = {0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
constexpr u32 vs[] = {0xfffe0200, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
constexpr u32 bad[] = {0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0};
constexpr u32 text[] = {0x5f327376, 0x00305f30, 0xffff};
enum Case { Pixel, Text, WrongStage, NoEnd, Unaligned, Empty, Failed, Unbound };
Blob code, diagnostic;
Case mode;
int TRT_GUEST_ABI compile(const void* src, size_t len, const void*, const void*,
                          const void*, const char* entry, const char* profile,
                          u32 flags, u32, void** result, void** messages) {
  if (!src || len != 3 || strcmp(entry, "main") || strcmp(profile, "ps_2_0") || flags)
    return -1;
  diagnostic = {vt, "diagnostic", 11, 0};
  code = {vt, ps, sizeof ps, 0};
  if (mode == Text) code = {vt, text, sizeof text, 0};
  if (mode == WrongStage) code = {vt, vs, sizeof vs, 0};
  if (mode == NoEnd) code = {vt, bad, sizeof bad, 0};
  if (mode == Unaligned) --code.size;
  *result = mode == Empty ? nullptr : &code;
  *messages = &diagnostic;
  return mode == Failed ? (int)0x80004005u : 0;
}
bool run(Case which) {
  using Compile = int(TRT_GUEST_ABI*)(const char*, u32, const void*, const void*,
      const char*, const char*, u32, void**, void**, void**);
  auto fn = (Compile)trt_resolve_module(nullptr, "d3dx9_43.dll", "D3DXCompileShader", 0);
  if (!fn || (void*)fn == (void*)&trt_stub_thunk) return false;
  mode = which;
  void* saved = trt_d3dx_get_compiler();
  trt_d3dx_set_compiler(which == Unbound ? nullptr : (void*)compile);
  void *shader = (void*)1, *errors = (void*)1;
  const int hr = fn("src", 3, nullptr, nullptr, "main", "ps_2_0", 0,
                    &shader, &errors, nullptr);
  trt_d3dx_set_compiler(saved);
  if (which != Unbound && (diagnostic.releases != 1 ||
      code.releases != (which == Empty ? 0 : 1))) return false;
  if (which == Unbound && hr != (int)0x80004001u) return false;
  const bool success = which == Pixel;
  if (success ? (hr != 0 || errors) : (hr >= 0 || shader)) return false;
  void* blob = success ? shader : errors;
  if (!blob || blob == (void*)1) return false;
  void** methods = *(void***)blob;
  const bool valid = !success ||
      (((u32(TRT_GUEST_ABI*)(void*))methods[4])(blob) == sizeof ps &&
       !memcmp(((void*(TRT_GUEST_ABI*)(void*))methods[3])(blob), ps, sizeof ps));
  return ((u32(TRT_GUEST_ABI*)(void*))methods[2])(blob) == 0 && valid;
}
}  // namespace compiler_contract

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_d3dx9 <guest.exe>\n");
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

  // the texture path exercises the d3d9 hooks; count what arrives
  static d3d9_hooks hk{};
  hk.create_tex = [](u32, u32, u32 levels, u32, u32, void*) -> d3d9_handle {
    ++g_tex_count;
    return (d3d9_handle)(0x1000 + levels);
  };
  hk.lock = [](d3d9_handle, u32, u32, u32, void*) -> void* {
    ++g_lock_count;
    static u8 store[64 * 64 * 4 * 4];
    return store;
  };
  hk.unlock = [](d3d9_handle, void*) {};
  hk.user = nullptr;
  trt_d3d9_set_hooks(&hk);

  printf("tiramisu D3DX9 bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (d3dx9 bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x7fff)\n", (unsigned long long)ret);

  CHECK(ret & 0x001u, "MatrixIdentity exact");
  CHECK(ret & 0x002u, "MatrixMultiply exact (translate*scale)");
  CHECK(ret & 0x004u, "MatrixPerspectiveFovLH exact");
  CHECK(ret & 0x008u, "MatrixInverse exact (rotation -> transpose)");
  CHECK(ret & 0x010u, "MatrixTranspose exact");
  CHECK(ret & 0x020u, "Vec3 Normalize/Cross/Dot exact");
  CHECK(ret & 0x400u, "SM2 pixel arithmetic encodes masks, swizzles and negation");
  CHECK(ret & 0x800u, "reject out-of-range registers, bad masks, extra operands and unsupported options");
  CHECK(ret & 0x040u, "D3DXCreateTexture -> handle");
  CHECK(ret & 0x080u, "CreateTextureFromFileInMemory (BMP) -> handle");
  CHECK(ret & 0x100u, "SM2 assembly exact token stream and invalid-input diagnostic");
  CHECK(ret & 0x200u, "CreateSprite + Begin/End");
  CHECK(ret & 0x1000u, "D3DXVec3Add exact");
  CHECK(ret & 0x2000u, "D3DXVec3Subtract exact");
  CHECK(ret & 0x4000u, "D3DXVec3Scale exact");

  using namespace compiler_contract;
  CHECK(run(Pixel), "compiler preserves valid PS tokens and releases both host blobs");
  CHECK(run(Text), "compiler rejects source text");
  CHECK(run(WrongStage), "compiler rejects a vertex shader for a pixel profile");
  CHECK(run(NoEnd), "compiler rejects missing END");
  CHECK(run(Unaligned), "compiler rejects partial words");
  CHECK(run(Empty), "compiler rejects success without bytecode");
  CHECK(run(Failed), "compiler propagates errors and drops partial bytecode");
  CHECK(run(Unbound), "absent compiler clears shader output and returns E_NOTIMPL");

  // host-side: texture hooks actually fired
  CHECK(g_tex_count >= 2, "backend: 2 textures created (direct + BMP)");
  CHECK(g_lock_count >= 1, "backend: BMP pixels locked for upload");

  free(file);
  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAILURES\n", failures);
  return 1;
}
