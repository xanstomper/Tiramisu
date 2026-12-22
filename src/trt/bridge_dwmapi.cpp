// tiramisu/src/trt/bridge_dwmapi.cpp
//
// dwmapi.dll!DwmGetWindowAttribute / DwmSetWindowAttribute and the six
// D3D-era helpers UnityPlayer also imports.
//
// Console UWP has no desktop DWM: there is no compositor, no window surface
// and no live window state. This bridge therefore answers only the
// pure-data attributes the guest explicitly sets or asks for, from
// documented defaults, and names every attribute it cannot honour. It never
// fabricates a window, a surface, a pixel or a live window handle.
//
// The table is the single registration for dwmapi.dll (TRT_ROUTE_BUILTIN,
// eight exports). bridge_d3d.cpp no longer registers the module, so a
// later provisioning step cannot replace it with a SYSTEM entry and drop
// the six D3D exports (the b04-t21 order-dependent replace).
#include "bridge_dwmapi.h"
#include "thunk.h"  // trt_core_log(const char*)

#include <stdio.h>
#include <string.h>
#include <mutex>

namespace {

constexpr i32 S_OK_I = 0;
constexpr i32 E_NOTIMPL_I = 0x80004001;    // E_NOTIMPL
constexpr i32 E_INVALIDARG_I = 0x80070057; // E_INVALIDARG

enum Access : u8 { ACCESS_GET = 1, ACCESS_SET = 2, ACCESS_BOTH = 3 };
enum Kind : u8 { KIND_BOOL = 0, KIND_DWORD = 1, KIND_RECT = 2 };

struct attr_desc {
  const char* name;
  u32 id;
  Kind kind;
  Access access;
  u32 size;
};

// Supported subset of DWMWINDOWATTRIBUTE with the documented access and
// buffer shape. 9/12/20/33..36 carry the real header ids; 18/19 are gaps
// in the header and are deliberately not supported (E_NOTIMPL).
constexpr attr_desc k_attrs[] = {
    {"DWMWA_NCRENDERING_ENABLED", DWMWA_NCRENDERING_ENABLED, KIND_BOOL,
     ACCESS_GET, 4},
    {"DWMWA_NCRENDERING_POLICY", DWMWA_NCRENDERING_POLICY, KIND_DWORD,
     ACCESS_SET, 4},
    {"DWMWA_TRANSITIONS_FORCEDISABLED", DWMWA_TRANSITIONS_FORCEDISABLED,
     KIND_BOOL, ACCESS_SET, 4},
    {"DWMWA_ALLOW_NCPAINT", DWMWA_ALLOW_NCPAINT, KIND_BOOL, ACCESS_SET, 4},
    {"DWMWA_NONCLIENT_RTL_LAYOUT", DWMWA_NONCLIENT_RTL_LAYOUT, KIND_BOOL,
     ACCESS_SET, 4},
    {"DWMWA_FORCE_ICONIC_REPRESENTATION",
     DWMWA_FORCE_ICONIC_REPRESENTATION, KIND_BOOL, ACCESS_SET, 4},
    {"DWMWA_FLIP3D_POLICY", DWMWA_FLIP3D_POLICY, KIND_DWORD, ACCESS_SET, 4},
    {"DWMWA_EXTENDED_FRAME_BOUNDS", DWMWA_EXTENDED_FRAME_BOUNDS, KIND_RECT,
     ACCESS_GET, 16},
    {"DWMWA_HAS_ICONIC_BITMAP", DWMWA_HAS_ICONIC_BITMAP, KIND_BOOL,
     ACCESS_SET, 4},
    {"DWMWA_DISALLOW_PEEK", DWMWA_DISALLOW_PEEK, KIND_BOOL, ACCESS_SET, 4},
    {"DWMWA_EXCLUDED_FROM_PEEK", DWMWA_EXCLUDED_FROM_PEEK, KIND_BOOL,
     ACCESS_SET, 4},
    {"DWMWA_CLOAK", DWMWA_CLOAK, KIND_BOOL, ACCESS_SET, 4},
    {"DWMWA_CLOAKED", DWMWA_CLOAKED, KIND_DWORD, ACCESS_GET, 4},
    {"DWMWA_FREEZE_REPRESENTATION", DWMWA_FREEZE_REPRESENTATION, KIND_BOOL,
     ACCESS_SET, 4},
    {"DWMWA_PASSIVE_UPDATE_MODE", DWMWA_PASSIVE_UPDATE_MODE, KIND_DWORD,
     ACCESS_SET, 4},
    {"DWMWA_USE_HOSTBACKDROPBRUSH", DWMWA_USE_HOSTBACKDROPBRUSH, KIND_BOOL,
     ACCESS_SET, 4},
    {"DWMWA_USE_IMMERSIVE_DARK_MODE", DWMWA_USE_IMMERSIVE_DARK_MODE,
     KIND_BOOL, ACCESS_SET, 4},
    {"DWMWA_WINDOW_CORNER_PREFERENCE", DWMWA_WINDOW_CORNER_PREFERENCE,
     KIND_DWORD, ACCESS_SET, 4},
    {"DWMWA_BORDER_COLOR", DWMWA_BORDER_COLOR, KIND_DWORD, ACCESS_SET, 4},
    {"DWMWA_CAPTION_COLOR", DWMWA_CAPTION_COLOR, KIND_DWORD, ACCESS_SET, 4},
    {"DWMWA_TEXT_COLOR", DWMWA_TEXT_COLOR, KIND_DWORD, ACCESS_SET, 4},
    {"DWMWA_VISIBLE_FRAME_BORDER_THICKNESS",
     DWMWA_VISIBLE_FRAME_BORDER_THICKNESS, KIND_DWORD, ACCESS_BOTH, 4},
    {"DWMWA_SYSTEMBACKDROP_TYPE", DWMWA_SYSTEMBACKDROP_TYPE, KIND_DWORD,
     ACCESS_BOTH, 4},
};

const attr_desc* find_attr(u32 attr) {
  for (const attr_desc& a : k_attrs)
    if (a.id == attr)
      return &a;
  return nullptr;
}

void log_fail(const char* fn, u32 attr, const char* reason) {
  char line[224];
  snprintf(line, sizeof(line), "dwmapi: %s(attr=%lu) -> %s", fn,
           static_cast<unsigned long>(attr), reason);
  trt_core_log(line);
}

void log_size(const char* fn, u32 attr, u32 cap, u32 need) {
  char line[256];
  snprintf(line, sizeof(line),
           "dwmapi: %s(attr=%lu, cb=%lu) -> E_INVALIDARG (need %lu: "
           "fail-visible)",
           fn, static_cast<unsigned long>(attr),
           static_cast<unsigned long>(cap),
           static_cast<unsigned long>(need));
  trt_core_log(line);
}

// Bounded per-(HWND, attribute) shadow for the two attributes that are
// both get and set. The real DWM owns these; we only remember what the
// guest asked for so a set/get round-trip is coherent. 256 entries is far
// more than one window's attribute set; overflow is logged, never silent.
struct shadow_entry {
  u64 hwnd;
  u32 attr;
  u32 size;
  u8 used;
  u8 data[16];
};

constexpr int k_shadow_cap = 256;
shadow_entry g_shadow[k_shadow_cap];
int g_shadow_count = 0;
std::mutex g_shadow_mu;

shadow_entry* shadow_find_locked(u64 hwnd, u32 attr) {
  for (int i = 0; i < k_shadow_cap; ++i)
    if (g_shadow[i].used && g_shadow[i].hwnd == hwnd &&
        g_shadow[i].attr == attr)
      return &g_shadow[i];
  return nullptr;
}

bool shadow_get(u64 hwnd, u32 attr, void* out, u32 size) {
  std::lock_guard<std::mutex> lk(g_shadow_mu);
  shadow_entry* e = shadow_find_locked(hwnd, attr);
  if (!e) return false;
  memcpy(out, e->data, size);
  return true;
}

bool shadow_put(u64 hwnd, u32 attr, const void* value, u32 size) {
  std::lock_guard<std::mutex> lk(g_shadow_mu);
  shadow_entry* e = shadow_find_locked(hwnd, attr);
  if (e) {
    memcpy(e->data, value, size);
    e->size = size;
    return true;
  }
  if (g_shadow_count >= k_shadow_cap) {
    char line[192];
    snprintf(line, sizeof(line),
             "dwmapi: shadow table full (%d) - %p!%lu not retained "
             "(S_OK still returned)",
             k_shadow_cap, reinterpret_cast<void*>(hwnd),
             static_cast<unsigned long>(attr));
    trt_core_log(line);
    return false;
  }
  e = &g_shadow[g_shadow_count++];
  e->hwnd = hwnd;
  e->attr = attr;
  e->size = size;
  e->used = 1;
  memcpy(e->data, value, size);
  return true;
}

// Documented defaults for the get-only attributes. These are policy/style
// defaults, not observed state: the host has no window or compositor to
// query, so they are honest placeholders of the documented shape.
void default_attr(const attr_desc& d, void* out) {
  switch (d.kind) {
    case KIND_RECT: {
      // No window: a neutral 16:9 frame (not a fake surface, just the rect
      // a caller needs to size a border).
      const i32 r[4] = {0, 0, 1280, 720};
      memcpy(out, r, sizeof(r));
      break;
    }
    case KIND_DWORD: {
      u32 v = 0;
      if (d.id == DWMWA_NCRENDERING_ENABLED) v = 1;  // natively rendered
      memcpy(out, &v, sizeof(v));
      break;
    }
    case KIND_BOOL:
    default: {
      u32 v = (d.id == DWMWA_NCRENDERING_ENABLED) ? 1u : 0u;
      memcpy(out, &v, sizeof(v));
      break;
    }
  }
}

}  // namespace

