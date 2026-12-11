// tiramisu/tests/test_propsys.cpp
// The propsys bridge: a guest runs the in-memory IPropertyStore round-trip
// plus the PropVariantTo* conversion family through the IAT, and the host
// calls one converter directly.
#include "../src/trt/trt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_ole(void);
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
void linux_log(const char* s) { (void)s; }

u8* read_file(const char* path, size_t* size_out) {
  FILE* f = fopen(path, "rb");
  if (!f) return nullptr;
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0) { fclose(f); return nullptr; }
  u8* buf = (u8*)malloc((size_t)n ? (size_t)n : 1);
  if (!buf) { fclose(f); return nullptr; }
  if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    fclose(f);
    return nullptr;
  }
  fclose(f);
  *size_out = (size_t)n;
  return buf;
}

u64 win64_call(void* fn, u64 a0, u64 a1, u64 a2) {
  u64 ret = 0;
  u64 args[3] = {a0, a1, a2};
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
    printf("usage: test_propsys <guest.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) { printf("cannot read %s\n", argv[1]); return 2; }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();  // also registers sys_extras (propsys)
  trt_bridge_register_ole();

  printf("tiramisu propsys bridge test\n");

  // propsys.dll routes BUILTIN (registered by sys_extras)
  CHECK(trt_module_route("propsys.dll") == TRT_ROUTE_BUILTIN,
        "propsys.dll routes BUILTIN");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest PE maps (propsys bound through the IAT)");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s\n", trt_errstr(rc));
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed (W^X)");

  const u64 ret = win64_call(img->base + img->entry_rva, 0, 0, 0);
  printf("  guest returned 0x%llx (want 0xfff)\n", (unsigned long long)ret);

  CHECK(ret & 0x001u, "PSCreateMemoryPropertyStore -> S_OK, non-null");
  CHECK(ret & 0x002u, "IPropertyStore Set/Get round-trip (VT_I4 42), count 1");
  CHECK(ret & 0x004u, "PropVariantToInt32(VT_I4 42) -> 42");
  CHECK(ret & 0x008u, "PropVariantToInt64(VT_I8) -> value");
  CHECK(ret & 0x010u, "PropVariantToString(VT_LPWSTR) -> hello");
  CHECK(ret & 0x020u, "PropVariantToBSTR(VT_LPWSTR) -> BSTR hi");
  CHECK(ret & 0x040u, "PropVariantToBoolean(VT_BOOL -1) -> 1");
  CHECK(ret & 0x080u, "PropVariantToDouble(VT_R8 2.5) bit-exact");
  CHECK(ret & 0x100u, "PropVariantToFileTime -> value");
  CHECK(ret & 0x200u, "PropVariantToUInt32(VT_UI4 3000000000) -> value");
  CHECK(ret & 0x400u, "PropVariantToStringAlloc(VT_I4 123) -> 123");
  CHECK(ret & 0x800u, "PropVariantToGUID(VT_CLSID) -> 16 bytes");

  // host-side: one converter called directly (VT_I4 7 -> 7)
  {
    typedef i32 (TRT_GUEST_ABI * fn_toi32)(const void*, i32*);
    const fn_toi32 f = (fn_toi32)trt_resolve_module(
        nullptr, "propsys.dll", "PropVariantToInt32", 0);
    CHECK(f != nullptr, "propsys!PropVariantToInt32 resolves");
    if (f) {
      // PROPVARIANT: vt u16@0, value at offset 8
      u8 pv[24];
      memset(pv, 0, sizeof(pv));
      const u16 vt = 3;
      const i32 val = 7;
      memcpy(pv + 0, &vt, 2);
      memcpy(pv + 8, &val, 4);
      i32 out = 0;
      CHECK(f(pv, &out) == 0 && out == 7,
            "host: PropVariantToInt32(VT_I4 7) -> 7");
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
