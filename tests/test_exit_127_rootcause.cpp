// tiramisu/tests/test_exit_127_rootcause.cpp
// Offline regression suite for exit-127 root causes:
//   1. VC++/UCRT/umbrella/API-set system runtime alias loading (bare + qualified)
//   2. System directory path normalization (downlevel, .., C:\Windows\)
//   3. GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) on bridge fns
//   4. Structured exit-127 classification, enrichment, UI wording, and persistence
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>

#include "../src/host/launch_failure.h"
#include "../src/trt/images.h"
#include "../src/trt/trt.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void check(bool cond, const char* msg) {
  ++g_checks;
  if (!cond) {
    ++g_failures;
    printf("  FAIL: %s\n", msg);
  }
}

void* dummy_alloc(size_t, u64) { return nullptr; }
int dummy_protect(void*, size_t, unsigned int) { return 0; }
void dummy_release(void*, size_t) {}
void dummy_log(const char*) {}

extern "C" {
void* TRT_STDCALL trt_LoadLibraryW(const u16* path);
void* TRT_STDCALL trt_GetProcAddress(void* handle, const char* name);
void* TRT_STDCALL trt_GetModuleHandleW(const u16* name);
int TRT_STDCALL trt_GetModuleHandleExW(u32 flags, const u16* name, void** out);
u32 TRT_STDCALL trt_GetLastError(void);
}

template <size_t N>
void to_u16(const char* ascii, u16 (&out)[N]) {
  size_t i = 0;
  for (; ascii[i] && i + 1 < N; ++i)
    out[i] = static_cast<u16>(static_cast<unsigned char>(ascii[i]));
  out[i] = 0;
}

}  // namespace

