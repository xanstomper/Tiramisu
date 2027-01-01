// tiramisu/tests/test_guest_cxxeh.cpp
// End-to-end classic x64 C++ EH gate: a clang-built guest PE uses the real
// MSVC x64 FuncInfo/ThrowInfo metadata and catches C++ exceptions thrown via
// RaiseException(0xE06D7363). The guest's __CxxFrameHandler3 import resolves
// to the host personality; the dispatch walks the guest .pdata, matches the
// catch, unwinds the target frame (destructor), runs the catch funclet and
// resumes at its continuation.
#include "../src/trt/trt.h"
#include "../src/trt/images.h"
#include "../src/trt/pe_exports.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mman.h>
#include <unistd.h>

namespace {

int failures = 0;
#define CHECK(cond, msg)                                     \
  do {                                                       \
    if (cond) {                                              \
      printf("  PASS %s\n", msg);                            \
    } else {                                                 \
      printf("  FAIL %s\n", msg);                            \
      ++failures;                                            \
    }                                                        \
  } while (0)

struct extent {
  void* base;
  size_t len;
};
extent g_extents[64];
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
  if (g_extent_count < 64) {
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
  const size_t len =
      ((uintptr_t)base + bytes - b + page - 1) & ~(uintptr_t)(page - 1);
  return mprotect((void*)b, len, p);
}

void linux_release(void* base, size_t bytes) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
  (void)bytes;
}

void linux_log(const char* line) { printf("  [trt] %s\n", line); }

int linux_register_unwind(void* image_base, const void* pdata, u32 count) {
  (void)image_base;
  (void)pdata;
  (void)count;
  return 0;
}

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

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: test_guest_cxxeh <guest_cxxeh.exe>\n");
    return 2;
  }
  size_t size = 0;
  u8* file = read_file(argv[1], &size);
  if (!file) {
    printf("cannot read %s\n", argv[1]);
    return 2;
  }

  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 &linux_register_unwind};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();

  printf("== tiramisu C++ exception-dispatch gate (classic x64) ==\n");

  trt_resolver rs;
  trt_resolver_default(&rs);
  trt_image* img = nullptr;
  const int rc = trt_map_pe(&be, &rs, file, size, &img);
  CHECK(rc == TRT_OK, "guest C++ PE maps");
  if (rc != TRT_OK || !img) {
    printf("  map failed: %s (%s)\n", trt_errstr(rc),
           img ? img->last_detail : "no image");
    free(file);
    return 1;
  }
  CHECK(trt_seal_image(&be, img) == TRT_OK, "image sealed");
  trt_images_register_main(img, "guest_cxxeh.exe");

  void* catch_base = trt_pe_find_export(&be, &rs, img,
                                        "guest_cxxeh_catch_base", 0);
  void* multicatch = trt_pe_find_export(&be, &rs, img,
                                        "guest_cxxeh_multicatch", 0);
  CHECK(catch_base != nullptr, "guest_cxxeh_catch_base exported");
  CHECK(multicatch != nullptr, "guest_cxxeh_multicatch exported");

  if (catch_base) {
    const u64 r = trt_call_guest(catch_base, 0, 0, 0, 0);
    printf("  catch_base returned 0x%llx\n", (unsigned long long)r);
    CHECK((r & 0xffffffffull) == 0x1234ull,
          "base catch received the thrown object (Error::code == 0x1234)");
    CHECK((r >> 32) == 1ull,
          "local destructor ran during target-frame unwind");
  }
  if (multicatch) {
    const u64 a = trt_call_guest(multicatch, 0, 0, 0, 0);
    const u64 b = trt_call_guest(multicatch, 1, 0, 0, 0);
    printf("  multicatch A=0x%llx B=0x%llx\n", (unsigned long long)a,
           (unsigned long long)b);
    CHECK(a == (0x100ull | 11ull), "first catch (by value) matched ThrowA");
    CHECK(b == (0x200ull | 22ull),
          "second catch (20-byte clause stride) matched ThrowB");
  }

  free(file);
  if (failures) {
    printf("test_guest_cxxeh: %d FAILURES\n", failures);
    return 1;
  }
  printf("test_guest_cxxeh: ALL PASS\n");
  return 0;
}
