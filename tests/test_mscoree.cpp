// tiramisu/tests/test_mscoree.cpp
// Standalone gate for the real mscoree shim: links only module_table.cpp with
// minimal host stubs, so it runs even while other bridge work is in flight.
#include "../src/trt/trt.h"
#include "../src/trt/thunk.h"

#include <cstdio>
#include <cstring>
#include <string>

static bool g_quit = false;
static int g_quit_code = -1;

extern "C" {
void trt_bridge_post_quit(int code) { g_quit = true; g_quit_code = code; }
const char* trt_runtime_search_dir(void) { return ""; }
const trt_backend* trt_core_backend(void) { return nullptr; }
void trt_core_log(const char* line) { (void)line; }
void* trt_thunk_make(const trt_backend*, const char*, const char*,
                     const char*) { return nullptr; }
const trt_backend* trt_runtime_backend(void) { return nullptr; }
trt_resolver* trt_runtime_resolver(void) { return nullptr; }
trt_image* trt_images_find(const char*) { return nullptr; }
trt_image* trt_images_by_handle(void*) { return nullptr; }
const char* trt_images_name(void*) { return nullptr; }
trt_image* trt_load_pe(const char*, const char*, int) { return nullptr; }
void* trt_pe_find_export(const trt_backend*, const trt_resolver*,
                         const trt_image*, const char*, u16) { return nullptr; }
// Referenced by module_table.cpp's export resolution; unreachable here
// (this gate only resolves mscoree symbols from the default table).
int trt_runtime_find_dll(const char*, char*, size_t) { return 0; }
int trt_vfs_resolve_utf16(const u16*, char*, size_t) { return 0; }
int trt_vfs_stat(const char*, int*, u64*) { return 0; }
int trt_vfs_mod_overlay_count(void) { return 0; }
void* trt_dynamic_synthesize_api(const char*, const char*, u16) {
  return nullptr;
}
// Mesa backend hooks referenced by module_table.cpp's export resolution;
// unreachable here (this gate only resolves mscoree symbols).
int trt_mesa_gl_active(void) { return 0; }
int trt_mesa_vk_active(void) { return 0; }
int trt_mesa_is_wgl_wrapper_symbol(const char*) { return 0; }
int trt_mesa_is_vk_loader_symbol(const char*) { return 0; }
void* trt_mesa_gl_resolve_export(const char*) { return nullptr; }
void* trt_mesa_vk_resolve_export(const char*) { return nullptr; }
}

static int fails = 0;
#define CHECK(c, m) do { if (!(c)) { ++fails; printf("  FAIL: %s (line %d)\n", m, __LINE__); } } while (0)

int main() {
  trt_modules_register_defaults();

  int cls = -1;
  CHECK(trt_module_query("mscoree.dll", "CorExitProcess") != 0,
        "mscoree.dll is a resolvable BUILTIN module");
  CHECK(trt_symbol_class("mscoree.dll", "CorExitProcess", &cls) &&
            cls == TRT_IMPL_REAL,
        "CorExitProcess is classified REAL (not a STUB)");
  CHECK(trt_symbol_class("mscoree.dll", "_CorExeMain", &cls) &&
            cls == TRT_IMPL_NAMED_SILENT,
        "managed CLR entry stays named-silent (no CLR on console)");

  typedef void(TRT_STDCALL *exit_fn)(int);
  exit_fn fn = (exit_fn)trt_resolve_module(nullptr, "mscoree.dll",
                                           "CorExitProcess", 0);
  CHECK(fn != nullptr, "CorExitProcess resolves to a real function");
  if (fn) {
    fn(7);
    CHECK(g_quit && g_quit_code == 7,
          "CorExitProcess posts a clean guest quit with the exit code");
  }

  // _CorDllMain is BOOL-returning: without a CLR the managed module cannot be
  // initialised, so the answer is a deterministic FALSE (it used to be a void
  // landing, leaving whatever the last log call left in EAX).
  typedef int(TRT_STDCALL * dllmain_fn)(void*, unsigned long, void*);
  dllmain_fn dm = (dllmain_fn)trt_resolve_module(nullptr, "mscoree.dll",
                                                 "_CorDllMain", 0);
  CHECK(dm != nullptr, "_CorDllMain resolves to a real function");
  if (dm) {
    CHECK(dm((void*)0x400000, 1 /*DLL_PROCESS_ATTACH*/, nullptr) == 0,
          "_CorDllMain(DLL_PROCESS_ATTACH) answers FALSE deterministically");
    CHECK(dm((void*)0x400000, 0 /*DLL_PROCESS_DETACH*/, nullptr) == 1,
          "_CorDllMain(DLL_PROCESS_DETACH) answers TRUE (nothing to fail)");
    CHECK(dm((void*)0x400000, 2 /*DLL_THREAD_ATTACH*/, nullptr) == 1,
          "_CorDllMain(DLL_THREAD_ATTACH) answers TRUE (nothing to fail)");
    CHECK(dm((void*)0x400000, 3 /*DLL_THREAD_DETACH*/, nullptr) == 1,
          "_CorDllMain(DLL_THREAD_DETACH) answers TRUE (nothing to fail)");
  }

  // CorBindToRuntimeEx: 6-arg stdcall returning CLR_E_SHIM_RUNTIME and zeroing *ppv.
  typedef u32(TRT_STDCALL * bind_fn)(const u16*, const u16*, u32, const void*,
                                     const void*, void**);
  bind_fn bf = (bind_fn)trt_resolve_module(nullptr, "mscoree.dll",
                                           "CorBindToRuntimeEx", 0);
  CHECK(bf != nullptr, "CorBindToRuntimeEx resolves to a real function");
  if (bf) {
    const u16 ver[] = {'v', '4', '.', '0', '.', '3', '0', '3', '1', '9', 0};
    const u16 flav[] = {'w', 'k', 's', 0};
    void* out_ptr = (void*)0xdeadbeef;
    const u32 hr = bf(ver, flav, 0, nullptr, nullptr, &out_ptr);
    CHECK(hr == 0x80131700u && out_ptr == nullptr,
          "CorBindToRuntimeEx returns CLR_E_SHIM_RUNTIME and nulls *ppv");
    CHECK(bf(nullptr, nullptr, 0, nullptr, nullptr, nullptr) == 0x80131700u,
          "CorBindToRuntimeEx tolerates null optional pointers");
  }

  // _CorExeMain must not return into the IL stub; it posts a clean quit.
  g_quit = false;
  g_quit_code = -1;
  typedef void(TRT_STDCALL * exemain_fn)();
  exemain_fn em = (exemain_fn)trt_resolve_module(nullptr, "mscoree.dll",
                                                 "_CorExeMain", 0);
  CHECK(em != nullptr, "_CorExeMain resolves to a real function");
  if (em) {
    em();
    CHECK(g_quit && g_quit_code == 0,
          "_CorExeMain posts a clean guest quit instead of returning");
  }

  printf("  result: %s\n", fails ? "FAIL" : "ALL PASS");
  return fails ? 1 : 0;
}
