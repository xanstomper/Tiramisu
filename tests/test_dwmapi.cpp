// tiramisu/tests/test_dwmapi.cpp
// dwmapi.dll!DwmGetWindowAttribute / DwmSetWindowAttribute and the six
// D3D-era helpers.
//
// Contract under test (real Windows 11 ids):
//   get-only attribute + exact-size buffer -> S_OK + defined value
//   set-only attribute: set S_OK, get E_INVALIDARG
//   wrong/NULL buffer                      -> E_INVALIDARG (named in the log)
//   unknown attribute                      -> E_NOTIMPL (named in the log)
//   get/set attributes (37/38) round-trip through a per-HWND shadow
//   the six d3d exports behave per their contracts and are not stubs
//
// Driven host-side through the module table with the Win64 ABI, the same way
// a game's dwmapi.dll import binds. No guest PE and no window table.
#include "../src/trt/trt.h"
#include "../src/trt/bridge_dwmapi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

namespace {

char g_log[256][256];
int g_log_count = 0;
bool log_contains(const char* needle) {
  for (int i = 0; i < g_log_count; ++i)
    if (strstr(g_log[i], needle)) return true;
  return false;
}

struct extent {
  void* base;
  size_t len;
};
extent g_extents[16];
int g_extent_count = 0;

void* linux_alloc(size_t bytes, u64 preferred_base) {
  void* p = nullptr;
  if (preferred_base) {
    p = mmap(reinterpret_cast<void*>(preferred_base), bytes,
             PROT_READ | PROT_WRITE, MAP_FIXED_NOREPLACE | MAP_PRIVATE |
               MAP_ANONYMOUS,
             -1, 0);
  }
  if (!p || p == MAP_FAILED)
    p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE |
               MAP_ANONYMOUS,
             -1, 0);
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
  const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const uintptr_t b = reinterpret_cast<uintptr_t>(base) & ~(page - 1);
  const size_t len =
      ((reinterpret_cast<uintptr_t>(base) + bytes - b + page - 1) &
       ~(page - 1));
  return mprotect(reinterpret_cast<void*>(b), len, p);
}

void linux_release(void* base, size_t) {
  for (int i = 0; i < g_extent_count; ++i)
    if (g_extents[i].base == base) {
      munmap(base, g_extents[i].len);
      g_extents[i].base = nullptr;
      return;
    }
}

void linux_log(const char* line) {
  printf("  [trt] %s\n", line);
  if (g_log_count < 256)
    snprintf(g_log[g_log_count++], sizeof(g_log[0]), "%s", line);
}

int failures = 0;
#define CHECK(cond, msg)                              \
  do {                                                \
    if (cond)                                         \
      printf("  PASS %s\n", msg);                     \
    else {                                            \
      printf("  FAIL %s\n", msg);                     \
      ++failures;                                     \
    }                                                 \
  } while (0)

typedef int (TRT_GUEST_ABI* fn_get)(u64, u32, void*, u32);
typedef int (TRT_GUEST_ABI* fn_set)(u64, u32, const void*, u32);
typedef int (TRT_GUEST_ABI* fn_color)(u32*, int*);
typedef int (TRT_GUEST_ABI* fn_blur)(u64, const void*);
typedef int (TRT_GUEST_ABI* fn_flush)(void);
typedef int (TRT_GUEST_ABI* fn_compose)(int*);
typedef int (TRT_GUEST_ABI* fn_extend)(u64, const void*);
typedef int (TRT_GUEST_ABI* fn_defproc)(u64, u32, u64, i64, i64*);

constexpr i32 E_INVALIDARG = 0x80070057;
constexpr i32 E_NOTIMPL = 0x80004001;

struct rect {
  i32 l, t, r, b;
};

int count_dwmapi_exports() {
  int n = 0;
  char mod[128], sym[256];
  int cls = -1, route = -1;
  const int total = trt_module_export_count();
  for (int i = 0; i < total; ++i) {
    if (!trt_module_export_at(i, mod, sizeof(mod), sym, sizeof(sym), &cls,
                              &route))
      continue;
    if (strcmp(mod, "dwmapi.dll") == 0) ++n;
  }
  return n;
}

bool is_real(const char* sym) {
  int cls = -1;
  return trt_symbol_class("dwmapi.dll", sym, &cls) && cls == TRT_IMPL_REAL;
}

}  // namespace