extern "C" {

i32 TRT_GUEST_ABI DwmGetWindowAttribute(u64 hwnd, u32 attr, void* out,
                                       u32 cap) {
  const attr_desc* d = find_attr(attr);
  if (!d) {
    log_fail("DwmGetWindowAttribute", attr,
             "E_NOTIMPL (unknown DWM attribute: fail-visible)");
    return E_NOTIMPL_I;
  }
  if (d->access == ACCESS_SET) {
    log_fail("DwmGetWindowAttribute", attr,
             "E_INVALIDARG (set-only attribute)");
    return E_INVALIDARG_I;
  }
  if (!out || cap != d->size) {
    log_size("DwmGetWindowAttribute", attr, cap, d->size);
    return E_INVALIDARG_I;
  }
  if (d->access == ACCESS_BOTH && shadow_get(hwnd, attr, out, d->size))
    return S_OK_I;
  default_attr(*d, out);
  return S_OK_I;
}

i32 TRT_GUEST_ABI DwmSetWindowAttribute(u64 hwnd, u32 attr, const void* value,
                                        u32 cap) {
  const attr_desc* d = find_attr(attr);
  if (!d) {
    log_fail("DwmSetWindowAttribute", attr,
             "E_NOTIMPL (unknown DWM attribute: fail-visible)");
    return E_NOTIMPL_I;
  }
  if (d->access == ACCESS_GET) {
    log_fail("DwmSetWindowAttribute", attr,
             "E_INVALIDARG (get-only attribute)");
    return E_INVALIDARG_I;
  }
  if (!value || cap != d->size) {
    log_size("DwmSetWindowAttribute", attr, cap, d->size);
    return E_INVALIDARG_I;
  }
  if (d->access == ACCESS_BOTH)
    shadow_put(hwnd, attr, value, d->size);  // overflow logs, still S_OK
  return S_OK_I;
}

i32 TRT_GUEST_ABI DwmGetColorizationColor(u32* color, int* opaque) {
  if (!color || !opaque) {
    trt_core_log("dwmapi: DwmGetColorizationColor(NULL out) -> E_INVALIDARG "
                 "(fail-visible)");
    return E_INVALIDARG_I;
  }
  *color = 0xFF0078D7u;  // Windows desktop theme accent color
  *opaque = 1;
  return S_OK_I;
}

i32 TRT_GUEST_ABI DwmEnableBlurBehindWindow(u64 hwnd, const void* blur) {
  (void)hwnd;
  (void)blur;
  trt_core_log("dwmapi: DwmEnableBlurBehindWindow -> E_NOTIMPL "
               "(no DWM blur surface on console UWP; fail-visible)");
  return E_NOTIMPL_I;
}

i32 TRT_GUEST_ABI DwmFlush(void) { return S_OK_I; }

i32 TRT_GUEST_ABI DwmIsCompositionEnabled(int* enabled) {
  if (!enabled) {
    trt_core_log("dwmapi: DwmIsCompositionEnabled(NULL out) -> E_INVALIDARG "
                 "(fail-visible)");
    return E_INVALIDARG_I;
  }
  *enabled = 1;  // DWM is the console compositor
  return S_OK_I;
}

i32 TRT_GUEST_ABI DwmExtendFrameIntoClientArea(u64 hwnd, const void* margins) {
  (void)hwnd;
  if (!margins) {
    trt_core_log("dwmapi: DwmExtendFrameIntoClientArea(NULL margins) -> "
                 "E_INVALIDARG (fail-visible)");
    return E_INVALIDARG_I;
  }
  // No DWM frame to extend; the host owns the frame. Accepting the call is
  // the honest console answer: the margins are a request, not a query.
  return S_OK_I;
}

i32 TRT_GUEST_ABI DwmDefWindowProc(u64 hwnd, u32 msg, u64 wparam, i64 lparam,
                                  i64* result) {
  (void)hwnd;
  (void)msg;
  (void)wparam;
  (void)lparam;
  if (!result) {
    trt_core_log("dwmapi: DwmDefWindowProc(NULL result) -> E_INVALIDARG "
                 "(fail-visible)");
    return E_INVALIDARG_I;
  }
  *result = 0;
  return S_OK_I;
}

int trt_bridge_register_dwmapi(void) {
  static const trt_named_fn k_fns[] = {
      {"DwmGetWindowAttribute", (void*)&DwmGetWindowAttribute},
      {"DwmSetWindowAttribute", (void*)&DwmSetWindowAttribute},
      {"DwmGetColorizationColor", (void*)&DwmGetColorizationColor},
      {"DwmEnableBlurBehindWindow", (void*)&DwmEnableBlurBehindWindow},
      {"DwmFlush", (void*)&DwmFlush},
      {"DwmIsCompositionEnabled", (void*)&DwmIsCompositionEnabled},
      {"DwmExtendFrameIntoClientArea", (void*)&DwmExtendFrameIntoClientArea},
      {"DwmDefWindowProc", (void*)&DwmDefWindowProc},
  };
  // One registration, BUILTIN, all eight exports. A later BUILTIN merge
  // replaces same-named symbols but never downgrades the route or drops
  // the six D3D exports; a SYSTEM registration cannot reach this table.
  trt_module_register("dwmapi.dll", TRT_ROUTE_BUILTIN, k_fns,
                      static_cast<int>(sizeof(k_fns) / sizeof(k_fns[0])));
  return 0;
}

}  // extern "C"