int main() {
  printf("test_exit_127_rootcause\n");

  trt_backend be{&dummy_alloc, &dummy_protect, &dummy_release, &dummy_log, nullptr};
  trt_runtime_init(&be, ".");
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();
  trt_bridge_register_winhttp();

  // ---- 1. VC++/UCRT/umbrella runtime alias loading (bare + qualified) ----
  {
    static bool msvcp_1_loaded = false;
    static bool concrt_loaded = false;
    static int unknown_queries = 0;
    static int fake_vc_sym = 0;

    trt_set_system_module_loader([](const char* module, bool allow_load) -> bool {
      if (strcmp(module, "msvcp140_atomic_wait_app.dll") == 0) {
        if (allow_load) msvcp_1_loaded = true;
        return msvcp_1_loaded;
      }
      if (strcmp(module, "concrt140_app.dll") == 0) {
        if (allow_load) concrt_loaded = true;
        return concrt_loaded;
      }
      ++unknown_queries;
      return false;
    });
    trt_set_system_loader([](const char* module, const char* symbol) -> void* {
      if (strcmp(module, "vcruntime140_1_app.dll") == 0 &&
          strcmp(symbol, "__CxxFrameHandler4") == 0) {
        return &fake_vc_sym;
      }
      return nullptr;
    });

    u16 w[256];
    to_u16("msvcp140_atomic_wait.dll", w);
    void* h_msvcp1 = trt_LoadLibraryW(w);
    check(h_msvcp1 != nullptr && msvcp_1_loaded,
          "LoadLibraryW(msvcp140_atomic_wait.dll) resolves via msvcp140_atomic_wait_app.dll");
    to_u16("vcruntime140_1.dll", w);
    void* h_vc = trt_LoadLibraryW(w);
    void* fn_cxx4 = h_vc ? trt_GetProcAddress(h_vc, "__CxxFrameHandler4") : nullptr;
    check(h_vc != nullptr && fn_cxx4 == &fake_vc_sym,
          "LoadLibraryW + GetProcAddress(vcruntime140_1.dll!__CxxFrameHandler4) resolves via alias");
    to_u16("C:\\Games\\Demo\\concrt140.dll", w);
    void* h_concrt = trt_LoadLibraryW(w);
    check(h_concrt != nullptr && concrt_loaded,
          "qualified LoadLibraryW(C:\\Games\\Demo\\concrt140.dll) falls back to concrt140_app.dll");
    to_u16("vcomp140.dll", w);
    void* h_vcomp = trt_LoadLibraryW(w);
    check(h_vcomp == nullptr && trt_GetLastError() == 126,
          "absent vcomp140_app.dll fails honestly with ERROR_MOD_NOT_FOUND");
    const int before = unknown_queries;
    to_u16("totally_unknown_game_mod.dll", w);
    void* h_unk = trt_LoadLibraryW(w);
    check(h_unk == nullptr && unknown_queries == before && trt_GetLastError() == 126,
          "unknown DLL never enters system runtime allowlist");

    trt_set_system_loader(nullptr);
    trt_set_system_module_loader(nullptr);

    check(trt_module_route("ucrtbased.dll") == TRT_ROUTE_SYSTEM,
          "ucrtbased.dll routes via ucrtbase.dll");
    check(trt_module_route("onecoreuap.dll") == TRT_ROUTE_BUILTIN ||
              trt_module_route("onecoreuap.dll") == TRT_ROUTE_SYSTEM,
          "onecoreuap.dll routes via kernelbase.dll");
    to_u16("onecoreuap.dll", w);
    check(trt_LoadLibraryW(w) != nullptr,
          "LoadLibraryW(onecoreuap.dll) succeeds offline");
  }

  // ---- 2. System directory path normalization (downlevel, .., C:\Windows\) ----
  {
    u16 w[256];
    to_u16("C:\\Windows\\System32\\downlevel\\api-ms-win-core-synch-l1-2-0.dll", w);
    void* h_dl = trt_LoadLibraryW(w);
    check(h_dl != nullptr,
          "LoadLibraryW(C:\\Windows\\System32\\downlevel\\api-ms-win-core-synch-l1-2-0.dll) succeeds");
    check(trt_GetModuleHandleW(w) == h_dl,
          "GetModuleHandleW recognizes System32\\downlevel\\ API-set path");
    to_u16("C:\\Windows\\SysWOW64\\downlevel\\api-ms-win-core-fibers-l1-1-1.dll", w);
    check(trt_LoadLibraryW(w) != nullptr,
          "LoadLibraryW recognizes SysWOW64\\downlevel\\ API-set path");
    to_u16("C:\\Windows\\System32\\..\\System32\\winhttp.dll", w);
    void* h_dotdot = trt_LoadLibraryW(w);
    check(h_dotdot != nullptr && trt_GetModuleHandleW(w) == h_dotdot,
          "LoadLibraryW/GetModuleHandleW collapse .. in System32 paths");
    to_u16("C:\\Windows\\winhttp.dll", w);
    check(trt_GetModuleHandleW(w) == h_dotdot,
          "GetModuleHandleW recognizes C:\\Windows\\ system module path");
    to_u16("C:\\Games\\UnityTitle\\api-ms-win-core-synch-l1-2-0.dll", w);
    check(trt_LoadLibraryW(w) != nullptr,
          "qualified API-set path falls back to built-in contract target");
  }

  // ---- 3. GetModuleHandleExW(FROM_ADDRESS) on bridge/synthetic functions ----
  {
    u16 w[64];
    to_u16("kernel32.dll", w);
    void* h_k32 = trt_GetModuleHandleW(w);
    void* fn_pid = h_k32 ? trt_GetProcAddress(h_k32, "GetCurrentProcessId") : nullptr;
    void* h_from = nullptr;
    const int ok = trt_GetModuleHandleExW(
        0x4u /* GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS */,
        reinterpret_cast<const u16*>(fn_pid), &h_from);
    check(ok == 1 && h_from != nullptr && trt_images_is_synthetic(h_from),
          "GetModuleHandleExW(FROM_ADDRESS) returns synthetic handle for bridge fn");
    void* fn_err = h_from ? trt_GetProcAddress(h_from, "GetLastError") : nullptr;
    check(fn_err != nullptr,
          "synthetic handle from GetModuleHandleExW(FROM_ADDRESS) works with GetProcAddress");
    int local_var = 42;
    void* h_bad = reinterpret_cast<void*>(0x1);
    const int bad_ok = trt_GetModuleHandleExW(
        0x4u, reinterpret_cast<const u16*>(&local_var), &h_bad);
    check(bad_ok == 0 && h_bad == nullptr && trt_GetLastError() == 126,
          "GetModuleHandleExW(FROM_ADDRESS) fails with ERROR_MOD_NOT_FOUND on non-module addr");
  }

  // ---- 4. Exit-127 classification, enrichment, UI wording, and persistence ----
  {
    using namespace longan;
    const char* ring_vc =
        "synth-load:winhttp.dll\n"
        "load:msvcp140_atomic_wait.dll:err=126\n"
        "synth-load:kernel32.dll\n"
        "exit:via=ExitProcess";
    const auto d_vc = launch_failure_classify_exit_127(ring_vc, nullptr, "LoadLibraryW");
    check(d_vc.kind == exit_127_kind::missing_dll &&
              d_vc.subject == "msvcp140_atomic_wait.dll" && d_vc.win32_err == 126,
          "classify_exit_127 picks missing DLL and ignores trailing exit:via/synth-load");
    const std::string det_vc = launch_failure_enrich_exit_detail(
        127, "guest ExitProcess(127)", ring_vc, nullptr, "LoadLibraryW");
    check(det_vc == "guest ExitProcess(127) - missing DLL: msvcp140_atomic_wait.dll (err 126)",
          "enrich_exit_detail formats missing DLL with Win32 error");
    check(launch_failure_is_missing_dependency(det_vc),
          "missing DLL exit-127 counts as runtime-observed missing dependency");
    launch_failure f_vc;
    f_vc.game = "DemoGame";
    f_vc.code = 127;
    f_vc.detail = det_vc;
    check(launch_failure_explanation(f_vc).find("msvcp140_atomic_wait.dll") != std::string::npos,
          "explanation names missing DLL");
    check(launch_failure_advice(f_vc).find("Visual C++ runtime depot") != std::string::npos,
          "advice recommends VC++ runtime depot for msvcp140_atomic_wait.dll");

    const std::string det_game_dll = launch_failure_enrich_exit_detail(
        127, "guest ExitProcess(127)", "load:PhysX3_x64.dll:err=126\nexit:via=ExitProcess");
    launch_failure f_game_dll;
    f_game_dll.code = 127;
    f_game_dll.detail = det_game_dll;
    check(launch_failure_advice(f_game_dll).find("PhysX3_x64.dll") != std::string::npos &&
              launch_failure_advice(f_game_dll).find("game folder") != std::string::npos,
          "advice for non-VC missing DLL points to game folder");

    const char* ring_exp =
        "stub:bink2w64.dll!BinkGetKeyFrame\n"
        "delay:dstorage.dll!DStorageGetFactory\n"
        "gmh-fail:GameAssembly.dll\n"
        "exit:via=ExitProcess";
    const auto d_exp = launch_failure_classify_exit_127(ring_exp);
    check(d_exp.kind == exit_127_kind::missing_export &&
              d_exp.subject == "dstorage.dll!DStorageGetFactory",
          "missing export outranks gmh-fail and stub entries");
    const std::string det_exp = launch_failure_enrich_exit_detail(
        127, "guest ExitProcess(127)", ring_exp);
    launch_failure f_exp;
    f_exp.code = 127;
    f_exp.detail = det_exp;
    check(launch_failure_explanation(f_exp).find("dstorage.dll!DStorageGetFactory") != std::string::npos &&
              launch_failure_advice(f_exp).find("unimplemented Windows export") != std::string::npos &&
              launch_failure_is_missing_dependency(det_exp),
          "missing export explanation/advice/dependency flag are specific");

    const std::string det_gmh = launch_failure_enrich_exit_detail(
        127, "guest ExitProcess(127)", "gmh-fail:UnityPlayer.dll\nexit:via=ExitProcess");
    launch_failure f_gmh;
    f_gmh.code = 127;
    f_gmh.detail = det_gmh;
    check(launch_failure_explanation(f_gmh).find("UnityPlayer.dll") != std::string::npos &&
              !launch_failure_is_missing_dependency(det_gmh),
          "gmh-fail names unloaded module without over-claiming missing import");

    const std::string det_stub = launch_failure_enrich_exit_detail(
        127, "guest ExitProcess(127)", "stub:bink2w64.dll!BinkGetKeyFrame\nexit:via=ExitProcess");
    launch_failure f_stub;
    f_stub.code = 127;
    f_stub.detail = det_stub;
    check(launch_failure_explanation(f_stub).find("bink2w64.dll!BinkGetKeyFrame") != std::string::npos &&
              launch_failure_is_missing_dependency(det_stub),
          "stub entry produces named unimplemented API explanation");

    const std::string det_dbg = launch_failure_enrich_exit_detail(
        127, "guest ExitProcess(127)", "synth-load:winhttp.dll\nexit:via=ExitProcess",
        "Failed to initialize Mono runtime\n");
    launch_failure f_dbg;
    f_dbg.code = 127;
    f_dbg.detail = det_dbg;
    check(det_dbg == "guest ExitProcess(127) - Failed to initialize Mono runtime" &&
              launch_failure_explanation(f_dbg).find("Failed to initialize Mono runtime") != std::string::npos,
          "guest debug message fallback populates exit-127 detail and explanation");

    const std::string det_empty = launch_failure_enrich_exit_detail(
        127, "guest ExitProcess(127)", "exit:via=ExitProcess", "");
    check(det_empty == "guest ExitProcess(127)" &&
              !launch_failure_is_missing_dependency(det_empty),
          "empty ring keeps bare ExitProcess(127) without inventing a cause");
    check(launch_failure_enrich_exit_detail(1, "guest ExitProcess(1)", ring_vc) ==
              "guest ExitProcess(1)",
          "non-127 exit codes are left untouched");

    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tiramisu_test_exit_127";
    fs::create_directories(tmp);
    launch_failure_state st = launch_failure_state::none;
    launch_failure loaded;
    check(launch_failure_store(tmp.string(), launch_failure_state::failed, f_vc) &&
              launch_failure_load(tmp.string(), &st, &loaded) &&
              st == launch_failure_state::failed &&
              loaded.detail == det_vc &&
              launch_failure_explanation(loaded).find("msvcp140_atomic_wait.dll") != std::string::npos,
          "enriched exit-127 detail round-trips through launch_failure.txt");
    fs::remove_all(tmp);
  }

  printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