int main() {
  trt_backend be{&linux_alloc, &linux_protect, &linux_release, &linux_log,
                 nullptr};
  trt_bridge_boot(&be);  // calls trt_bridge_register_d3d -> dwmapi BUILTIN

  CHECK(trt_module_route("dwmapi.dll") == TRT_ROUTE_BUILTIN,
        "dwmapi.dll is BUILTIN after boot (single registration)");
  CHECK(count_dwmapi_exports() == 8,
        "dwmapi.dll exposes all 8 exports after boot");
  CHECK(trt_bridge_register_dwmapi() == 0,
        "trt_bridge_register_dwmapi returns 0");
  CHECK(count_dwmapi_exports() == 8,
        "re-registering BUILTIN keeps all 8 exports (no replace/drop)");

  auto get = reinterpret_cast<fn_get>(
      trt_resolve_module(nullptr, "dwmapi.dll", "DwmGetWindowAttribute", 0));
  auto set = reinterpret_cast<fn_set>(
      trt_resolve_module(nullptr, "dwmapi.dll", "DwmSetWindowAttribute", 0));
  CHECK(get != nullptr && set != nullptr,
        "DwmGetWindowAttribute + DwmSetWindowAttribute resolve");
  CHECK(get != (void*)trt_stub_thunk && set != (void*)trt_stub_thunk,
        "both resolve from the bridge table, not the stub thunk");
  CHECK(is_real("DwmGetWindowAttribute") && is_real("DwmSetWindowAttribute"),
        "both impl class is REAL");
  if (!get || !set) {
    printf("RESULT: %d FAIL\n", failures + 1);
    return 1;
  }

  // ---- the six d3d exports are live and REAL ----
  auto resolve = [](const char* s) {
    return trt_resolve_module(nullptr, "dwmapi.dll", s, 0);
  };
  const char* six[] = {"DwmGetColorizationColor", "DwmEnableBlurBehindWindow",
                       "DwmFlush", "DwmIsCompositionEnabled",
                       "DwmExtendFrameIntoClientArea", "DwmDefWindowProc"};
  for (const char* s : six) {
    void* p = resolve(s);
    char msg[160];
    snprintf(msg, sizeof(msg), "live REAL export: %s", s);
    CHECK(p != nullptr && p != (void*)trt_stub_thunk && is_real(s), msg);
  }

  u32 v = 0xDEADBEEFu;
  rect r{};

  // ---- get-only 9 EXTENDED_FRAME_BOUNDS: S_OK sane RECT ----
  CHECK(get(0x1111, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)) == 0 &&
            r.r > r.l && r.b > r.t,
        "get(9 EXTENDED_FRAME_BOUNDS, 16B) -> S_OK sane RECT");
  CHECK(get(0x1111, DWMWA_EXTENDED_FRAME_BOUNDS, &r, 4) ==
            E_INVALIDARG,
        "get(9, 4B) -> E_INVALIDARG (RECT needs 16)");
  CHECK(get(0x1111, DWMWA_EXTENDED_FRAME_BOUNDS, nullptr, 16) ==
            E_INVALIDARG,
        "get(9, NULL out, 16B) -> E_INVALIDARG");

  // ---- get-only 14 CLOAKED: 0; set must be rejected ----
  u32 cloaked = 0xDEADBEEFu;
  CHECK(get(0x1111, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)) == 0 &&
            cloaked == 0,
        "get(14 CLOAKED, 4B) -> S_OK 0");
  CHECK(set(0x1111, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)) ==
            E_INVALIDARG,
        "set(14 CLOAKED, 4B) -> E_INVALIDARG (get-only)");

  // ---- set-only 12 EXCLUDED_FROM_PEEK: set S_OK, get rejects ----
  u32 peek = 1;
  CHECK(set(0x1111, DWMWA_EXCLUDED_FROM_PEEK, &peek, sizeof(peek)) == 0,
        "set(12 EXCLUDED_FROM_PEEK, 4B) -> S_OK");
  CHECK(get(0x1111, DWMWA_EXCLUDED_FROM_PEEK, &v, sizeof(v)) ==
            E_INVALIDARG,
        "get(12, 4B) -> E_INVALIDARG (set-only)");
  CHECK(get(0x1111, DWMWA_EXCLUDED_FROM_PEEK, &v, 16) == E_INVALIDARG,
        "get(12, 16B) -> E_INVALIDARG (BOOL needs 4, not 16)");

  // ---- set-only 20 USE_IMMERSIVE_DARK_MODE ----
  u32 dark = 1;
  CHECK(set(0x1111, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark,
            sizeof(dark)) == 0,
        "set(20 USE_IMMERSIVE_DARK_MODE, 4B) -> S_OK");
  CHECK(get(0x1111, DWMWA_USE_IMMERSIVE_DARK_MODE, &v, sizeof(v)) ==
            E_INVALIDARG,
        "get(20, 4B) -> E_INVALIDARG (set-only)");

  // ---- set-only 33..36: set S_OK, get rejects ----
  const u32 colors[] = {0xFF000000u, 0xFF00FF00u, 0x0000FFFFu,
                        0xFFFFFFFFu};
  const u32 ids[] = {DWMWA_WINDOW_CORNER_PREFERENCE, DWMWA_BORDER_COLOR,
                    DWMWA_CAPTION_COLOR, DWMWA_TEXT_COLOR};
  for (int i = 0; i < 4; ++i) {
    char msg[128];
    snprintf(msg, sizeof(msg), "set(%u, 4B) -> S_OK", ids[i]);
    CHECK(set(0x1111, ids[i], &colors[i], sizeof(colors[i])) == 0, msg);
    snprintf(msg, sizeof(msg), "get(%u, 4B) -> E_INVALIDARG", ids[i]);
    CHECK(get(0x1111, ids[i], &v, sizeof(v)) == E_INVALIDARG, msg);
  }

  // ---- 1 NCRENDERING_ENABLED get-only, 2 NCRENDERING_POLICY set-only ----
  u32 enabled = 0;
  CHECK(get(0x1111, DWMWA_NCRENDERING_ENABLED, &enabled, sizeof(enabled)) ==
            0 && enabled == 1,
        "get(1 NCRENDERING_ENABLED, 4B) -> S_OK 1");
  CHECK(set(0x1111, DWMWA_NCRENDERING_ENABLED, &enabled, sizeof(enabled)) ==
            E_INVALIDARG,
        "set(1, 4B) -> E_INVALIDARG (get-only)");
  u32 policy = 0;
  CHECK(get(0x1111, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy)) ==
            E_INVALIDARG,
        "get(2 NCRENDERING_POLICY, 4B) -> E_INVALIDARG (set-only)");
  CHECK(set(0x1111, DWMWA_NCRENDERING_POLICY, &policy, sizeof(policy)) == 0,
        "set(2, 4B) -> S_OK");

  // ---- 37/38 get+set round-trip through the per-HWND shadow ----
  u32 thickness = 0;
  CHECK(get(0x1111, DWMWA_VISIBLE_FRAME_BORDER_THICKNESS, &thickness,
            sizeof(thickness)) == 0 && thickness == 0,
        "get(37, 4B) default -> S_OK 0");
  thickness = 7;
  CHECK(set(0x1111, DWMWA_VISIBLE_FRAME_BORDER_THICKNESS, &thickness,
            sizeof(thickness)) == 0,
        "set(37, 4B) -> S_OK");
  CHECK(get(0x1111, DWMWA_VISIBLE_FRAME_BORDER_THICKNESS, &thickness,
            sizeof(thickness)) == 0 && thickness == 7,
        "set(37) round-trips");
  u32 backdrop = 0;
  CHECK(get(0x1111, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop)) ==
            0 && backdrop == 0,
        "get(38, 4B) default -> S_OK 0");
  backdrop = 3;
  CHECK(set(0x1111, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop,
            sizeof(backdrop)) == 0,
        "set(38, 4B) -> S_OK");
  CHECK(get(0x1111, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop,
            sizeof(backdrop)) == 0 && backdrop == 3,
        "set(38) round-trips");

  // per-HWND isolation: window B must not see window A's shadowed value
  u32 other = 0xDEADBEEFu;
  CHECK(get(0x2222, DWMWA_VISIBLE_FRAME_BORDER_THICKNESS, &other,
            sizeof(other)) == 0 && other == 0,
        "shadow state is per-HWND");

  // ---- size/NULL failures are E_INVALIDARG and named ----
  CHECK(get(0x1111, DWMWA_EXTENDED_FRAME_BOUNDS, &r, 12) == E_INVALIDARG,
        "get(9, 12B) -> E_INVALIDARG");
  CHECK(set(0x1111, DWMWA_EXTENDED_FRAME_BOUNDS, &v, 8) == E_INVALIDARG,
        "set(9, 8B) -> E_INVALIDARG");
  CHECK(set(0x1111, DWMWA_EXTENDED_FRAME_BOUNDS, nullptr, 16) ==
            E_INVALIDARG,
        "set(9, NULL, 16B) -> E_INVALIDARG");
  CHECK(get(0x1111, DWMWA_CLOAKED, nullptr, 4) == E_INVALIDARG,
        "get(14, NULL, 4B) -> E_INVALIDARG");

  // ---- unknown attributes: E_NOTIMPL and named ----
  CHECK(get(0x1111, 0x7FFFFFFFu, &v, 4) == E_NOTIMPL,
        "unknown get attribute -> E_NOTIMPL");
  CHECK(set(0x1111, 0x7FFFFFFFu, &v, 4) == E_NOTIMPL,
        "unknown set attribute -> E_NOTIMPL");
  CHECK(get(0x1111, 18, &v, 4) == E_NOTIMPL,
        "header gap 18 -> E_NOTIMPL (no invented id)");
  CHECK(log_contains("DwmGetWindowAttribute") && log_contains("E_NOTIMPL"),
        "unknown get is named in the log");
  CHECK(log_contains("DwmSetWindowAttribute") && log_contains("E_INVALIDARG"),
        "set failures are named in the log");

  // ---- the six d3d exports: contract behavior ----
  auto color = reinterpret_cast<fn_color>(
      trt_resolve_module(nullptr, "dwmapi.dll", "DwmGetColorizationColor", 0));
  auto compose = reinterpret_cast<fn_compose>(
      trt_resolve_module(nullptr, "dwmapi.dll", "DwmIsCompositionEnabled", 0));
  auto extend = reinterpret_cast<fn_extend>(
      trt_resolve_module(nullptr, "dwmapi.dll",
                         "DwmExtendFrameIntoClientArea", 0));
  auto defproc = reinterpret_cast<fn_defproc>(
      trt_resolve_module(nullptr, "dwmapi.dll", "DwmDefWindowProc", 0));
  auto blur = reinterpret_cast<fn_blur>(
      trt_resolve_module(nullptr, "dwmapi.dll", "DwmEnableBlurBehindWindow", 0));
  auto flush = reinterpret_cast<fn_flush>(
      trt_resolve_module(nullptr, "dwmapi.dll", "DwmFlush", 0));

  u32 win_color = 0;
  int win_opaque = 0;
  CHECK(color && color(nullptr, &win_opaque) == E_INVALIDARG,
        "DwmGetColorizationColor(NULL color) -> E_INVALIDARG");
  CHECK(color && color(&win_color, nullptr) == E_INVALIDARG,
        "DwmGetColorizationColor(NULL opaque) -> E_INVALIDARG");
  CHECK(color && color(&win_color, &win_opaque) == 0 &&
            win_color == 0xFF0078D7u && win_opaque == 1,
        "DwmGetColorizationColor -> S_OK accent/opaque");

  int enabled_int = 0;
  CHECK(compose && compose(nullptr) == E_INVALIDARG,
        "DwmIsCompositionEnabled(NULL) -> E_INVALIDARG");
  CHECK(compose && compose(&enabled_int) == 0 && enabled_int == 1,
        "DwmIsCompositionEnabled -> S_OK 1");

  CHECK(extend && extend(0x1111, nullptr) == E_INVALIDARG,
        "DwmExtendFrameIntoClientArea(NULL margins) -> E_INVALIDARG");
  CHECK(extend && extend(0x1111, &thickness) == 0,
        "DwmExtendFrameIntoClientArea(valid) -> S_OK");

  i64 result = -1;
  CHECK(defproc && defproc(0x1111, 0, 0, 0, nullptr) == E_INVALIDARG,
        "DwmDefWindowProc(NULL result) -> E_INVALIDARG");
  CHECK(defproc && defproc(0x1111, 0, 0, 0, &result) == 0 && result == 0,
        "DwmDefWindowProc -> S_OK result 0");

  CHECK(blur && blur(0x1111, nullptr) == E_NOTIMPL,
        "DwmEnableBlurBehindWindow -> E_NOTIMPL (no blur surface)");
  CHECK(flush && flush() == 0, "DwmFlush -> S_OK");

  if (failures == 0) {
    printf("RESULT: ALL PASS\n");
    return 0;
  }
  printf("RESULT: %d FAIL\n", failures);
  return 1;
}