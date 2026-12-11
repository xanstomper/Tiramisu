// tiramisu/tests/test_shlwapi.cpp
// The shlwapi bridge: a guest runs the path-assembly work every engine
// does at boot (Combine/FindFileName/Append/StripPath/extension helpers/
// IsRelative) through the IAT, plus VFS-backed existence checks.
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_shlwapi(void);
void trt_vfs_mount(const char* drive_prefix, const char* host_path);
}

// ---- bridge entry points (STAGE 6b) ----
// The bridges are TRT_STDCALL = ms_abi (Win64) on the Linux test host — the
// same ABI the guest uses — so the guest IAT binds the bridge addresses
// DIRECTLY (exactly like the console). The old Win64->SysV asm trampolines
// are gone.
extern "C" {
void* TRT_STDCALL trt_CreateFileW(const u16*, u32, u32, void*, u32, u32, void*);
int TRT_STDCALL trt_CloseHandle(void*);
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

int failures = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_shlwapi <guest.exe>\n");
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
  trt_bridge_register_shlwapi();

  char drive[64];
  snprintf(drive, sizeof(drive), "/tmp/opencode/shlwapi-test-%d", getpid());
  mkdir(drive, 0755);  // the mount root must exist for CreateFileW
  trt_vfs_mount("c:", drive);
  {
    static const trt_named_fn k_k32_extra[] = {
        {"CreateFileW", (void*)&trt_CreateFileW},
        {"CloseHandle", (void*)&trt_CloseHandle},
    };
    trt_module_register("kernel32.dll", TRT_ROUTE_BUILTIN, k_k32_extra,
                        (int)(sizeof(k_k32_extra) / sizeof(k_k32_extra[0])));
  }

  printf("tiramisu shlwapi bridge test\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (shlwapi bound)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0x7ffff)\n", (unsigned long long)ret);

  CHECK(ret & 0x001u, "PathCombineW -> C:\\dir\\file.txt");
  CHECK(ret & 0x002u, "PathFindFileNameW -> engine.dll");
  CHECK(ret & 0x004u, "PathAppendW -> C:\\sv\\config");
  CHECK(ret & 0x008u, "PathStripPathW -> data.bin");
  CHECK(ret & 0x010u, "PathFindExtensionW -> .cfg");
  CHECK(ret & 0x020u, "PathRemoveExtensionW -> settings");
  CHECK(ret & 0x040u, "PathIsRelativeW: absolute no, relative yes");
  CHECK(ret & 0x080u, "PathFileExistsW TRUE for a file the guest created");
  CHECK(ret & 0x100u, "PathFileExistsW FALSE for a missing file");
  CHECK(ret & 0x200u, "PathIsDirectoryW: file is not a directory");
  CHECK(ret & 0x400u, "StrCmpW ordering + StrCmpIW case-insensitive");
  CHECK(ret & 0x800u, "StrStrW/StrChrW find world at offset 6");
  CHECK(ret & 0x1000u, "PathIsUNCW: UNC yes, local no");
  CHECK(ret & 0x2000u, "PathIsRootW: C:\\ yes, C:\\x no");
  CHECK(ret & 0x4000u, "UrlCanonicalizeW resolves a/../b");
  CHECK(ret & 0x8000u, "PathAppendA -> C:\\sv\\config");
  CHECK(ret & 0x10000u, "StrToIntW: 42 and -7");
  CHECK(ret & 0x20000u, "PathGetArgsW -> /a b");
  CHECK(ret & 0x40000u, "UrlIsW: http yes, local path no");

  // One-argument StrDup and the pointer-returning SHCreateMemStream: both
  // differ from their HRESULT-shaped neighbours, so pin the real signatures.
  {
    typedef u16* (TRT_GUEST_ABI * fn_strdupw)(const u16*);
    typedef char* (TRT_GUEST_ABI * fn_strdupa)(const char*);
    typedef void* (TRT_GUEST_ABI * fn_memstream)(const u8*, u32);
    const fn_strdupw dupw = (fn_strdupw)trt_resolve_module(
        nullptr, "shlwapi.dll", "StrDupW", 0);
    const fn_strdupa dupa = (fn_strdupa)trt_resolve_module(
        nullptr, "shlwapi.dll", "StrDupA", 0);
    const fn_memstream mem = (fn_memstream)trt_resolve_module(
        nullptr, "shlwapi.dll", "SHCreateMemStream", 0);
    CHECK(dupw && dupa && mem, "StrDupW/StrDupA/SHCreateMemStream resolve");
    if (dupw && dupa && mem) {
      const u16 src[] = {'h', 'i', 0};
      u16* copy = dupw(src);
      CHECK(copy && copy != src && copy[0] == 'h' && copy[1] == 'i' &&
                copy[2] == 0,
            "StrDupW(src) -> independent copy");
      char* acopy = dupa("ok");
      CHECK(acopy && acopy[0] == 'o' && acopy[1] == 'k' && acopy[2] == 0,
            "StrDupA(src) -> independent copy");
      const u8 init[] = {1, 2, 3, 4};
      void* stream = mem(init, 4);
      CHECK(stream != nullptr, "SHCreateMemStream(bytes, 4) -> IStream");
      if (stream) {
        void** vt = *(void***)stream;
        typedef i32 (TRT_GUEST_ABI * fn_read)(void*, void*, u32, u32*);
        typedef u32 (TRT_GUEST_ABI * fn_release)(void*);
        u8 buf[4] = {};
        u32 got = 0;
        CHECK(((fn_read)vt[3])(stream, buf, 4, &got) == 0 && got == 4 &&
                  buf[0] == 1 && buf[3] == 4,
              "IStream::Read returns the initial bytes");
        CHECK(((fn_release)vt[2])(stream) == 0, "IStream::Release -> 0");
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
