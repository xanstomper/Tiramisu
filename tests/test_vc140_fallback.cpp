// tests/test_vc140_fallback.cpp
//
// Offline coverage for the VC++ 2015-2022 redistributable family that Unity
// IL2CPP / UE4 titles assume is preinstalled on Windows:
//   msvcp140.dll, msvcp140_1.dll, vcruntime140.dll, vcruntime140_1.dll,
//   concrt140.dll.
//
// Xbox Series S has no desktop msvcp140.dll, so every one of these modules
// must bind through the BUILTIN tables when the game does not ship its own
// copy. The tests install a system loader that resolves nothing, which is the
// exact "console has no host redist" condition, and require the listed
// high-frequency exports to still resolve to real bridge implementations
// (never the fail-visible stub).
//
// This is registration/routing coverage; the per-symbol ABI/behavior tests
// live alongside the implementations in test_telemetry_fixes.cpp.

#include "../src/trt/trt.h"

#include <cstdio>
#include <cstring>

static size_t g_pass = 0;
static size_t g_fail = 0;

static void check(bool ok, const char* name) {
  if (ok) {
    ++g_pass;
  } else {
    ++g_fail;
    fprintf(stderr, "FAIL: %s\n", name);
  }
}

// Simulates an Xbox Series S without the desktop VC++ redistributable: the
// host lookup always misses, so only the bridge tables can satisfy imports.
static void* no_host_runtime(const char*, const char*) { return nullptr; }

struct export_case {
  const char* module;
  const char* symbol;
};

int main() {
  trt_backend be{};
  trt_bridge_boot(&be);
  trt_bridge_register_kernel32();

  static const char* const k_modules[] = {
      "msvcp140.dll",   "msvcp140_1.dll",     "vcruntime140.dll",
      "vcruntime140_1.dll", "concrt140.dll",
  };
  for (const char* module : k_modules) {
    const trt_route route = trt_module_route(module);
    char label[192];
    snprintf(label, sizeof(label), "%s has a usable VC++ fallback route", module);
    check(route == TRT_ROUTE_BUILTIN || route == TRT_ROUTE_SYSTEM, label);
    snprintf(label, sizeof(label), "%s is serviceable", module);
    check(trt_module_serviceable(module) != 0, label);
  }

  // The 15 Concurrency Runtime detail helpers used to be reachable only
  // through msvcp140.dll; Unity/UE4 also import them from concrt140.dll, and
  // that module had no table at all. All entries below must resolve from the
  // module named on the left, with no host redistributable present.
  static const export_case k_exports[] = {
      // ---- msvcp140: MSVC 2019/2022 thread + condition-variable surface ----
      {"msvcp140.dll", "_Mtx_init_in_situ"},
      {"msvcp140.dll", "_Mtx_destroy_in_situ"},
      {"msvcp140.dll", "_Mtx_lock"},
      {"msvcp140.dll", "_Mtx_unlock"},
      {"msvcp140.dll", "_Cnd_init_in_situ"},
      {"msvcp140.dll", "_Cnd_wait"},
      {"msvcp140.dll", "_Cnd_timedwait"},
      {"msvcp140.dll", "_Cnd_signal"},
      {"msvcp140.dll", "_Cnd_broadcast"},
      {"msvcp140.dll", "_Thrd_hardware_concurrency"},
      {"msvcp140.dll", "_Thrd_sleep"},
      {"msvcp140.dll", "_Xtime_get_ticks"},
      {"msvcp140.dll", "_Query_perf_counter"},
      {"msvcp140.dll", "_Query_perf_frequency"},
      // ---- vcruntime140 / vcruntime140_1: C++ exception personality ----
      {"vcruntime140.dll", "__CxxFrameHandler4"},
      {"vcruntime140_1.dll", "__CxxFrameHandler4"},
      // ---- msvcp140_1: polymorphic-memory-resource defaults ----
      {"msvcp140_1.dll", "_Aligned_get_default_resource"},
      {"msvcp140_1.dll", "_Unaligned_get_default_resource"},
      // ---- concrt140: Concurrency Runtime detail helpers ----
      {"concrt140.dll", "??0task_continuation_context@Concurrency@@AEAA@XZ"},
      {"concrt140.dll", "?GetCurrentThreadId@platform@details@Concurrency@@YAJXZ"},
      {"concrt140.dll",
       "?ReportUnhandledError@_ExceptionHolder@details@Concurrency@@AEAAXXZ"},
      {"concrt140.dll",
       "?_CallInContext@_ContextCallback@details@Concurrency@@QEBAXV?"
       "$function@$$A6AXXZ@std@@_N@Z"},
      {"concrt140.dll",
       "?_Capture@_ContextCallback@details@Concurrency@@AEAAXXZ"},
      {"concrt140.dll", "?_Reset@_ContextCallback@details@Concurrency@@AEAAXXZ"},
      {"concrt140.dll",
       "?_LogCancelTask@_TaskEventLogger@details@Concurrency@@QEAAXXZ"},
      {"concrt140.dll",
       "?_LogScheduleTask@_TaskEventLogger@details@Concurrency@@QEAAX_N@Z"},
      {"concrt140.dll",
       "?_LogTaskCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ"},
      {"concrt140.dll",
       "?_LogTaskExecutionCompleted@_TaskEventLogger@details@Concurrency@@"
       "QEAAXXZ"},
      {"concrt140.dll",
       "?_LogWorkItemCompleted@_TaskEventLogger@details@Concurrency@@QEAAXXZ"},
      {"concrt140.dll",
       "?_LogWorkItemStarted@_TaskEventLogger@details@Concurrency@@QEAAXXZ"},
      {"concrt140.dll",
       "?_Release_chore@details@Concurrency@@YAXPEAU_Threadpool_chore@12@@Z"},
      {"concrt140.dll",
       "?_ReportUnobservedException@details@Concurrency@@YAXXZ"},
      {"concrt140.dll",
       "?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z"},
      // ---- the same detail helpers must stay available from msvcp140 ----
      {"msvcp140.dll",
       "?_Schedule_chore@details@Concurrency@@YAHPEAU_Threadpool_chore@12@@Z"},
      {"msvcp140.dll", "?_CallInContext@_ContextCallback@details@Concurrency@@"
                       "QEBAXV?$function@$$A6AXXZ@std@@_N@Z"},
  };

  trt_set_system_loader(&no_host_runtime);
  for (const export_case& e : k_exports) {
    void* fn = trt_resolve_module(nullptr, e.module, e.symbol, 0);
    char label[256];
    snprintf(label, sizeof(label), "no-redist fallback resolves %s!%s",
             e.module, e.symbol);
    check(fn != nullptr && fn != (void*)&trt_stub_thunk, label);
  }
  trt_set_system_loader(nullptr);

  printf("RESULT: %zu passed, %zu failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
