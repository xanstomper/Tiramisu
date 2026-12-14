// tiramisu/src/trt/bridge_user32_gap.cpp
// Complete user32.dll desktop compatibility surface for Xbox Series X|S UWP.
// Implements monitor/display enumeration (1920x1080@60Hz primary monitor),
// window long slots (distinct per-offset table so GWLP_USERDATA -21 never
// collides with GWL_STYLE -16 / GWL_EXSTYLE -20), window geometry, raw input
// device list, clipboard, keyboard layout/translation, cursor/icon records,
// window properties, touch/pointer stubs, menus, paint/rect helpers, DPI
// awareness, and ANSI/Wide wrappers.
#include "bridge_gdi.h"
#include "bridge_res.h"
#include "bridge_msvcrt.h"
#include "bridge_user32.h"
#include "gdi_raster.h"
#include "thunk.h"
#include "trt.h"
#include "pe.h"
#include "input.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <unordered_map>

namespace u32gap {
void line(const char* s) { trt_core_log(s); }
}
#define LOG(s_) u32gap::line(s_)

namespace {

extern "C" void TRT_STDCALL trt_SetLastError(u32 e);
extern "C" u16 TRT_STDCALL trt_RegisterClassExW(const void* wcx);
extern "C" void* TRT_STDCALL trt_CreateWindowExW(u32 exstyle,
    const wchar_t* cls, const wchar_t* title, u32 style, int x, int y,
    int w, int h, void* parent, void* menu, void* inst, void* param);
extern "C" i64 TRT_STDCALL trt_DefWindowProcW(void* hwnd, u32 msg, u64 wp, i64 lp);
extern "C" void* TRT_STDCALL trt_GetActiveWindow(void);
extern "C" int TRT_STDCALL trt_GetMessageW(void* out, void* hwnd, u32 min, u32 max);
extern "C" int TRT_STDCALL trt_PeekMessageW(void* out, void* hwnd, u32 min, u32 max, u32 remove);
extern "C" int TRT_STDCALL trt_PostMessageW(void* hwnd, u32 msg, u64 wp, i64 lp);
extern "C" u32 TRT_STDCALL trt_GetCurrentProcessId(void);
extern "C" i64 TRT_STDCALL trt_DispatchMessageW(const void* m);
extern "C" i64 TRT_STDCALL trt_SendMessageW(void* hwnd, u32 msg, u64 wp, i64 lp);
extern "C" void* TRT_STDCALL trt_GetDC(void* hwnd);
extern "C" int trt_user32_client_size(void* hwnd, i32* w, i32* h);
extern "C" int trt_user32_window_rect(void* hwnd, i32* rect);
extern "C" int TRT_STDCALL trt_SetWindowPos(void* hwnd, void* after, i32 x,
                                          i32 y, i32 cx, i32 cy, u32 flags);
extern "C" void trt_user32_invalidate(void* hwnd, const i32* rect);
extern "C" int trt_user32_update_rect(void* hwnd, i32* rect);
extern "C" void trt_user32_validate(void* hwnd, const i32* rect);
extern "C" int TRT_STDCALL trt_ReleaseDC(void* hwnd, void* hdc);
extern "C" int TRT_STDCALL trt_GetSystemMetrics(int idx);
extern "C" u32 TRT_STDCALL trt_MapVirtualKeyW(u32 code, u32 type);
extern "C" int TRT_STDCALL trt_GetKeyboardState(u8* state);
extern "C" u32 trt_vk_to_char_ex(u32 vk, const u8* ks);
extern "C" i16 trt_char_to_vk_scan(u16 ch);
extern "C" u32 TRT_STDCALL trt_WaitForMultipleObjects(u32 count,
    const u64* handles, int wait_all, u32 ms);
extern "C" void TRT_STDCALL trt_Sleep(u32 ms);

// Per-window GWL_* / GWLP_* slot storage indexed directly by (k_slot_base + idx)
// so GWLP_USERDATA (-21), GWL_EXSTYLE (-20), GWL_STYLE (-16), GWLP_ID (-12),
// GWLP_HWNDPARENT (-8), GWLP_HINSTANCE (-6), GWLP_WNDPROC (-4), and positive
// cbWndExtra offsets each have a distinct 64-bit slot.
constexpr int k_slot_base = 32;
constexpr int k_slot_count = 96;
void** slots_for(u64 hwnd) {
  static std::mutex g_slots_mu;
  static std::unordered_map<u64, std::array<void*, k_slot_count>> g_slots;
  std::lock_guard<std::mutex> lk(g_slots_mu);
  return g_slots[hwnd].data();
}

struct rect_i32 { i32 l, t, r, b; };
struct point_i32 { i32 x, y; };

constexpr u64 k_primary_hmonitor = 0x00050001ULL;

// Property table for SetProp/GetProp/RemoveProp
struct win_prop {
  u64 hwnd;
  char name[64];
  void* data;
  bool used;
};
win_prop g_props[64];

struct trt_logfont_w {
  i32 lfHeight;
  i32 lfWidth;
  i32 lfEscapement;
  i32 lfOrientation;
  i32 lfWeight;
  u8 lfItalic;
  u8 lfUnderline;
  u8 lfStrikeOut;
  u8 lfCharSet;
  u8 lfOutPrecision;
  u8 lfClipPrecision;
  u8 lfQuality;
  u8 lfPitchAndFamily;
  u16 lfFaceName[32];
};
struct trt_logfont_a {
  i32 lfHeight;
  i32 lfWidth;
  i32 lfEscapement;
  i32 lfOrientation;
  i32 lfWeight;
  u8 lfItalic;
  u8 lfUnderline;
  u8 lfStrikeOut;
  u8 lfCharSet;
  u8 lfOutPrecision;
  u8 lfClipPrecision;
  u8 lfQuality;
  u8 lfPitchAndFamily;
  char lfFaceName[32];
};
static_assert(sizeof(trt_logfont_w) == 92, "LOGFONTW size");
static_assert(sizeof(trt_logfont_a) == 60, "LOGFONTA size");

static void spi_fill_logfont_w(trt_logfont_w& lf) {
  lf.lfHeight = -12;
  lf.lfWidth = 0;
  lf.lfEscapement = 0;
  lf.lfOrientation = 0;
  lf.lfWeight = 400;  // FW_NORMAL
  lf.lfItalic = 0;
  lf.lfUnderline = 0;
  lf.lfStrikeOut = 0;
  lf.lfCharSet = 1;  // DEFAULT_CHARSET
  lf.lfOutPrecision = 0;
  lf.lfClipPrecision = 0;
  lf.lfQuality = 5;  // CLEARTYPE_QUALITY
  lf.lfPitchAndFamily = 0;
  const wchar_t* name = L"Segoe UI";
  for (int i = 0; name[i] && i < 31; ++i) lf.lfFaceName[i] = (u16)name[i];
}

static void spi_fill_logfont_a(trt_logfont_a& lf) {
  lf.lfHeight = -12;
  lf.lfWidth = 0;
  lf.lfEscapement = 0;
  lf.lfOrientation = 0;
  lf.lfWeight = 400;  // FW_NORMAL
  lf.lfItalic = 0;
  lf.lfUnderline = 0;
  lf.lfStrikeOut = 0;
  lf.lfCharSet = 1;  // DEFAULT_CHARSET
  lf.lfOutPrecision = 0;
  lf.lfClipPrecision = 0;
  lf.lfQuality = 5;  // CLEARTYPE_QUALITY
  lf.lfPitchAndFamily = 0;
  const char* name = "Segoe UI";
  for (int i = 0; name[i] && i < 31; ++i) lf.lfFaceName[i] = name[i];
}

static int spi_write_u32(void* param, u32 val) {
  if (!param) {
    trt_SetLastError(87);
    return 0;
  }
  memcpy(param, &val, sizeof(val));
  return 1;
}

static void spi_log_unknown_once(u32 action, u32 psize) {
  static std::mutex mu;
  static u32 seen[128];
  static int seen_n = 0;
  bool should_log = false;
  {
    std::lock_guard<std::mutex> lk(mu);
    bool found = false;
    for (int i = 0; i < seen_n; ++i) {
      if (seen[i] == action) {
        found = true;
        break;
      }
    }
    if (!found && seen_n < (int)(sizeof(seen) / sizeof(seen[0]))) {
      seen[seen_n++] = action;
      should_log = true;
    }
  }
  if (should_log) {
    char buf[128];
    snprintf(buf, sizeof(buf),
             "user32: SystemParametersInfo unknown action 0x%04X (uiParam=%u)",
             action, psize);
    LOG(buf);
  }
}

}  // namespace

extern "C" {

// ---- Class registration & queries ----
u16 TRT_STDCALL trt_RegisterClassW(const void* wcx) {
  struct wcxw { u32 cbSize; u32 style; void* proc; i32 cls_x; i32 win_x;
                void* inst; void* icon; void* cursor; void* brush;
                const wchar_t* menu; const wchar_t* name; };
  struct wcw { u32 style; void* proc; i32 cls_x; i32 win_x; void* inst;
               void* icon; void* cursor; void* brush; const wchar_t* menu;
               const wchar_t* name; };
  if (!wcx) { trt_SetLastError(87); return 0; }
  const wcw* c = (const wcw*)wcx;
  wcxw ex{};
  ex.cbSize = sizeof(wcxw);
  ex.style = c->style; ex.proc = c->proc; ex.cls_x = c->cls_x;
  ex.win_x = c->win_x; ex.inst = c->inst; ex.icon = c->icon;
  ex.cursor = c->cursor; ex.brush = c->brush; ex.menu = c->menu;
  ex.name = c->name;
  return trt_RegisterClassExW(&ex);
}

u16 TRT_STDCALL trt_RegisterClassExA(const void* wcx) {
  struct wcxa { u32 cbSize; u32 style; void* proc; i32 cls_x; i32 win_x;
                void* inst; void* icon; void* cursor; void* brush;
                const char* menu; const char* name; void* icon_sm; };
  struct wcxw { u32 cbSize; u32 style; void* proc; i32 cls_x; i32 win_x;
                void* inst; void* icon; void* cursor; void* brush;
                const wchar_t* menu; const wchar_t* name; };
  if (!wcx) return 0;
  const wcxa* ca = (const wcxa*)wcx;
  static wchar_t wname[64];
  memset(wname, 0, sizeof(wname));
  if (ca->name && ((uintptr_t)ca->name >> 16) != 0) {
    for (int i = 0; i < 63 && ca->name[i]; ++i) wname[i] = (wchar_t)(u8)ca->name[i];
  } else {
    wname[0] = 'A'; wname[1] = 0;
  }
  wcxw cw{};
  cw.cbSize = sizeof(wcxw);
  cw.style = ca->style; cw.proc = ca->proc; cw.cls_x = ca->cls_x;
  cw.win_x = ca->win_x; cw.inst = ca->inst; cw.icon = ca->icon;
  cw.cursor = ca->cursor; cw.brush = ca->brush; cw.name = wname;
  return trt_RegisterClassExW(&cw);
}

u16 TRT_STDCALL trt_RegisterClassA(const void* wc) {
  struct wca { u32 style; void* proc; i32 cls_x; i32 win_x; void* inst;
               void* icon; void* cursor; void* brush; const char* menu;
               const char* name; };
  struct wcxa { u32 cbSize; u32 style; void* proc; i32 cls_x; i32 win_x;
                void* inst; void* icon; void* cursor; void* brush;
                const char* menu; const char* name; void* icon_sm; };
  if (!wc) return 0;
  const wca* c = (const wca*)wc;
  wcxa ex{};
  ex.cbSize = sizeof(wcxa);
  ex.style = c->style; ex.proc = c->proc; ex.cls_x = c->cls_x;
  ex.win_x = c->win_x; ex.inst = c->inst; ex.icon = c->icon;
  ex.cursor = c->cursor; ex.brush = c->brush; ex.menu = c->menu;
  ex.name = c->name;
  return trt_RegisterClassExA(&ex);
}

int TRT_STDCALL trt_UnregisterClassW(const void* cls, void* inst) {
  (void)cls; (void)inst;
  return 1;
}
int TRT_STDCALL trt_UnregisterClassA(const void* cls, void* inst) {
  (void)cls; (void)inst;
  return 1;
}
int TRT_STDCALL trt_GetClassInfoExW(void* inst, const void* cls, void* out) {
  (void)inst; (void)cls;
  if (out) memset(out, 0, 80);
  return 1;
}
int TRT_STDCALL trt_GetClassInfoExA(void* inst, const void* cls, void* out) {
  (void)inst; (void)cls;
  if (out) memset(out, 0, 80);
  return 1;
}
int TRT_STDCALL trt_GetClassInfoW(void* inst, const void* cls, void* out) {
  (void)inst; (void)cls;
  if (out) memset(out, 0, 72);
  return 1;
}
int TRT_STDCALL trt_GetClassInfoA(void* inst, const void* cls, void* out) {
  (void)inst; (void)cls;
  if (out) memset(out, 0, 72);
  return 1;
}
int TRT_STDCALL trt_GetClassNameW(void* hwnd, u16* buf, int max_cnt) {
  (void)hwnd;
  if (!buf || max_cnt <= 0) return 0;
  static const char k_cls[] = "TiramisuWndClass";
  int i = 0;
  for (; k_cls[i] && i < max_cnt - 1; ++i) buf[i] = (u16)k_cls[i];
  buf[i] = 0;
  return i;
}
int TRT_STDCALL trt_GetClassNameA(void* hwnd, char* buf, int max_cnt) {
  (void)hwnd;
  if (!buf || max_cnt <= 0) return 0;
  return snprintf(buf, (size_t)max_cnt, "TiramisuWndClass");
}
u64 TRT_STDCALL trt_GetClassLongPtrW(void* hwnd, int idx) {
  (void)hwnd; (void)idx;
  return 0;
}
u64 TRT_STDCALL trt_GetClassLongPtrA(void* hwnd, int idx) {
  (void)hwnd; (void)idx;
  return 0;
}
u64 TRT_STDCALL trt_SetClassLongPtrW(void* hwnd, int idx, u64 val) {
  (void)hwnd; (void)idx; (void)val;
  return 0;
}
u64 TRT_STDCALL trt_SetClassLongPtrA(void* hwnd, int idx, u64 val) {
  (void)hwnd; (void)idx; (void)val;
  return 0;
}
u32 TRT_STDCALL trt_GetClassLongW(void* hwnd, int idx) {
  (void)hwnd; (void)idx;
  return 0;
}
u32 TRT_STDCALL trt_GetClassLongA(void* hwnd, int idx) {
  (void)hwnd; (void)idx;
  return 0;
}
u32 TRT_STDCALL trt_SetClassLongW(void* hwnd, int idx, u32 val) {
  (void)hwnd; (void)idx; (void)val;
  return 0;
}
u32 TRT_STDCALL trt_SetClassLongA(void* hwnd, int idx, u32 val) {
  (void)hwnd; (void)idx; (void)val;
  return 0;
}

void* TRT_STDCALL trt_CreateWindowExA(u32 exstyle, const char* cls,
                                      const char* title, u32 style,
                                      int x, int y, int w, int h,
                                      void* parent, void* menu, void* inst,
                                      void* param) {
  wchar_t wcls[64] = {}, wtitle[64] = {};
  if (cls && ((uintptr_t)cls >> 16) != 0)
    for (int i = 0; i < 63 && cls[i]; ++i) wcls[i] = (wchar_t)(u8)cls[i];
  if (title)
    for (int i = 0; i < 63 && title[i]; ++i) wtitle[i] = (wchar_t)(u8)title[i];
  return trt_CreateWindowExW(exstyle, wcls, wtitle, style, x, y, w, h,
                             parent, menu, inst, param);
}

// ---- Window Long / LongPtr ----
i64 TRT_STDCALL trt_SetWindowLongPtrW(u64 hwnd, int idx, i64 value) {
  if (idx == -4) return trt_user32_window_proc(hwnd, &value);
  void** slots = slots_for(hwnd);
  const int slot = k_slot_base + idx;
  if (slot < 0 || slot >= k_slot_count) return 0;
  const i64 old = (i64)(intptr_t)slots[slot];
  slots[slot] = (void*)(uintptr_t)value;
  return old;
}

i64 TRT_STDCALL trt_GetWindowLongPtrW(u64 hwnd, int idx) {
  if (idx == -4) return trt_user32_window_proc(hwnd, nullptr);
  void** slots = slots_for(hwnd);
  const int slot = k_slot_base + idx;
  if (slot < 0 || slot >= k_slot_count) return 0;
  return (i64)(intptr_t)slots[slot];
}

i64 TRT_STDCALL trt_SetWindowLongPtrA(u64 hwnd, int idx, i64 value) {
  return trt_SetWindowLongPtrW(hwnd, idx, value);
}
i64 TRT_STDCALL trt_GetWindowLongPtrA(u64 hwnd, int idx) {
  return trt_GetWindowLongPtrW(hwnd, idx);
}
i32 TRT_STDCALL trt_SetWindowLongW(u64 hwnd, int idx, i32 value) {
  return (i32)trt_SetWindowLongPtrW(hwnd, idx, (i64)value);
}
i32 TRT_STDCALL trt_GetWindowLongW(u64 hwnd, int idx) {
  return (i32)trt_GetWindowLongPtrW(hwnd, idx);
}
i32 TRT_STDCALL trt_SetWindowLongA(u64 hwnd, int idx, i32 value) {
  return (i32)trt_SetWindowLongPtrW(hwnd, idx, (i64)value);
}

// ---- Window Text ----
int TRT_STDCALL trt_GetWindowTextW(u64 hwnd, u16* str, int maxCount) {
  return str && maxCount > 0 ? trt_user32_window_title(hwnd, str, maxCount) : 0;
}
int TRT_STDCALL trt_GetWindowTextA(u64 hwnd, char* str, int maxCount) {
  if (!str || maxCount <= 0) return 0;
  u16 title[64];
  const int length = trt_user32_window_title(hwnd, title, maxCount < 64 ? maxCount : 64);
  for (int i = 0; i < length; ++i) str[i] = static_cast<char>(title[i]);
  str[length] = 0;
  return length;
}
int TRT_STDCALL trt_GetWindowTextLengthW(u64 hwnd) {
  return trt_user32_window_title(hwnd, nullptr, 0);
}
int TRT_STDCALL trt_GetWindowTextLengthA(u64 hwnd) {
  return trt_GetWindowTextLengthW(hwnd);
}
extern i64 TRT_STDCALL trt_SetWindowTextW(void* hwnd, const u16* text);
int TRT_STDCALL trt_SetWindowTextA(void* hwnd, const char* text) {
  u16 title[64] = {};
  for (int i = 0; text && i < 63 && text[i]; ++i)
    title[i] = static_cast<u8>(text[i]);
  return static_cast<int>(trt_SetWindowTextW(hwnd, title));
}

// ---- Dialog item ints / deferred window pos / accelerators (run105) ----
// Garry's Mod tools (dmxedit/vbsp/hlmv, 0.2.51.0) returned code 19 naming
// GetDlgItemInt/SetDlgItemInt, the DeferWindowPos family, the accelerator
// table family and ModifyMenuA as os-fallback. There is no dialog host
// (GetDlgItem answers NULL), so dialog-item values are kept in a real
// per-(dialog,id) store that Set/Get round-trip through; deferred moves
// batch and apply through trt_SetWindowPos on End; accelerator tables copy
// the guest ACCEL array and TranslateAccelerator posts WM_COMMAND on a
// real key/modifier match.
namespace {
std::mutex g_dlg_int_mu;
std::unordered_map<u64, i64> g_dlg_ints;  // key: hwnd<<32 | (u32)id
struct defer_entry { void* hwnd; void* after; i32 x, y, cx, cy; u32 flags; };
struct defer_batch {
  u32 magic;  // 'DFR1'
  std::vector<defer_entry> entries;
};
struct accel_entry { u8 fvirt; u16 key; u16 cmd; };
struct accel_table {
  u32 magic;  // 'ACC1'
  std::vector<accel_entry> entries;
};
}  // namespace

int TRT_STDCALL trt_SetDlgItemInt(void* dlg, int id, u32 value, int is_signed) {
  if (!dlg) return 0;
  const i64 v = is_signed ? (i64)(i32)value : (i64)value;
  std::lock_guard<std::mutex> lk(g_dlg_int_mu);
  g_dlg_ints[((u64)(uintptr_t)dlg << 32) | (u32)id] = v;
  return 1;
}
u32 TRT_STDCALL trt_GetDlgItemInt(void* dlg, int id, int* translated,
                                  int is_signed) {
  if (translated) *translated = 0;
  if (!dlg) return 0;
  std::lock_guard<std::mutex> lk(g_dlg_int_mu);
  auto it = g_dlg_ints.find(((u64)(uintptr_t)dlg << 32) | (u32)id);
  if (it == g_dlg_ints.end()) return 0;
  if (translated) *translated = 1;
  return is_signed ? (u32)(i32)it->second : (u32)it->second;
}

void* TRT_STDCALL trt_BeginDeferWindowPos(int count) {
  if (count < 0 || count > 1024) return nullptr;
  auto* batch = new defer_batch();
  batch->magic = 0x31465244u;  // 'DFR1'
  batch->entries.reserve((size_t)count);
  return batch;
}
void* TRT_STDCALL trt_DeferWindowPos(void* hdwp, void* hwnd, void* after,
                                     i32 x, i32 y, i32 cx, i32 cy, u32 flags) {
  auto* batch = static_cast<defer_batch*>(hdwp);
  if (!batch || batch->magic != 0x31465244u || !hwnd) return nullptr;
  for (auto& e : batch->entries) {
    if (e.hwnd == hwnd) {  // Windows coalesces repeat entries per window
      e = {hwnd, after, x, y, cx, cy, flags};
      return hdwp;
    }
  }
  batch->entries.push_back({hwnd, after, x, y, cx, cy, flags});
  return hdwp;
}
int TRT_STDCALL trt_EndDeferWindowPos(void* hdwp) {
  auto* batch = static_cast<defer_batch*>(hdwp);
  if (!batch || batch->magic != 0x31465244u) return 0;
  int ok = 1;
  for (const auto& e : batch->entries)
    if (!trt_SetWindowPos(e.hwnd, e.after, e.x, e.y, e.cx, e.cy, e.flags))
      ok = 0;
  batch->magic = 0;
  delete batch;
  return ok;
}

void* TRT_STDCALL trt_CreateAcceleratorTableA(const void* accels, int count) {
  if (!accels || count <= 0 || count > 4096) return nullptr;
  auto* table = new accel_table();
  table->magic = 0x31434341u;  // 'ACC1'
  const u8* p = static_cast<const u8*>(accels);
  for (int i = 0; i < count; ++i, p += 6) {  // ACCEL is 6 bytes packed
    accel_entry e;
    e.fvirt = p[0];
    memcpy(&e.key, p + 2, 2);
    memcpy(&e.cmd, p + 4, 2);
    table->entries.push_back(e);
  }
  return table;
}
void* TRT_STDCALL trt_CreateAcceleratorTableW(const void* accels, int count) {
  return trt_CreateAcceleratorTableA(accels, count);
}
int TRT_STDCALL trt_DestroyAcceleratorTable(void* haccel) {
  auto* table = static_cast<accel_table*>(haccel);
  if (!table || table->magic != 0x31434341u) return 0;
  table->magic = 0;
  delete table;
  return 1;
}
int TRT_STDCALL trt_CopyAcceleratorTableA(void* haccel, void* lp_accel,
                                          int count) {
  auto* table = static_cast<accel_table*>(haccel);
  if (!table || table->magic != 0x31434341u) return 0;
  const int total = (int)table->entries.size();
  if (!lp_accel || count <= 0) return total;  // size query
  const int n = count < total ? count : total;
  u8* p = static_cast<u8*>(lp_accel);
  for (int i = 0; i < n; ++i, p += 6) {  // ACCEL is 6 bytes packed
    const accel_entry& e = table->entries[(size_t)i];
    p[0] = e.fvirt;
    p[1] = 0;
    memcpy(p + 2, &e.key, 2);
    memcpy(p + 4, &e.cmd, 2);
  }
  return n;
}
int TRT_STDCALL trt_CopyAcceleratorTableW(void* haccel, void* lp_accel,
                                          int count) {
  return trt_CopyAcceleratorTableA(haccel, lp_accel, count);
}
int TRT_STDCALL trt_TranslateAcceleratorA(void* hwnd, void* haccel,
                                          const void* lp_msg) {
  auto* table = static_cast<accel_table*>(haccel);
  if (!hwnd || !table || table->magic != 0x31434341u || !lp_msg) return 0;
  // Win64 MSG layout, same convention as trt_TranslateMessage.
  struct msg_view { u64 hwnd; u32 message; u32 pad; u64 wparam; i64 lparam; };
  const auto* m = static_cast<const msg_view*>(lp_msg);
  const bool key_msg = m->message == 0x0100u || m->message == 0x0104u;
  const bool char_msg = m->message == 0x0102u || m->message == 0x0106u;
  if (!key_msg && !char_msg) return 0;
  u8 ks[256] = {};
  trt_GetKeyboardState(ks);
  const bool shift = (ks[0x10] & 0x80u) != 0;    // VK_SHIFT
  const bool control = (ks[0x11] & 0x80u) != 0;  // VK_CONTROL
  const bool alt = (ks[0x12] & 0x80u) != 0;      // VK_MENU
  for (const auto& e : table->entries) {
    const bool virt = (e.fvirt & 0x01u) != 0;  // FVIRTKEY
    if (virt != key_msg) continue;
    if ((u32)e.key != (u32)m->wparam) continue;
    if (virt && (((e.fvirt & 0x04u) != 0) != shift ||
                 ((e.fvirt & 0x08u) != 0) != control ||
                 ((e.fvirt & 0x10u) != 0) != alt))
      continue;
    // WM_COMMAND: LOWORD = command id, HIWORD = 1 (accelerator), lParam 0.
    trt_PostMessageW(hwnd, 0x0111u, (u64)e.cmd | (1ull << 16), 0);
    return 1;
  }
  return 0;
}
int TRT_STDCALL trt_TranslateAcceleratorW(void* hwnd, void* haccel,
                                          const void* lp_msg) {
  return trt_TranslateAcceleratorA(hwnd, haccel, lp_msg);
}

// ---- Monitor & Display Enumeration (1920x1080@60Hz Primary Monitor) ----
void* TRT_STDCALL trt_MonitorFromWindow(void* hwnd, u32 flags) {
  (void)hwnd; (void)flags;
  return (void*)(uintptr_t)k_primary_hmonitor;
}
void* TRT_STDCALL trt_MonitorFromRect(const void* lprc, u32 flags) {
  (void)lprc; (void)flags;
  return (void*)(uintptr_t)k_primary_hmonitor;
}
void* TRT_STDCALL trt_MonitorFromPoint(u64 pt, u32 flags) {
  (void)pt; (void)flags;
  return (void*)(uintptr_t)k_primary_hmonitor;
}

// MONITORINFO (40 bytes), MONITORINFOEXW (104 bytes), MONITORINFOEXA (72 bytes)
int TRT_STDCALL trt_GetMonitorInfoW(void* hmon, void* lpmi) {
  (void)hmon;
  if (!lpmi) return 0;
  u32 cb = *(u32*)lpmi;
  if (cb < 40) return 0;
  int w = 1920, h = 1080;
  trt_display_size(&w, &h);
  if (w <= 0) w = 1920;
  if (h <= 0) h = 1080;
  struct mi_base {
    u32 cbSize;
    rect_i32 rcMonitor;
    rect_i32 rcWork;
    u32 dwFlags;
  };
  mi_base* m = (mi_base*)lpmi;
  m->rcMonitor = {0, 0, w, h};
  m->rcWork = {0, 0, w, h};
  m->dwFlags = 1;  // MONITORINFOF_PRIMARY
  if (cb >= 104) {
    u16* dev = (u16*)((u8*)lpmi + 40);
    memset(dev, 0, 64);
    static const char k_name[] = "\\\\.\\DISPLAY1";
    for (int i = 0; k_name[i]; ++i) dev[i] = (u16)k_name[i];
  }
  return 1;
}

int TRT_STDCALL trt_GetMonitorInfoA(void* hmon, void* lpmi) {
  (void)hmon;
  if (!lpmi) return 0;
  u32 cb = *(u32*)lpmi;
  if (cb < 40) return 0;
  int w = 1920, h = 1080;
  trt_display_size(&w, &h);
  if (w <= 0) w = 1920;
  if (h <= 0) h = 1080;
  struct mi_base {
    u32 cbSize;
    rect_i32 rcMonitor;
    rect_i32 rcWork;
    u32 dwFlags;
  };
  mi_base* m = (mi_base*)lpmi;
  m->rcMonitor = {0, 0, w, h};
  m->rcWork = {0, 0, w, h};
  m->dwFlags = 1;
  if (cb >= 72) {
    char* dev = (char*)lpmi + 40;
    memset(dev, 0, 32);
    snprintf(dev, 32, "\\\\.\\DISPLAY1");
  }
  return 1;
}

using mon_enum_proc_t = int(TRT_GUEST_ABI*)(void* hmon, void* hdc, void* lprc, i64 data);
int TRT_STDCALL trt_EnumDisplayMonitors(void* hdc, const void* lprcClip,
                                        void* lpfnEnum, i64 dwData) {
  (void)lprcClip;
  if (!lpfnEnum) return 0;
  int w = 1920, h = 1080;
  trt_display_size(&w, &h);
  rect_i32 r = {0, 0, w > 0 ? w : 1920, h > 0 ? h : 1080};
  ((mon_enum_proc_t)lpfnEnum)((void*)(uintptr_t)k_primary_hmonitor, hdc, &r, dwData);
  return 1;
}

// DEVMODEW (220 bytes): dmFields at +72, dmPelsWidth at +172, dmPelsHeight at +176,
// dmBitsPerPel at +168, dmDisplayFrequency at +184.
// DEVMODEA (156 bytes): dmFields at +40, dmBitsPerPel at +104, dmPelsWidth at +108,
// dmPelsHeight at +112, dmDisplayFrequency at +120.
int TRT_STDCALL trt_EnumDisplaySettingsW(const u16* devName, u32 modeNum,
                                         void* devMode) {
  (void)devName;
  if (!devMode) return 0;
  // Return 1 mode (modeNum == 0) + ENUM_CURRENT_SETTINGS (-1) + ENUM_REGISTRY_SETTINGS (-2)
  if (modeNum != 0 && modeNum != (u32)-1 && modeNum != (u32)-2) return 0;
  int w = 1920, h = 1080;
  trt_display_size(&w, &h);
  u8* dm = (u8*)devMode;
  memset(dm, 0, 220);
  *(u16*)(dm + 68) = 220;  // dmSize
  *(u32*)(dm + 72) = 0x00040000u | 0x00080000u | 0x00100000u | 0x00400000u;
  *(u32*)(dm + 168) = 32;  // dmBitsPerPel
  *(u32*)(dm + 172) = (u32)(w > 0 ? w : 1920);  // dmPelsWidth
  *(u32*)(dm + 176) = (u32)(h > 0 ? h : 1080);  // dmPelsHeight
  *(u32*)(dm + 184) = 60;  // dmDisplayFrequency
  return 1;
}

int TRT_STDCALL trt_EnumDisplaySettingsExW(const u16* devName, u32 modeNum,
                                           void* devMode, u32 flags) {
  (void)flags;
  return trt_EnumDisplaySettingsW(devName, modeNum, devMode);
}

int TRT_STDCALL trt_EnumDisplaySettingsA(const char* devName, u32 modeNum,
                                         void* devMode) {
  (void)devName;
  if (!devMode) return 0;
  if (modeNum != 0 && modeNum != (u32)-1 && modeNum != (u32)-2) return 0;
  int w = 1920, h = 1080;
  trt_display_size(&w, &h);
  u8* dm = (u8*)devMode;
  memset(dm, 0, 156);
  *(u16*)(dm + 36) = 156;  // dmSize
  *(u32*)(dm + 40) = 0x00040000u | 0x00080000u | 0x00100000u | 0x00400000u;
  *(u32*)(dm + 104) = 32;
  *(u32*)(dm + 108) = (u32)(w > 0 ? w : 1920);
  *(u32*)(dm + 112) = (u32)(h > 0 ? h : 1080);
  *(u32*)(dm + 120) = 60;
  return 1;
}

int TRT_STDCALL trt_EnumDisplaySettingsExA(const char* devName, u32 modeNum,
                                           void* devMode, u32 flags) {
  (void)flags;
  return trt_EnumDisplaySettingsA(devName, modeNum, devMode);
}

int TRT_STDCALL trt_EnumDisplayDevicesW(const u16* lpDevice, u32 iDevNum,
                                        void* lpDisplayDevice, u32 dwFlags) {
  (void)lpDevice; (void)dwFlags;
  if (!lpDisplayDevice || iDevNum != 0) return 0;
  u8* dd = (u8*)lpDisplayDevice;
  u32 cb = *(u32*)dd;
  if (cb < 840) return 0;
  memset(dd + 4, 0, cb - 4);
  u16* name = (u16*)(dd + 4);
  static const char k_dev[] = "\\\\.\\DISPLAY1";
  for (int i = 0; k_dev[i]; ++i) name[i] = (u16)k_dev[i];
  u16* str = (u16*)(dd + 68);
  static const char k_desc[] = "Xbox Series X|S Display";
  for (int i = 0; k_desc[i]; ++i) str[i] = (u16)k_desc[i];
  *(u32*)(dd + 324) = 0x00000005u;  // DISPLAY_DEVICE_ATTACHED_TO_DESKTOP | PRIMARY_DEVICE
  return 1;
}

int TRT_STDCALL trt_EnumDisplayDevicesA(const char* lpDevice, u32 iDevNum,
                                        void* lpDisplayDevice, u32 dwFlags) {
  (void)lpDevice; (void)dwFlags;
  if (!lpDisplayDevice || iDevNum != 0) return 0;
  u8* dd = (u8*)lpDisplayDevice;
  u32 cb = *(u32*)dd;
  if (cb < 424) return 0;
  memset(dd + 4, 0, cb - 4);
  snprintf((char*)(dd + 4), 32, "\\\\.\\DISPLAY1");
  snprintf((char*)(dd + 36), 128, "Xbox Series X|S Display");
  *(u32*)(dd + 164) = 0x00000005u;
  return 1;
}

i32 TRT_STDCALL trt_ChangeDisplaySettingsW(void* devMode, u32 flags) {
  (void)devMode; (void)flags;
  return 0;  // DISP_CHANGE_SUCCESSFUL
}
i32 TRT_STDCALL trt_ChangeDisplaySettingsA(void* devMode, u32 flags) {
  (void)devMode; (void)flags;
  return 0;
}
i32 TRT_STDCALL trt_ChangeDisplaySettingsExW(const u16* devName, void* devMode,
                                             void* hwnd, u32 flags, void* lParam) {
  (void)devName; (void)devMode; (void)hwnd; (void)flags; (void)lParam;
  return 0;
}
i32 TRT_STDCALL trt_ChangeDisplaySettingsExA(const char* devName, void* devMode,
                                             void* hwnd, u32 flags, void* lParam) {
  (void)devName; (void)devMode; (void)hwnd; (void)flags; (void)lParam;
  return 0;
}

i32 TRT_STDCALL trt_GetDisplayConfigBufferSizes(u32 flags, u32* numPath,
                                                u32* numMode) {
  (void)flags;
  if (numPath) *numPath = 0;
  if (numMode) *numMode = 0;
  return 0;  // ERROR_SUCCESS
}
i32 TRT_STDCALL trt_QueryDisplayConfig(u32 flags, u32* numPath, void* pathArr,
                                       u32* numMode, void* modeArr,
                                       void* topologyId) {
  (void)flags; (void)pathArr; (void)modeArr; (void)topologyId;
  if (numPath) *numPath = 0;
  if (numMode) *numMode = 0;
  return 0;
}
i32 TRT_STDCALL trt_DisplayConfigGetDeviceInfo(void* requestPacket) {
  (void)requestPacket;
  return 50;  // ERROR_NOT_SUPPORTED
}

// ---- Raw Input extensions ----
u32 TRT_STDCALL trt_GetRawInputDeviceList(void* list, u32* numDevices, u32 cbSize) {
  struct rid_list { u64 hDevice; u32 dwType; u32 _pad; };
  static_assert(sizeof(rid_list) == 16, "RAWINPUTDEVICELIST Win64 layout");
  if (!numDevices || cbSize != sizeof(rid_list)) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return (u32)-1;
  }
  // Report the synthetic devices backed by Tiramisu's keyboard and pointer path.
  if (!list) {
    *numDevices = 2;
    return 0;
  }
  if (*numDevices < 2) {
    *numDevices = 2;
    trt_SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
    return (u32)-1;
  }
  rid_list* out = (rid_list*)list;
  out[0] = {0x00060001ULL, 0 /*RIM_TYPEMOUSE*/, 0};
  out[1] = {0x00060002ULL, 1 /*RIM_TYPEKEYBOARD*/, 0};
  return 2;
}

u32 trt_raw_device_info(void* device, u32 command, void* data,
                        u32* size, bool wide) {
  const auto handle = reinterpret_cast<uintptr_t>(device);
  const bool keyboard = handle == 0x00060002u;
  if (!size || (command != 0x20000007u && command != 0x2000000bu)) {
    trt_SetLastError(87);
    return (u32)-1;
  }
  if (!keyboard && handle != 0x00060001u) {
    trt_SetLastError(6);
    return (u32)-1;
  }
  if (command == 0x20000007u /*RIDI_DEVICENAME*/) {
    const char* name = keyboard ? "Tiramisu Keyboard" : "Tiramisu Mouse";
    const u32 chars = static_cast<u32>(strlen(name) + 1);
    const u32 capacity = data ? *size : 0;
    *size = chars;
    if (!data) return 0;
    if (capacity < chars) {
      trt_SetLastError(122);
      return (u32)-1;
    }
    if (wide) {
      auto* out = static_cast<u16*>(data);
      for (u32 i = 0; i < chars; ++i) out[i] = static_cast<u16>(name[i]);
    } else {
      memcpy(data, name, chars);
    }
    return chars;
  }
  // RID_DEVICE_INFO has a two-DWORD header and a six-DWORD union.
  u32 info[8] = {sizeof(info), keyboard ? 1u : 0u};
  if (keyboard) {
    info[2] = 4;     // enhanced keyboard
    info[5] = 12;    // function keys
    info[6] = 3;     // indicators
    info[7] = 101;   // keys
  } else {
    info[3] = 5;     // buttons
  }
  const u32 capacity = data ? *size : 0;
  *size = sizeof(info);
  if (!data) return 0;
  if (capacity < sizeof(info)) {
    trt_SetLastError(122);
    return (u32)-1;
  }
  memcpy(data, info, sizeof(info));
  return sizeof(info);
}

u32 TRT_STDCALL trt_GetRawInputDeviceInfoW(void* device, u32 command,
                                           void* data, u32* size) {
  return trt_raw_device_info(device, command, data, size, true);
}

u32 TRT_STDCALL trt_GetRawInputDeviceInfoA(void* device, u32 command,
                                           void* data, u32* size) {
  return trt_raw_device_info(device, command, data, size, false);
}
u32 TRT_STDCALL trt_GetRawInputBuffer(void* pData, u32* pcbSize, u32 cbSizeHeader) {
  if (!pcbSize || cbSizeHeader != 24) {
    trt_SetLastError(87);
    return (u32)-1;
  }
  const u32 count = trt_raw_read_buffer(pData, pcbSize);
  static std::atomic<unsigned> raw_buffer_calls{0};
  const unsigned n = raw_buffer_calls.fetch_add(1, std::memory_order_relaxed);
  if (n < 16 || count > 0) {
    char line[144];
    snprintf(line, sizeof(line),
             "input: GetRawInputBuffer call=%u result=%u bytes=%u",
             n + 1, count, *pcbSize);
    trt_core_log(line);
  }
  if (count == (u32)-1) trt_SetLastError(122);
  return count;
}
i64 TRT_STDCALL trt_DefRawInputProc(void** paRawInput, i32 nInput, u32 cbSizeHeader) {
  (void)paRawInput; (void)nInput; (void)cbSizeHeader;
  return 0;
}

// ---- Window geometry & hierarchy ----
int TRT_STDCALL trt_AdjustWindowRectEx(void* lpRect, u32 dwStyle, int bMenu,
                                       u32 dwExStyle) {
  (void)dwStyle; (void)bMenu; (void)dwExStyle;
  return lpRect ? 1 : 0;
}
int TRT_STDCALL trt_AdjustWindowRectExForDpi(void* lpRect, u32 dwStyle,
                                             int bMenu, u32 dwExStyle, u32 dpi) {
  (void)dwStyle; (void)bMenu; (void)dwExStyle; (void)dpi;
  return lpRect ? 1 : 0;
}
int TRT_STDCALL trt_ClientToScreen(void* hwnd, void* lpPoint) {
  (void)hwnd;
  return lpPoint ? 1 : 0;
}
int TRT_STDCALL trt_ScreenToClient(void* hwnd, void* lpPoint) {
  (void)hwnd;
  return lpPoint ? 1 : 0;
}
int TRT_STDCALL trt_MapWindowPoints(void* hWndFrom, void* hWndTo, void* lpPoints,
                                    u32 cPoints) {
  (void)hWndFrom; (void)hWndTo; (void)lpPoints; (void)cPoints;
  return 0;
}
int TRT_STDCALL trt_GetWindowRect(void* hwnd, void* lpRect) {
  if (!lpRect) return 0;
  if (!trt_user32_window_rect(hwnd, static_cast<i32*>(lpRect))) return 0;
  return 1;
}
int TRT_STDCALL trt_GetWindowInfo(void* hwnd,void* out) {
  if (!out || *(u32*)out!=60) { trt_SetLastError(87); return 0; }
  auto* info=(u32*)out;
  i32 rect[4];
  if (!trt_user32_window_rect(hwnd,rect)) { trt_SetLastError(1400); return 0; }
  // Our windows have no non-client border. Report both in screen coordinates.
  memcpy(info+1,rect,16); memcpy(info+5,rect,16);
  info[9]=trt_GetWindowLongW((uintptr_t)hwnd,-16);
  info[10]=trt_GetWindowLongW((uintptr_t)hwnd,-20);
  info[11]=info[12]=info[13]=info[14]=0;
  return 1;
}
int TRT_STDCALL trt_GetWindowPlacement(void* hwnd, void* lpwndpl) {
  (void)hwnd;
  if (!lpwndpl) return 0;
  struct wndpl {
    u32 length; u32 flags; u32 showCmd;
    point_i32 ptMin; point_i32 ptMax; rect_i32 rcNormal;
  };
  wndpl* p = (wndpl*)lpwndpl;
  p->flags = 0;
  p->showCmd = 1;  // SW_SHOWNORMAL
  p->ptMin = {0, 0};
  p->ptMax = {0, 0};
  p->rcNormal = {0, 0, 1920, 1080};
  return 1;
}
int TRT_STDCALL trt_SetWindowPlacement(void* hwnd, const void* lpwndpl) {
  (void)hwnd; (void)lpwndpl;
  return 1;
}
void* TRT_STDCALL trt_GetParent(void* hwnd) { (void)hwnd; return nullptr; }
void* TRT_STDCALL trt_SetParent(void* child, void* newParent) {
  (void)child; (void)newParent;
  return nullptr;
}
void* TRT_STDCALL trt_GetAncestor(void* hwnd, u32 gaFlags) {
  (void)gaFlags;
  return hwnd;
}
void* TRT_STDCALL trt_GetDesktopWindow(void) {
  return (void*)(uintptr_t)0x00010000ULL;
}
void* TRT_STDCALL trt_GetShellWindow(void) {
  return (void*)(uintptr_t)0x00010000ULL;
}
int TRT_STDCALL trt_IsIconic(void* hwnd) { (void)hwnd; return 0; }
int TRT_STDCALL trt_IsZoomed(void* hwnd) { (void)hwnd; return 1; }
int TRT_STDCALL trt_IsWindowUnicode(void* hwnd) { (void)hwnd; return 1; }
int TRT_STDCALL trt_IsWindowEnabled(void* hwnd) { (void)hwnd; return 1; }
int TRT_STDCALL trt_EnableWindow(void* hwnd, int bEnable) {
  (void)hwnd; (void)bEnable;
  return 0;  // previously enabled
}
int TRT_STDCALL trt_IsChild(void* parent, void* hwnd) {
  (void)parent; (void)hwnd;
  return 0;
}
void* TRT_STDCALL trt_WindowFromPoint(u64 pt) {
  (void)pt;
  return trt_GetActiveWindow();
}
void* TRT_STDCALL trt_ChildWindowFromPoint(void* hwnd, u64 pt) {
  (void)pt;
  return hwnd;
}
void* TRT_STDCALL trt_ChildWindowFromPointEx(void* hwnd, u64 pt, u32 flags) {
  (void)pt; (void)flags;
  return hwnd;
}

using wnd_enum_proc_t = int(TRT_GUEST_ABI*)(void* hwnd, i64 lParam);
int TRT_STDCALL trt_EnumWindows(void* lpEnumFunc, i64 lParam) {
  if (!lpEnumFunc) return 0;
  void* active = trt_GetActiveWindow();
  if (active) ((wnd_enum_proc_t)lpEnumFunc)(active, lParam);
  return 1;
}
int TRT_STDCALL trt_EnumChildWindows(void* parent, void* lpEnumFunc, i64 lParam) {
  (void)parent; (void)lpEnumFunc; (void)lParam;
  return 1;
}
int TRT_STDCALL trt_EnumThreadWindows(u32 dwThreadId, void* lpfn, i64 lParam) {
  (void)dwThreadId;
  return trt_EnumWindows(lpfn, lParam);
}
u32 TRT_STDCALL trt_GetWindowThreadProcessId(void* hwnd, u32* lpdwProcessId) {
  (void)hwnd;
  if (lpdwProcessId) *lpdwProcessId = trt_GetCurrentProcessId();
  return 1u;
}
void* TRT_STDCALL trt_GetWindow(void* hwnd, u32 uCmd) {
  (void)hwnd; (void)uCmd;
  return nullptr;
}
void* TRT_STDCALL trt_GetTopWindow(void* hwnd) {
  (void)hwnd;
  return trt_GetActiveWindow();
}
int TRT_STDCALL trt_BringWindowToTop(void* hwnd) { (void)hwnd; return 1; }
void* TRT_STDCALL trt_SetActiveWindow(void* hwnd) { return hwnd; }
int TRT_STDCALL trt_AllowSetForegroundWindow(u32 dwProcessId) {
  (void)dwProcessId;
  return 1;
}
int TRT_STDCALL trt_LockSetForegroundWindow(u32 uLockCode) {
  (void)uLockCode;
  return 1;
}
int TRT_STDCALL trt_FlashWindowEx(void* pfwi) { (void)pfwi; return 1; }
int TRT_STDCALL trt_FlashWindow(void* hwnd, int bInvert) {
  (void)hwnd; (void)bInvert;
  return 1;
}
extern "C" int TRT_STDCALL trt_ShowWindow(void* hwnd, int cmd);
int TRT_STDCALL trt_ShowWindowAsync(void* hwnd, int nCmdShow) {
  return trt_ShowWindow(hwnd, nCmdShow);
}
int TRT_STDCALL trt_SetLayeredWindowAttributes(void* hwnd, u32 crKey,
                                               u8 bAlpha, u32 dwFlags) {
  (void)hwnd; (void)crKey; (void)bAlpha; (void)dwFlags;
  return 1;
}
int TRT_STDCALL trt_UpdateLayeredWindow(void* hwnd, void* hdcDst, void* pptDst,
                                        void* psize, void* hdcSrc, void* pptSrc,
                                        u32 crKey, void* pblend, u32 dwFlags) {
  (void)hwnd; (void)hdcDst; (void)pptDst; (void)psize; (void)hdcSrc;
  (void)pptSrc; (void)crKey; (void)pblend; (void)dwFlags;
  return 1;
}
int TRT_STDCALL trt_SetWindowRgn(void* hwnd, void* hRgn, int bRedraw) {
  (void)hwnd; (void)hRgn; (void)bRedraw;
  return 1;
}
int TRT_STDCALL trt_GetWindowRgn(void* hwnd, void* hRgn) {
  (void)hwnd; (void)hRgn;
  return 0;  // ERROR
}

// Scroll values are per window and bar. Track position follows the
// clamped thumb when no native scrollbar drag is in progress.
struct scroll_info { u32 size, mask; i32 lo,hi; u32 page; i32 pos,track; };
static std::mutex controls_mu;
static std::unordered_map<void*,std::array<scroll_info,3>> scroll_bars;
static std::vector<void*> viewers;
static void changed_clipboard() {
  void* head = nullptr;
  { std::lock_guard<std::mutex> lock(controls_mu);
    if (!viewers.empty()) head=viewers.front(); }
  if (head) trt_PostMessageW(head,0x308,0,0);
}
void* TRT_STDCALL trt_SetClipboardViewer(void* hwnd) {
  i32 r[4];
  if (!trt_user32_window_rect(hwnd,r)) { trt_SetLastError(1400); return nullptr; }
  std::lock_guard<std::mutex> lock(controls_mu);
  void* previous = viewers.empty() ? nullptr : viewers.front();
  for (auto it=viewers.begin(); it!=viewers.end(); ++it)
    if (*it==hwnd) { viewers.erase(it); break; }
  viewers.insert(viewers.begin(),hwnd);
  trt_SetLastError(0);
  return previous;
}
int TRT_STDCALL trt_ChangeClipboardChain(void* hwnd, void* next) {
  void* head=nullptr;
  { std::lock_guard<std::mutex> lock(controls_mu);
    size_t pos=0;
    while (pos<viewers.size() && viewers[pos]!=hwnd) ++pos;
    if (pos==viewers.size()) { trt_SetLastError(1400); return 0; }
    if (pos) head=viewers.front();
    viewers.erase(viewers.begin()+pos);
  }
  if (head) trt_PostMessageW(head,0x30d,(uintptr_t)hwnd,(intptr_t)next);
  return 1;
}
void trt_forget_window_controls(void* hwnd) {
  std::lock_guard<std::mutex> lock(controls_mu);
  scroll_bars.erase(hwnd);
  for (auto it=viewers.begin(); it!=viewers.end(); ++it)
    if (*it==hwnd) { viewers.erase(it); break; }
}
static int scroll_change(void* hwnd, int bar, scroll_info* info, bool write, int* previous) {
  if (!info || (info->size!=28 && info->size!=24) || bar<0 || bar>2 ||
      (info->mask & ~31u) || (info->size==24 && (info->mask & 16))) {
    trt_SetLastError(87); return 0;
  }
  i32 r[4];
  if (!trt_user32_window_rect(hwnd,r)) { trt_SetLastError(1400); return 0; }
  std::lock_guard<std::mutex> lock(controls_mu);
  auto& s = scroll_bars[hwnd][bar];
  if (!s.size) s={28,0,0,100,0,0,0};
  const auto m=info->mask;
  if (previous) *previous=s.pos;
  if (write) {
    if (m&1) {
      if (info->lo>info->hi || (i64)info->hi-info->lo>0x7fffffff) {
        trt_SetLastError(87); return 0;
      }
      s.lo=info->lo; s.hi=info->hi;
    }
    if (m&2) s.page=info->page;
    if (m&4) s.pos=info->pos;
    const u32 extent=(u32)((i64)s.hi-s.lo+1);
    if (s.page>extent) s.page=extent;
    const i32 end=(i32)((i64)s.hi-(s.page ? s.page-1 : 0));
    s.pos=s.pos<s.lo ? s.lo : s.pos>end ? end : s.pos;
    s.track=s.pos;
    if (previous) info->pos=s.pos;
  } else {
    if (m&1) { info->lo=s.lo; info->hi=s.hi; }
    if (m&2) info->page=s.page;
    if (m&4) info->pos=s.pos;
    if (m&16) info->track=s.track;
  }
  return 1;
}
int TRT_STDCALL trt_GetScrollInfo(void* w,int b,scroll_info* p) {
  return scroll_change(w,b,p,false,nullptr);
}
int TRT_STDCALL trt_SetScrollInfo(void* w,int b,const scroll_info* p,int) {
  if (!p || (p->size!=24 && p->size!=28)) { trt_SetLastError(87); return 0; }
  scroll_info copy{};
  memcpy(&copy,p,p->size);
  int old=0;
  return scroll_change(w,b,&copy,true,&old) ? copy.pos : 0;
}
int TRT_STDCALL trt_SetScrollRange(void* w,int b,int lo,int hi,int) {
  scroll_info p{28,1,lo,hi,0,0,0};
  return scroll_change(w,b,&p,true,nullptr);
}
int TRT_STDCALL trt_SetScrollPos(void* w,int b,int pos,int) {
  scroll_info p{28,4,0,0,0,pos,0};
  int old=0;
  return scroll_change(w,b,&p,true,&old) ? old : 0;
}
int TRT_STDCALL trt_GetScrollPos(void* w,int b) {
  scroll_info p{28,4,0,0,0,0,0};
  return scroll_change(w,b,&p,false,nullptr) ? p.pos : 0;
}
void TRT_STDCALL trt_SetLastErrorEx(u32 code,u32) { trt_SetLastError(code); }

// ---- Clipboard ----
static void* g_clipboard_data = nullptr;
int TRT_STDCALL trt_OpenClipboard(void* hwndNewOwner) {
  (void)hwndNewOwner;
  return 1;
}
int TRT_STDCALL trt_CloseClipboard(void) { return 1; }
int TRT_STDCALL trt_EmptyClipboard(void) {
  g_clipboard_data = nullptr;
  changed_clipboard();
  return 1;
}
void* TRT_STDCALL trt_GetClipboardData(u32 uFormat) {
  (void)uFormat;
  return g_clipboard_data;
}
void* TRT_STDCALL trt_SetClipboardData(u32 uFormat, void* hMem) {
  (void)uFormat;
  g_clipboard_data = hMem;
  changed_clipboard();
  return hMem;
}
int TRT_STDCALL trt_IsClipboardFormatAvailable(u32 format) {
  (void)format;
  return g_clipboard_data != nullptr ? 1 : 0;
}
u32 TRT_STDCALL trt_RegisterClipboardFormatW(const u16* lpszFormat) {
  (void)lpszFormat;
  return 0xC080u;
}
u32 TRT_STDCALL trt_RegisterClipboardFormatA(const char* lpszFormat) {
  (void)lpszFormat;
  return 0xC080u;
}
int TRT_STDCALL trt_CountClipboardFormats(void) { return 0; }
u32 TRT_STDCALL trt_EnumClipboardFormats(u32 format) {
  (void)format;
  return 0;
}
u32 TRT_STDCALL trt_GetClipboardSequenceNumber(void) { return 1; }
int TRT_STDCALL trt_AddClipboardFormatListener(void* hwnd) {
  (void)hwnd;
  return 1;
}
int TRT_STDCALL trt_RemoveClipboardFormatListener(void* hwnd) {
  (void)hwnd;
  return 1;
}

// ---- Keyboard layout & translation ----
u32 TRT_STDCALL trt_MapVirtualKeyA(u32 code, u32 type) {
  return trt_MapVirtualKeyW(code, type);
}
u32 TRT_STDCALL trt_MapVirtualKeyExW(u32 code, u32 type, void* dwhkl) {
  (void)dwhkl;
  return trt_MapVirtualKeyW(code, type);
}
u32 TRT_STDCALL trt_MapVirtualKeyExA(u32 code, u32 type, void* dwhkl) {
  (void)dwhkl;
  return trt_MapVirtualKeyW(code, type);
}
int TRT_STDCALL trt_ToUnicode(u32 wVirtKey, u32 wScanCode, const u8* lpKeyState,
                              u16* pwszBuff, int cchBuff, u32 wFlags) {
  (void)wScanCode; (void)wFlags;
  if (!pwszBuff || cchBuff <= 0) return 0;
  const u32 ch = trt_vk_to_char_ex(wVirtKey, lpKeyState);
  if (ch == 0) return 0;
  pwszBuff[0] = (u16)ch;
  if (cchBuff > 1) pwszBuff[1] = 0;
  return 1;
}
int TRT_STDCALL trt_ToUnicodeEx(u32 wVirtKey, u32 wScanCode,
                                const u8* lpKeyState, u16* pwszBuff,
                                int cchBuff, u32 wFlags, void* dwhkl) {
  (void)dwhkl;
  return trt_ToUnicode(wVirtKey, wScanCode, lpKeyState, pwszBuff, cchBuff, wFlags);
}
int TRT_STDCALL trt_ToAscii(u32 uVirtKey, u32 uScanCode, const u8* lpKeyState,
                            u16* lpChar, u32 uFlags) {
  (void)uScanCode; (void)uFlags;
  if (!lpChar) return 0;
  const u32 ch = trt_vk_to_char_ex(uVirtKey, lpKeyState);
  if (ch == 0) return 0;
  *lpChar = (u16)(ch & 0xFFu);
  return 1;
}
i16 TRT_STDCALL trt_VkKeyScanW(u16 ch) {
  return trt_char_to_vk_scan(ch);
}
i16 TRT_STDCALL trt_VkKeyScanA(char ch) {
  return trt_VkKeyScanW((u16)(u8)ch);
}
int TRT_STDCALL trt_GetKeyNameTextW(i32 lParam, u16* lpString, int cchSize) {
  (void)lParam;
  if (!lpString || cchSize <= 0) return 0;
  lpString[0] = 'K';
  if (cchSize > 1) lpString[1] = 0;
  return 1;
}
int TRT_STDCALL trt_GetKeyNameTextA(i32 lParam, char* lpString, int cchSize) {
  (void)lParam;
  if (!lpString || cchSize <= 0) return 0;
  return snprintf(lpString, (size_t)cchSize, "K");
}
int TRT_STDCALL trt_GetKeyboardLayoutNameW(u16* pwszKLID) {
  if (!pwszKLID) return 0;
  static const char k_kl[] = "00000409";
  for (int i = 0; i < 9; ++i) pwszKLID[i] = (u16)k_kl[i];
  return 1;
}
int TRT_STDCALL trt_GetKeyboardLayoutNameA(char* pwszKLID) {
  if (!pwszKLID) return 0;
  snprintf(pwszKLID, 9, "00000409");
  return 1;
}
int TRT_STDCALL trt_GetKeyboardLayoutList(int nBuff, void** lpList) {
  if (nBuff == 0 || !lpList) return 1;
  lpList[0] = (void*)(uintptr_t)0x04090409ULL;
  return 1;
}
void* TRT_STDCALL trt_ActivateKeyboardLayout(void* hkl, u32 Flags) {
  (void)Flags;
  return hkl ? hkl : (void*)(uintptr_t)0x04090409ULL;
}

// ---- Cursors & Icons ----
static void* g_current_cursor = (void*)(uintptr_t)0x00020001ULL;
void* TRT_STDCALL trt_SetCursor(void* hCursor) {
  void* prev = g_current_cursor;
  g_current_cursor = hCursor;
  trt_input_set_cursor_shape(hCursor != nullptr);
  return prev;
}
void* TRT_STDCALL trt_GetCursor(void) { return g_current_cursor; }
int TRT_STDCALL trt_GetCursorInfo(void* pci) {
  if (!pci) return 0;
  struct cursor_info {
    u32 cbSize; u32 flags; void* hCursor; point_i32 ptScreenPos;
  };
  cursor_info* c = (cursor_info*)pci;
  c->hCursor = g_current_cursor;
  int x = 0, y = 0;
  c->flags = trt_cursor_snapshot(&x, &y) ? 1u : 0u;
  c->ptScreenPos = {x, y};
  return 1;
}
int TRT_STDCALL trt_DestroyCursor(void* hCursor) { (void)hCursor; return 1; }
void* TRT_STDCALL trt_LoadCursorA(void* inst, const char* name) {
  (void)inst; (void)name;
  return (void*)(uintptr_t)0x00020001ULL;
}
void* TRT_STDCALL trt_LoadCursorFromFileW(const u16* file) {
  (void)file;
  return (void*)(uintptr_t)0x00020001ULL;
}
void* TRT_STDCALL trt_LoadIconA(void* inst, const char* name) {
  (void)inst; (void)name;
  return (void*)(uintptr_t)0x00030001ULL;
}
void* TRT_STDCALL trt_LoadBitmapW(void* inst, const u16* name);
void* TRT_STDCALL trt_LoadImageW(void* inst, const u16* name, u32 type,
                                 int cx, int cy, u32 flags) {
  (void)cx; (void)cy;
  if (type == 0 /*IMAGE_BITMAP*/ && !(flags & 0x10u /*LR_LOADFROMFILE*/))
    return trt_LoadBitmapW(inst, name);
  if (type == 2 /*IMAGE_CURSOR*/) return (void*)(uintptr_t)0x00020001ULL;
  if (type == 1 /*IMAGE_ICON*/) return (void*)(uintptr_t)0x00030001ULL;
  return nullptr;
}

// ---- run 95: TETR.IO os-fallback pair -------------------------------------
// LoadBitmapW resolved to the real console user32. Real path: RT_BITMAP
// resource in the guest module -> DIB header -> GDI bitmap handle. An OEM
// bitmap (NULL instance, MAKEINTRESOURCE id) gets a real blank bitmap
// handle; a missing resource fails named, never a fabricated image.
extern "C" void* TRT_GUEST_ABI trt_CreateBitmap(int, int, u32, u32,
                                                const void*);
void* TRT_STDCALL trt_LoadBitmapW(void* inst, const u16* name) {
  if (!inst && ((uintptr_t)name >> 16) == 0)
    return trt_CreateBitmap(32, 32, 1, 32, nullptr);  // OEM bitmap handle
  void* hsrc = trt_FindResourceW(inst, name, (const u16*)(uintptr_t)2);
  if (!hsrc) { trt_SetLastError(1814); return nullptr; }
  const u32 bytes = trt_SizeofResource(inst, hsrc);
  void* hglob = trt_LoadResource(inst, hsrc);
  const u8* dib = (const u8*)trt_LockResource(hglob);
  if (!dib || bytes < 40) { trt_SetLastError(1813); return nullptr; }
  const u32 hdr = *(const u32*)(dib + 0);
  const i32 w = *(const i32*)(dib + 4);
  const i32 h = *(const i32*)(dib + 8);
  const u16 bpp = *(const u16*)(dib + 14);
  const u32 colors = *(const u32*)(dib + 32);
  if (hdr < 40 || w <= 0 || h == 0 || bpp == 0) {
    trt_SetLastError(1813); return nullptr;
  }
  u32 palette = 0;
  if (bpp <= 8) palette = (colors ? colors : (1u << bpp)) * 4u;
  const u32 bits_off = hdr + palette;
  const i32 rows = h < 0 ? -h : h;
  const size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
  const void* bits =
      (bits_off + stride * (size_t)rows <= bytes) ? dib + bits_off : nullptr;
  return trt_CreateBitmap(w, rows, 1, bpp, bits);
}
void* TRT_STDCALL trt_LoadBitmapA(void* inst, const char* name) {
  if (((uintptr_t)name >> 16) == 0)
    return trt_LoadBitmapW(inst, (const u16*)name);
  u16 w[256];
  u32 i = 0;
  while (name[i] && i < 255) { w[i] = (u8)name[i]; ++i; }
  w[i] = 0;
  return trt_LoadBitmapW(inst, w);
}
// ExitWindowsEx: the console cannot be shut down / logged off by a guest
// (and must never be). Fail named with the privilege error real Windows
// returns without SE_SHUTDOWN_NAME, instead of resolving to the OS.
int TRT_STDCALL trt_ExitWindowsEx(u32 flags, u32 reason) {
  (void)reason;
  char line[128];
  snprintf(line, sizeof(line),
           "user32: ExitWindowsEx(flags=0x%x) refused (no shutdown privilege)",
           flags);
  LOG(line);
  trt_SetLastError(1314);  // ERROR_PRIVILEGE_NOT_HELD
  return 0;
}

void* TRT_STDCALL trt_CreateIconIndirect(void* piconinfo) {
  (void)piconinfo;
  return (void*)(uintptr_t)0x00030002ULL;
}
void* TRT_STDCALL trt_CopyIcon(void* hIcon) {
  return hIcon ? hIcon : (void*)(uintptr_t)0x00030001ULL;
}
int TRT_STDCALL trt_DrawIconEx(void* hdc, int xLeft, int yTop, void* hIcon,
                               int cxWidth, int cyWidth, u32 istepIfAniCur,
                               void* hbrFlickerFreeDraw, u32 diFlags) {
  (void)hdc; (void)xLeft; (void)yTop; (void)hIcon; (void)cxWidth;
  (void)cyWidth; (void)istepIfAniCur; (void)hbrFlickerFreeDraw; (void)diFlags;
  return 1;
}
int TRT_STDCALL trt_DrawIcon(void* hdc, int x, int y, void* hIcon) {
  (void)hdc; (void)x; (void)y; (void)hIcon;
  return 1;
}
int TRT_STDCALL trt_GetClipCursor(void* lpRect) {
  if (!lpRect) return 0;
  i32* rc = (i32*)lpRect;
  if (trt_input_get_clip_rect(&rc[0], &rc[1], &rc[2], &rc[3])) return 1;
  return trt_GetWindowRect(nullptr, lpRect);
}

// ---- Window Properties (GetProp/SetProp/RemoveProp) ----
static void prop_key_w(const u16* lpString, char* out) {
  if (((uintptr_t)lpString >> 16) == 0) {
    snprintf(out, 64, "#%u", (u32)(uintptr_t)lpString);
  } else {
    int i = 0;
    for (; lpString[i] && i < 63; ++i) out[i] = (char)lpString[i];
    out[i] = 0;
  }
}
static void prop_key_a(const char* lpString, char* out) {
  if (((uintptr_t)lpString >> 16) == 0) {
    snprintf(out, 64, "#%u", (u32)(uintptr_t)lpString);
  } else {
    snprintf(out, 64, "%s", lpString);
  }
}
int TRT_STDCALL trt_SetPropA(u64 hwnd, const char* lpString, void* hData) {
  char key[64];
  prop_key_a(lpString, key);
  for (int i = 0; i < 64; ++i) {
    if (g_props[i].used && g_props[i].hwnd == hwnd && strcmp(g_props[i].name, key) == 0) {
      g_props[i].data = hData;
      return 1;
    }
  }
  for (int i = 0; i < 64; ++i) {
    if (!g_props[i].used) {
      g_props[i].used = true;
      g_props[i].hwnd = hwnd;
      memcpy(g_props[i].name, key, 64);
      g_props[i].data = hData;
      return 1;
    }
  }
  return 0;
}
void* TRT_STDCALL trt_GetPropA(u64 hwnd, const char* lpString) {
  char key[64];
  prop_key_a(lpString, key);
  for (int i = 0; i < 64; ++i)
    if (g_props[i].used && g_props[i].hwnd == hwnd && strcmp(g_props[i].name, key) == 0)
      return g_props[i].data;
  return nullptr;
}
void* TRT_STDCALL trt_RemovePropA(u64 hwnd, const char* lpString) {
  char key[64];
  prop_key_a(lpString, key);
  for (int i = 0; i < 64; ++i) {
    if (g_props[i].used && g_props[i].hwnd == hwnd && strcmp(g_props[i].name, key) == 0) {
      g_props[i].used = false;
      return g_props[i].data;
    }
  }
  return nullptr;
}
int TRT_STDCALL trt_SetPropW(u64 hwnd, const u16* lpString, void* hData) {
  char key[64];
  prop_key_w(lpString, key);
  return trt_SetPropA(hwnd, key, hData);
}
void* TRT_STDCALL trt_GetPropW(u64 hwnd, const u16* lpString) {
  char key[64];
  prop_key_w(lpString, key);
  return trt_GetPropA(hwnd, key);
}
void* TRT_STDCALL trt_RemovePropW(u64 hwnd, const u16* lpString) {
  char key[64];
  prop_key_w(lpString, key);
  return trt_RemovePropA(hwnd, key);
}

// ---- Device notifications & mouse tracking ----
void* TRT_STDCALL trt_RegisterDeviceNotificationW(void* hRecipient,
                                                  void* NotificationFilter,
                                                  u32 Flags) {
  (void)hRecipient; (void)NotificationFilter; (void)Flags;
  return (void*)(uintptr_t)0x00070001ULL;
}
void* TRT_STDCALL trt_RegisterDeviceNotificationA(void* hRecipient,
                                                  void* NotificationFilter,
                                                  u32 Flags) {
  (void)hRecipient; (void)NotificationFilter; (void)Flags;
  return (void*)(uintptr_t)0x00070001ULL;
}
int TRT_STDCALL trt_UnregisterDeviceNotification(void* Handle) {
  (void)Handle;
  return 1;
}
int TRT_STDCALL trt_TrackMouseEvent(void* lpEventTrack) {
  (void)lpEventTrack;
  return 1;
}
int TRT_STDCALL trt_GetMouseMovePointsEx(u32 cbSize, void* lppt,
                                         void* lpptBuf, int nBufPoints,
                                         u32 resolution) {
  (void)cbSize; (void)lppt; (void)lpptBuf; (void)nBufPoints; (void)resolution;
  return -1;
}

// ---- Message pump & dispatch extensions ----
using guest_wndproc_t = i64(TRT_GUEST_ABI*)(void* hwnd, u32 msg, u64 wp, i64 lp);
i64 TRT_STDCALL trt_CallWindowProcW(void* lpPrevWndFunc, void* hWnd, u32 Msg,
                                    u64 wParam, i64 lParam) {
  if (!lpPrevWndFunc) return 0;
  return ((guest_wndproc_t)lpPrevWndFunc)(hWnd, Msg, wParam, lParam);
}
i64 TRT_STDCALL trt_CallWindowProcA(void* lpPrevWndFunc, void* hWnd, u32 Msg,
                                    u64 wParam, i64 lParam) {
  return trt_CallWindowProcW(lpPrevWndFunc, hWnd, Msg, wParam, lParam);
}
i64 TRT_STDCALL trt_DefWindowProcA(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return trt_DefWindowProcW(hwnd, msg, wp, lp);
}
int TRT_STDCALL trt_PeekMessageA(void* out, void* hwnd, u32 min, u32 max, u32 remove) {
  return trt_PeekMessageW(out, hwnd, min, max, remove);
}
int TRT_STDCALL trt_GetMessageA(void* out, void* hwnd, u32 min, u32 max) {
  return trt_GetMessageW(out, hwnd, min, max);
}
i64 TRT_STDCALL trt_DispatchMessageA(const void* m) {
  return trt_DispatchMessageW(m);
}
i64 TRT_STDCALL trt_SendMessageA(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return trt_SendMessageW(hwnd, msg, wp, lp);
}
int TRT_STDCALL trt_PostMessageA(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return trt_PostMessageW(hwnd, msg, wp, lp);
}
i64 TRT_STDCALL trt_SendMessageTimeoutW(void* hwnd, u32 msg, u64 wp, i64 lp,
                                        u32 fuFlags, u32 uTimeout, u64* lpdwResult) {
  (void)fuFlags; (void)uTimeout;
  i64 r = trt_SendMessageW(hwnd, msg, wp, lp);
  if (lpdwResult) *lpdwResult = (u64)r;
  return 1;
}
i64 TRT_STDCALL trt_SendMessageTimeoutA(void* hwnd, u32 msg, u64 wp, i64 lp,
                                        u32 fuFlags, u32 uTimeout, u64* lpdwResult) {
  return trt_SendMessageTimeoutW(hwnd, msg, wp, lp, fuFlags, uTimeout, lpdwResult);
}
int TRT_STDCALL trt_SendNotifyMessageW(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return trt_PostMessageW(hwnd, msg, wp, lp);
}
int TRT_STDCALL trt_SendNotifyMessageA(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return trt_PostMessageW(hwnd, msg, wp, lp);
}
int TRT_STDCALL trt_PostThreadMessageW(u32 idThread, u32 msg, u64 wp, i64 lp) {
  (void)idThread;
  return trt_msg_post(msg, wp, lp) ? 1 : 0;
}
int TRT_STDCALL trt_PostThreadMessageA(u32 idThread, u32 msg, u64 wp, i64 lp) {
  (void)idThread;
  return trt_msg_post(msg, wp, lp) ? 1 : 0;
}
u32 TRT_STDCALL trt_RegisterWindowMessageW(const u16* lpString) {
  if (!lpString) return 0;
  u32 h = 0x811C9DC5u;
  for (int i = 0; lpString[i]; ++i) h = (h ^ (u32)lpString[i]) * 0x01000193u;
  return 0xC000u + (h & 0x3FFFu);
}
u32 TRT_STDCALL trt_RegisterWindowMessageA(const char* lpString) {
  if (!lpString) return 0;
  u32 h = 0x811C9DC5u;
  for (int i = 0; lpString[i]; ++i) h = (h ^ (u8)lpString[i]) * 0x01000193u;
  return 0xC000u + (h & 0x3FFFu);
}
i64 TRT_STDCALL trt_GetMessageExtraInfo(void) { return 0; }
i64 TRT_STDCALL trt_SetMessageExtraInfo(i64 lParam) { (void)lParam; return 0; }
u32 TRT_STDCALL trt_GetMessagePos(void) {
  int x = 0, y = 0;
  trt_mouse_pos(&x, &y);
  return ((u32)(u16)y << 16) | (u32)(u16)x;
}
i32 TRT_STDCALL trt_GetMessageTime(void) { return 0; }
int TRT_STDCALL trt_GetInputState(void) { return trt_msg_input_pending() ? 1 : 0; }
u32 TRT_STDCALL trt_GetQueueStatus(u32 flags) {
  (void)flags;
  return trt_msg_pending() ? 0x00FF00FFu : 0u;
}
int TRT_STDCALL trt_WaitMessage(void) { return 1; }
int TRT_STDCALL trt_InSendMessage(void) { return 0; }
int TRT_STDCALL trt_ReplyMessage(i64 lResult) { (void)lResult; return 0; }

u32 TRT_STDCALL trt_MsgWaitForMultipleObjects(u32 count, const u64* handles,
                                              int wait_all, u32 ms, u32 mask) {
  (void)mask;
  if (trt_msg_pending()) return count; // WAIT_OBJECT_0 + count
  if (count == 0) {
    if (ms == 0) return 0x102u; // WAIT_TIMEOUT
    const u32 slice = 2;
    u32 elapsed = 0;
    while (ms == 0xFFFFFFFFu || elapsed < ms) {
      trt_Sleep(slice);
      elapsed += slice;
      if (trt_msg_pending()) return 0;
    }
    return 0x102u; // WAIT_TIMEOUT
  }
  const u32 r = trt_WaitForMultipleObjects(count, handles, wait_all, ms);
  if (r == 0x102u && trt_msg_pending()) return count;
  return r;
}
u32 TRT_STDCALL trt_MsgWaitForMultipleObjectsEx(u32 count, const u64* handles,
                                                u32 ms, u32 mask, u32 flags) {
  (void)mask;
  if (trt_msg_pending()) return count; // WAIT_OBJECT_0 + count
  if (count == 0) {
    if (ms == 0) return 0x102u; // WAIT_TIMEOUT
    const u32 slice = 2;
    u32 elapsed = 0;
    while (ms == 0xFFFFFFFFu || elapsed < ms) {
      trt_Sleep(slice);
      elapsed += slice;
      if (trt_msg_pending()) return 0;
    }
    return 0x102u; // WAIT_TIMEOUT
  }
  const u32 r = trt_WaitForMultipleObjects(count, handles, (flags & 1) ? 1 : 0, ms);
  if (r == 0x102u && trt_msg_pending()) return count;
  return r;
}

// ---- Caret & Double-click ----
u32 TRT_STDCALL trt_GetCaretBlinkTime(void) { return 530; }
int TRT_STDCALL trt_SetCaretBlinkTime(u32 uMSeconds) { (void)uMSeconds; return 1; }
u32 TRT_STDCALL trt_GetDoubleClickTime(void) { return 500; }
int TRT_STDCALL trt_CreateCaret(void* hWnd, void* hBitmap, int nWidth, int nHeight) {
  (void)hWnd; (void)hBitmap; (void)nWidth; (void)nHeight;
  return 1;
}
int TRT_STDCALL trt_DestroyCaret(void) { return 1; }
int TRT_STDCALL trt_ShowCaret(void* hWnd) { (void)hWnd; return 1; }
int TRT_STDCALL trt_HideCaret(void* hWnd) { (void)hWnd; return 1; }
int TRT_STDCALL trt_SetCaretPos(int X, int Y) { (void)X; (void)Y; return 1; }
int TRT_STDCALL trt_GetCaretPos(void* lpPoint) {
  if (lpPoint) memset(lpPoint, 0, 8);
  return 1;
}

// ---- Menus ----
// Virtual menus. The reserved range keeps menu IDs separate from HWNDs.
struct menu_entry { u32 flags; u64 id; std::basic_string<u16> text; };
using menu_list = std::vector<menu_entry>;
static std::recursive_mutex menu_mu;
static std::unordered_map<uintptr_t,menu_list> menus{{0x80003,{}}};
static uintptr_t next_menu=0x81000;
static menu_list* lookup_menu(const void* h) {
  auto it=menus.find((uintptr_t)h);
  if (it==menus.end()) { trt_SetLastError(1401); return nullptr; }
  return &it->second;
}
static size_t item_at(const menu_list& list,u32 key,u32 flags) {
  if (flags&0x400) return key<list.size() ? key : list.size();
  for (size_t i=0; i<list.size(); ++i) if (list[i].id==key) return i;
  return list.size();
}
void* TRT_STDCALL trt_CreateMenu(void) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  if (menus.size()>=1024) { trt_SetLastError(8); return nullptr; }
  auto id=next_menu++;
  menus.emplace(id,menu_list{});
  return (void*)id;
}
void* TRT_STDCALL trt_CreatePopupMenu(void) { return trt_CreateMenu(); }
int TRT_STDCALL trt_DestroyMenu(void* h) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* list=lookup_menu(h);
  if (!list || (uintptr_t)h==0x80003) return 0;
  auto items=std::move(*list);
  menus.erase((uintptr_t)h);
  for (const auto& item : items) if (item.flags&16) trt_DestroyMenu((void*)(uintptr_t)item.id);
  return 1;
}
static int menu_write(void* h,u32 key,u32 flags,u64 id,const void* text,bool ansi,bool modify) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* list=lookup_menu(h);
  if (!list) return 0;
  if ((flags & (4|0x100)) || list->size()>=4096) { trt_SetLastError(50); return 0; }
  if ((flags&16) && (id==(uintptr_t)h || !menus.count(id))) { trt_SetLastError(1401); return 0; }
  size_t at=item_at(*list,key,flags);
  if (modify && at==list->size()) { trt_SetLastError(1456); return 0; }
  menu_entry entry{flags&~0x400u,id,{}};
  if (text && !(flags&0x800)) {
    for (size_t i=0;i<4096;++i) {
      u16 ch=ansi ? ((const u8*)text)[i] : ((const u16*)text)[i];
      if (!ch) break;
      entry.text.push_back(ch);
    }
    if (entry.text.size()==4096) { trt_SetLastError(87); return 0; }
  }
  if (modify) (*list)[at]=std::move(entry);
  else list->insert(list->begin()+at,std::move(entry));
  return 1;
}
int TRT_STDCALL trt_AppendMenuW(void* h,u32 flags,u64 id,const u16* text) {
  return menu_write(h,~0u,flags|0x400,id,text,false,false);
}
int TRT_STDCALL trt_AppendMenuA(void* h,u32 flags,u64 id,const char* text) {
  return menu_write(h,~0u,flags|0x400,id,text,true,false);
}
int TRT_STDCALL trt_ModifyMenuA(void* h,u32 key,u32 flags,u64 id,const char* text) {
  return menu_write(h,key,flags,id,text,true,true);
}
int TRT_STDCALL trt_ModifyMenuW(void* h,u32 key,u32 flags,u64 id,const u16* text) {
  return menu_write(h,key,flags,id,text,false,true);
}
static menu_entry* menu_find(void* h,u32 key,u32 flags) {
  auto* list=lookup_menu(h);
  if (!list) return nullptr;
  size_t i=item_at(*list,key,flags);
  if (i<list->size()) return &(*list)[i];
  trt_SetLastError(1456);
  return nullptr;
}
u32 TRT_STDCALL trt_GetMenuItemID(void* h,int pos) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* item=menu_find(h,pos,0x400);
  return !item || (item->flags&16) ? ~0u : (u32)item->id;
}
u32 TRT_STDCALL trt_GetMenuState(void* h,u32 key,u32 flags) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* item=menu_find(h,key,flags);
  if (!item) return ~0u;
  if (!(item->flags&16)) return item->flags;
  auto* sub=lookup_menu((void*)(uintptr_t)item->id);
  return sub ? (item->flags&255) | ((sub->size()&255)<<8) : ~0u;
}
int TRT_STDCALL trt_GetMenuStringW(void* h,u32 key,u16* out,int cap,u32 flags) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* item=menu_find(h,key,flags);
  if (out && cap>0) *out=0;
  if (!item) return 0;
  int len=(int)item->text.size();
  if (!out || cap<=0) return len;
  if (len>=cap) len=cap-1;
  memcpy(out,item->text.data(),len*sizeof(u16)); out[len]=0;
  return len;
}
extern "C" int TRT_STDCALL trt_IsBadReadPtr(const void*, u64);
// MENUITEMTEMPLATE v0. Decode child lists recursively and release the
// complete partial tree on malformed data. MENUEX uses a different layout.
static void* unpack_menu(const u16*& p,unsigned depth,unsigned& words) {
  if (depth>16) return nullptr;
  void* h=trt_CreateMenu();
  if (!h) return nullptr;
  auto read=[&](u16& word) {
    if (!words || trt_IsBadReadPtr(p,2)) return false;
    --words; memcpy(&word,p++,2); return true;
  };
  for (;;) {
    u16 flags=0,id=0,ch=0;
    if (!read(flags) || (!(flags&16) && !read(id))) break;
    std::basic_string<u16> title;
    bool valid=false;
    while (title.size()<4096 && read(ch)) {
      if (!ch) { valid=true; break; }
      title.push_back(ch);
    }
    if (!valid) break;
    void* child=(flags&16) ? unpack_menu(p,depth+1,words) : nullptr;
    if ((flags&16) && !child) break;
    if (!trt_AppendMenuW(h,flags&~128u,child ? (uintptr_t)child : id,title.c_str())) {
      if (child) trt_DestroyMenu(child);
      break;
    }
    if (flags&128) return h;
  }
  trt_DestroyMenu(h);
  return nullptr;
}
void* TRT_STDCALL trt_LoadMenuIndirectW(const u16* p) {
  if (!p || trt_IsBadReadPtr(p,4) || (p[1]&1)) { trt_SetLastError(87); return nullptr; }
  if (p[0]) { trt_SetLastError(50); return nullptr; }
  p+=2+p[1]/2;
  unsigned words=32768;
  void* h=unpack_menu(p,0,words);
  if (!h) trt_SetLastError(13);
  return h;
}
int TRT_STDCALL trt_InsertMenuItemW(void* hmenu, u32 item, int fByPosition, const void* lpmi) {
  (void)hmenu; (void)item; (void)fByPosition; (void)lpmi;
  return 1;
}
int TRT_STDCALL trt_InsertMenuItemA(void* hmenu, u32 item, int fByPosition, const void* lpmi) {
  (void)hmenu; (void)item; (void)fByPosition; (void)lpmi;
  return 1;
}
int TRT_STDCALL trt_SetMenuItemInfoW(void* hmenu, u32 item, int fByPos, const void* lpmii) {
  (void)hmenu; (void)item; (void)fByPos; (void)lpmii;
  return 1;
}
int TRT_STDCALL trt_TrackPopupMenu(void* hMenu, u32 uFlags, int x, int y,
                                   int nReserved, void* hWnd, const void* prcRect) {
  (void)hMenu; (void)uFlags; (void)x; (void)y; (void)nReserved; (void)hWnd; (void)prcRect;
  return 0;
}
int TRT_STDCALL trt_TrackPopupMenuEx(void* hMenu, u32 uFlags, int x, int y,
                                     void* hwnd, void* lptpm) {
  (void)hMenu; (void)uFlags; (void)x; (void)y; (void)hwnd; (void)lptpm;
  return 0;
}
void* TRT_STDCALL trt_GetSubMenu(void* h,int pos) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* item=menu_find(h,pos,0x400);
  return item && (item->flags&16) ? (void*)(uintptr_t)item->id : nullptr;
}
void* TRT_STDCALL trt_GetSystemMenu(void*,int revert) {
  return revert ? nullptr : (void*)(uintptr_t)0x80003;
}
static u32 menu_bits(void* h,u32 key,u32 flags,u32 mask) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* item=menu_find(h,key,flags);
  if (!item) return ~0u;
  u32 old=item->flags&mask;
  item->flags=(item->flags&~mask)|(flags&mask);
  return old;
}
int TRT_STDCALL trt_EnableMenuItem(void* h,u32 key,u32 flags) { return (int)menu_bits(h,key,flags,3); }
u32 TRT_STDCALL trt_CheckMenuItem(void* h,u32 key,u32 flags) { return menu_bits(h,key,flags,8); }
int TRT_STDCALL trt_SetMenu(void* hWnd, void* hMenu) {
  (void)hWnd; (void)hMenu;
  return 1;
}
void* TRT_STDCALL trt_GetMenu(void* hWnd) { (void)hWnd; return nullptr; }
int TRT_STDCALL trt_DrawMenuBar(void* hWnd) { (void)hWnd; return 1; }

// ---- Touch & Pointer stubs ----
int TRT_STDCALL trt_EnableMouseInPointer(int enable) {
  trt_input_enable_mouse_pointer(enable != 0);
  return 1;
}
int TRT_STDCALL trt_IsMouseInPointerEnabled(void) {
  return trt_input_mouse_pointer_enabled();
}
int TRT_STDCALL trt_CloseTouchInputHandle(void* hTouchInput) { (void)hTouchInput; return 1; }
int TRT_STDCALL trt_GetTouchInputInfo(void* hTouchInput, u32 cInputs, void* pInputs, int cbSize) {
  (void)hTouchInput; (void)cInputs; (void)pInputs; (void)cbSize;
  return 0;
}
int TRT_STDCALL trt_RegisterTouchWindow(void* hwnd, u32 ulFlags) {
  (void)hwnd; (void)ulFlags;
  return 1;
}
int TRT_STDCALL trt_UnregisterTouchWindow(void* hwnd) { (void)hwnd; return 1; }
int TRT_STDCALL trt_IsTouchWindow(void* hwnd, u32* pulFlags) {
  (void)hwnd;
  if (pulFlags) *pulFlags = 0;
  return 0;
}
int TRT_STDCALL trt_GetPointerInfo(u32 pointerId, void* pointerInfo) {
  trt_mouse_pointer mouse{};
  if (!pointerInfo || !trt_input_get_mouse_pointer(pointerId, &mouse)) {
    trt_SetLastError(87);
    return 0;
  }
  // POINTER_INFO is a desktop API. Keep its x64 layout independent of
  // whether the host SDK exposes the structure to AppContainer builds.
  struct pointer_info {
    u32 type, id, frame, flags;
    u64 device, window;
    i32 pixel[2], himetric[2], pixel_raw[2], himetric_raw[2];
    u32 time, history;
    i32 wheel;
    u32 key_states;
    u64 performance_count;
    u32 button_change;
  } info{};
  static_assert(sizeof(pointer_info) == 96);
  info.type = 4;  // PT_MOUSE
  info.id = pointerId;
  info.frame = mouse.frame;
  info.flags = mouse.flags;
  info.device = 0x00060001u;
  info.window = mouse.window;
  info.pixel[0] = info.pixel_raw[0] = mouse.x;
  info.pixel[1] = info.pixel_raw[1] = mouse.y;
  info.himetric[0] = info.himetric_raw[0] = mouse.x * 2540 / 96;
  info.himetric[1] = info.himetric_raw[1] = mouse.y * 2540 / 96;
  info.time = mouse.time;
  info.history = 1;
  info.wheel = mouse.wheel;
  info.key_states = mouse.key_states;
  info.button_change = mouse.change;
  memcpy(pointerInfo, &info, sizeof(info));
  return 1;
}
int TRT_STDCALL trt_GetPointerTouchInfo(u32 pointerId, void* touchInfo) {
  (void)pointerId; (void)touchInfo;
  return 0;
}
int TRT_STDCALL trt_GetPointerPenInfo(u32 pointerId, void* penInfo) {
  (void)pointerId; (void)penInfo;
  return 0;
}
int TRT_STDCALL trt_GetPointerType(u32 pointerId, u32* pointerType) {
  trt_mouse_pointer mouse{};
  if (!pointerType || !trt_input_get_mouse_pointer(pointerId, &mouse)) {
    trt_SetLastError(87);
    return 0;
  }
  *pointerType = 4;  // PT_MOUSE
  return 1;
}
int TRT_STDCALL trt_GetPointerCursorId(u32 pointerId, u32* cursorId) {
  (void)pointerId;
  if (cursorId) *cursorId = 0;
  return 1;
}
int TRT_STDCALL trt_RegisterPointerDeviceNotifications(void* window, int notifyRange) {
  (void)window; (void)notifyRange;
  return 1;
}
int TRT_STDCALL trt_GetPointerDevices(u32* deviceCount, void* pointerDevices) {
  (void)pointerDevices;
  if (deviceCount) *deviceCount = 0;
  return 1;
}
int TRT_STDCALL trt_GetPointerInfoHistory(u32 pointerId, u32* entriesCount,
                                          void* pointerInfo) {
  (void)pointerId; (void)pointerInfo;
  if (entriesCount) *entriesCount = 0;
  trt_SetLastError(87);  // ERROR_INVALID_PARAMETER (no live pointer id)
  return 0;
}
int TRT_STDCALL trt_GetPointerTouchInfoHistory(u32 pointerId, u32* entriesCount,
                                               void* touchInfo) {
  (void)pointerId; (void)touchInfo;
  if (entriesCount) *entriesCount = 0;
  trt_SetLastError(87);
  return 0;
}
int TRT_STDCALL trt_GetPointerPenInfoHistory(u32 pointerId, u32* entriesCount,
                                             void* penInfo) {
  (void)pointerId; (void)penInfo;
  if (entriesCount) *entriesCount = 0;
  trt_SetLastError(87);
  return 0;
}
int TRT_STDCALL trt_EnableNonClientDpiScaling(void* hwnd) {
  (void)hwnd;
  return 1;
}
void* TRT_STDCALL trt_RegisterPowerSettingNotification(void* recipient,
                                                       const void* setting_guid,
                                                       u32 flags) {
  (void)recipient; (void)setting_guid; (void)flags;
  return (void*)(uintptr_t)0x50500001ULL;
}
int TRT_STDCALL trt_UnregisterPowerSettingNotification(void* handle) {
  (void)handle;
  return 1;
}

// ---- Desktop & WindowStation ----
int TRT_STDCALL trt_AttachThreadInput(u32 idAttach, u32 idAttachTo, int fAttach) {
  (void)idAttach; (void)idAttachTo; (void)fAttach;
  return 1;
}
void* TRT_STDCALL trt_GetThreadDesktop(u32 dwThreadId) {
  (void)dwThreadId;
  return (void*)(uintptr_t)0x00090001ULL;
}
void* TRT_STDCALL trt_GetProcessWindowStation(void) {
  return (void*)(uintptr_t)0x00090002ULL;
}
int TRT_STDCALL trt_SetProcessWindowStation(void* hWinSta) { (void)hWinSta; return 1; }
int TRT_STDCALL trt_SetThreadDesktop(void* hDesktop) { (void)hDesktop; return 1; }
int TRT_STDCALL trt_GetUserObjectInformationW(void* hObj, int nIndex, void* pvInfo,
                                              u32 nLength, u32* lpnLengthNeeded) {
  (void)hObj;
  // UOI_FLAGS = 1 -> USEROBJECTFLAGS {fInherit=0, fReserved=0, dwFlags=1 (WSF_VISIBLE)}
  if (nIndex == 1 && pvInfo && nLength >= 12) {
    u32* f = (u32*)pvInfo;
    f[0] = 0; f[1] = 0; f[2] = 1;
    if (lpnLengthNeeded) *lpnLengthNeeded = 12;
    return 1;
  }
  if (nIndex == 2 /*UOI_NAME*/ && pvInfo && nLength >= 16) {
    u16* s = (u16*)pvInfo;
    static const char k_def[] = "Default";
    for (int i = 0; i < 8; ++i) s[i] = (u16)k_def[i];
    if (lpnLengthNeeded) *lpnLengthNeeded = 16;
    return 1;
  }
  if (lpnLengthNeeded) *lpnLengthNeeded = 16;
  return 0;
}
int TRT_STDCALL trt_GetUserObjectInformationA(void* hObj, int nIndex, void* pvInfo,
                                              u32 nLength, u32* lpnLengthNeeded) {
  (void)hObj;
  if (nIndex == 1 && pvInfo && nLength >= 12) {
    u32* f = (u32*)pvInfo;
    f[0] = 0; f[1] = 0; f[2] = 1;
    if (lpnLengthNeeded) *lpnLengthNeeded = 12;
    return 1;
  }
  if (nIndex == 2 && pvInfo && nLength >= 8) {
    snprintf((char*)pvInfo, nLength, "Default");
    if (lpnLengthNeeded) *lpnLengthNeeded = 8;
    return 1;
  }
  if (lpnLengthNeeded) *lpnLengthNeeded = 8;
  return 0;
}

// ---- Rect, Paint & DC helpers ----
int TRT_STDCALL trt_InvalidateRect(u64 hwnd, const void* rect, int erase) {
  (void)erase;  // the window is repainted with its own background class
  trt_user32_invalidate((void*)(uintptr_t)hwnd, (const i32*)rect);
  return 1;
}
int TRT_STDCALL trt_ValidateRect(void* hwnd, const void* lpRect) {
  trt_user32_validate(hwnd, (const i32*)lpRect);
  return 1;
}
int TRT_STDCALL trt_InvalidateRgn(void* hwnd, void* hRgn, int bErase) {
  (void)bErase;
  if (!hwnd || !hRgn) return 0;
  i32 rc[4] = {0, 0, 0, 0};
  const int kind = trt_GetRgnBox(hRgn, rc);
  if (kind == 0) return 0;  // invalid region handle
  if (kind == 1) return 1;  // NULLREGION: nothing to invalidate
  trt_user32_invalidate(hwnd, rc);
  return 1;
}
int TRT_STDCALL trt_ValidateRgn(void* hwnd, void* hRgn) {
  (void)hwnd; (void)hRgn;
  return 1;
}
int TRT_STDCALL trt_RedrawWindow(void* hwnd, const void* lprcUpdate,
                                 void* hrgnUpdate, u32 flags) {
  // RDW_INVALIDATE 0x0001, RDW_ERASE 0x0004, RDW_VALIDATE 0x0008,
  // RDW_UPDATENOW 0x0100, RDW_ERASENOW 0x0200.
  if (!hwnd) return 0;
  if (flags & 0x0008u /*RDW_VALIDATE*/) {
    trt_user32_validate(hwnd, (const i32*)lprcUpdate);
    return 1;
  }
  if (flags & 0x0001u /*RDW_INVALIDATE*/) {
    if (hrgnUpdate) {
      i32 rc[4] = {0, 0, 0, 0};
      if (trt_GetRgnBox(hrgnUpdate, rc) > 1) trt_user32_invalidate(hwnd, rc);
    } else {
      trt_user32_invalidate(hwnd, (const i32*)lprcUpdate);
    }
  }
  if (flags & 0x0200u /*RDW_ERASENOW*/) {
    void* hdc = trt_GetDC(hwnd);
    trt_SendMessageW(hwnd, 0x0014u /*WM_ERASEBKGND*/, (u64)(uintptr_t)hdc, 0);
    trt_ReleaseDC(hwnd, hdc);
  }
  if (flags & 0x0100u /*RDW_UPDATENOW*/) {
    trt_SendMessageW(hwnd, 0x000Fu /*WM_PAINT*/, 0, 0);
  }
  return 1;
}
void* TRT_STDCALL trt_BeginPaint(void* hwnd, void* lpPaint) {
  // PAINTSTRUCT on x64 (72 bytes): hdc(8), fErase(4), rcPaint(16), ...
  void* hdc = trt_GetDC(hwnd);
  {
    char line[96];
    snprintf(line, sizeof(line), "user32: BeginPaint(hwnd=0x%llx) -> hdc=%p",
             (unsigned long long)(uintptr_t)hwnd, hdc);
    trt_core_log(line);
  }
  if (lpPaint) {
    memset(lpPaint, 0, 72);
    *(void**)lpPaint = hdc;
    *(i32*)((u8*)lpPaint + 8) = 1;
    rect_i32* rc = (rect_i32*)((u8*)lpPaint + 12);
    // rcPaint is what the window actually owes a repaint to (the paint cycle
    // invalidates the client, InvalidateRect can narrow it), else its client.
    i32 cw = 1920, ch = 1080;
    trt_user32_client_size(hwnd, &cw, &ch);
    i32 upd[4] = {0, 0, cw, ch};
    if (hwnd) trt_user32_update_rect(hwnd, upd);
    rc->l = upd[0];
    rc->t = upd[1];
    rc->r = upd[2];
    rc->b = upd[3];
    if (hwnd) trt_user32_validate(hwnd, nullptr);  // BeginPaint consumes it
  }
  return hdc;
}
int TRT_STDCALL trt_EndPaint(void* hwnd, const void* lpPaint) {
  if (lpPaint) trt_ReleaseDC(hwnd, *(void* const*)lpPaint);
  return 1;
}
void* TRT_STDCALL trt_GetWindowDC(void* hwnd) { return trt_GetDC(hwnd); }
void* TRT_STDCALL trt_GetDCEx(void* hwnd, void* hrgnClip, u32 flags) {
  (void)hrgnClip; (void)flags;
  return trt_GetDC(hwnd);
}
int TRT_STDCALL trt_GetUpdateRect(void* hwnd, void* lpRect, int bErase) {
  (void)bErase;
  i32 rc[4] = {0, 0, 0, 0};
  const int owed = hwnd ? trt_user32_update_rect(hwnd, rc) : 0;
  if (!owed) return 0;  // nothing owed: leave lpRect untouched
  if (lpRect) memcpy(lpRect, rc, sizeof(rc));
  return 1;
}
int TRT_STDCALL trt_GetUpdateRgn(void* hwnd, void* hRgn, int bErase) {
  (void)hwnd; (void)hRgn; (void)bErase;
  return 1;  // NULLREGION
}
int TRT_STDCALL trt_LockWindowUpdate(void* hWndLock) { (void)hWndLock; return 1; }
int TRT_STDCALL trt_ScrollWindowEx(void* hWnd, int dx, int dy, const void* prcScroll,
                                   const void* prcClip, void* hrgnUpdate,
                                   void* prcUpdate, u32 flags) {
  // Real scroll: move the window DC's pixels, like GDI does before the app
  // repaints the exposed strip. List panes that blit-and-shift depend on this.
  (void)prcClip;
  (void)hrgnUpdate;
  (void)flags;
  if (!hWnd) return 0;
  void* hdc = trt_GetDC(hWnd);
  if (!hdc) {
    trt_core_log("user32: ScrollWindowEx -> no DC for the window (no scroll)");
    return 0;
  }
  i32 l = 0, t = 0, r = 0, b = 0;
  if (prcScroll) {
    const i32* rc = (const i32*)prcScroll;
    l = rc[0];
    t = rc[1];
    r = rc[2];
    b = rc[3];
  } else {
    i32 cw = 0, ch = 0;
    trt_user32_client_size(hWnd, &cw, &ch);
    r = cw;
    b = ch;
  }
  trt_raster::scroll(hdc, dx, dy, l, t, r, b);
  trt_ReleaseDC(hWnd, hdc);
  if (prcUpdate) {
    // The strip that scrolling exposed is the update rectangle.
    i32* rc = (i32*)prcUpdate;
    if (prcScroll) {
      const i32* s = (const i32*)prcScroll;
      rc[0] = dx > 0 ? s[0] : (dx < 0 ? s[2] + dx : s[0]);
      rc[1] = dy > 0 ? s[1] : (dy < 0 ? s[3] + dy : s[1]);
      rc[2] = dx > 0 ? s[0] + dx : s[2];
      rc[3] = dy > 0 ? s[1] + dy : s[3];
    } else {
      rc[0] = rc[1] = 0;
      rc[2] = r;
      rc[3] = b;
    }
  }
  return 1;
}
int TRT_STDCALL trt_ScrollWindow(void* w,int dx,int dy,const i32* rect,const i32* clip) {
  i32 region[4]={0,0,0,0};
  if (rect) memcpy(region,rect,16);
  else trt_user32_client_size(w,&region[2],&region[3]);
  if (clip) {
    for (int i=0;i<2;++i) {
      if (region[i]<clip[i]) region[i]=clip[i];
      if (region[i+2]>clip[i+2]) region[i+2]=clip[i+2];
    }
  }
  if (!w || dx < -1000000 || dy < -1000000 || dx > 1000000 || dy > 1000000) return 0;
  return trt_ScrollWindowEx(w,dx,dy,region,clip,nullptr,nullptr,0)!=0;
}
// FillRect/FrameRect/InvertRect are the rectangle primitives dialogs and
// controls use to paint themselves; they take the brush as an argument instead
// of a DC selection. They now write the DC's raster surface.
int TRT_STDCALL trt_FillRect(void* hDC, const void* lprc, void* hbr) {
  if (!hDC || !lprc) {
    trt_core_log("user32: FillRect -> 0 (NULL DC or rect)");
    return 0;
  }
  const i32* r = (const i32*)lprc;
  if ((u32)(uintptr_t)hbr == 0x80000005u) return 1;  // NULL_BRUSH: nothing
  trt_raster::fill(hDC, r[0], r[1], r[2], r[3], trt_gdi_brush_color(hbr));
  return 1;
}
int TRT_STDCALL trt_FrameRect(void* hDC, const void* lprc, void* hbr) {
  if (!hDC || !lprc) return 0;
  const i32* r = (const i32*)lprc;
  if ((u32)(uintptr_t)hbr == 0x80000005u) return 1;
  trt_raster::frame(hDC, r[0], r[1], r[2], r[3], trt_gdi_brush_color(hbr), 1);
  return 1;
}
int TRT_STDCALL trt_InvertRect(void* hDC, const void* lprc) {
  if (!hDC || !lprc) return 0;
  const i32* r = (const i32*)lprc;
  trt_raster::blit(hDC, r[0], r[1], r[2] - r[0], r[3] - r[1], hDC, r[0], r[1],
                   0x00550009u /*DSTINVERT*/, 0);
  return 1;
}
int TRT_STDCALL trt_SetRect(void* lprc, int xLeft, int yTop, int xRight, int yBottom) {
  if (!lprc) return 0;
  rect_i32* r = (rect_i32*)lprc;
  r->l = xLeft; r->t = yTop; r->r = xRight; r->b = yBottom;
  return 1;
}
int TRT_STDCALL trt_SetRectEmpty(void* lprc) {
  if (!lprc) return 0;
  memset(lprc, 0, 16);
  return 1;
}
int TRT_STDCALL trt_CopyRect(void* lprcDst, const void* lprcSrc) {
  if (!lprcDst || !lprcSrc) return 0;
  memcpy(lprcDst, lprcSrc, 16);
  return 1;
}
int TRT_STDCALL trt_PtInRect(const void* lprc, u64 pt) {
  if (!lprc) return 0;
  const rect_i32* r = (const rect_i32*)lprc;
  i32 x = (i32)(u32)pt;
  i32 y = (i32)(u32)(pt >> 32);
  return (x >= r->l && x < r->r && y >= r->t && y < r->b) ? 1 : 0;
}
int TRT_STDCALL trt_IntersectRect(void* lprcDst, const void* lprcSrc1, const void* lprcSrc2) {
  if (!lprcDst || !lprcSrc1 || !lprcSrc2) return 0;
  const rect_i32* a = (const rect_i32*)lprcSrc1;
  const rect_i32* b = (const rect_i32*)lprcSrc2;
  rect_i32* o = (rect_i32*)lprcDst;
  o->l = a->l > b->l ? a->l : b->l;
  o->t = a->t > b->t ? a->t : b->t;
  o->r = a->r < b->r ? a->r : b->r;
  o->b = a->b < b->b ? a->b : b->b;
  if (o->l >= o->r || o->t >= o->b) {
    memset(o, 0, 16);
    return 0;
  }
  return 1;
}
int TRT_STDCALL trt_SubtractRect(void* lprcDst, const void* lprcSrc1, const void* lprcSrc2) {
  (void)lprcSrc2;
  return trt_CopyRect(lprcDst, lprcSrc1);
}
int TRT_STDCALL trt_EqualRect(const void* lprc1, const void* lprc2) {
  if (!lprc1 || !lprc2) return 0;
  return memcmp(lprc1, lprc2, 16) == 0 ? 1 : 0;
}
int TRT_STDCALL trt_IsRectEmpty(const void* lprc) {
  if (!lprc) return 1;
  const rect_i32* r = (const rect_i32*)lprc;
  return (r->l >= r->r || r->t >= r->b) ? 1 : 0;
}

int TRT_STDCALL trt_MoveWindow(u64 hwnd, int x, int y, int w, int h,
                               int repaint) {
  // Route the same move/resize through the window registry.
  constexpr u32 no_zorder = 0x0004u, no_activate = 0x0010u, no_redraw = 0x0008u;
  return trt_SetWindowPos(reinterpret_cast<void*>(static_cast<uintptr_t>(hwnd)),
                         nullptr, x, y, w, h,
                         no_zorder | no_activate | (repaint ? 0 : no_redraw));
}

// ---- DPI & System Parameters ----
u32 TRT_STDCALL trt_GetDpiForWindow(void* hwnd) { (void)hwnd; return 96; }
u32 TRT_STDCALL trt_GetDpiForSystem(void) { return 96; }
int TRT_STDCALL trt_SetProcessDPIAware(void) { return 1; }
int TRT_STDCALL trt_SetProcessDpiAwarenessContext(void* value) {
  (void)value;
  return 1;
}
int TRT_STDCALL trt_AreDpiAwarenessContextsEqual(void* dpiContextA, void* dpiContextB) {
  return dpiContextA == dpiContextB ? 1 : 0;
}
static thread_local intptr_t t_thread_dpi_ctx = -4;  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2

int TRT_STDCALL trt_IsValidDpiAwarenessContext(void* value) {
  const intptr_t v = (intptr_t)value;
  return (v <= -1 && v >= -5) ? 1 : 0;
}
void* TRT_STDCALL trt_SetThreadDpiAwarenessContext(void* value) {
  if (!trt_IsValidDpiAwarenessContext(value)) return nullptr;
  void* prev = (void*)t_thread_dpi_ctx;
  t_thread_dpi_ctx = (intptr_t)value;
  return prev;
}
int TRT_STDCALL trt_GetAwarenessFromDpiAwarenessContext(void* value) {
  const intptr_t v = (intptr_t)value;
  if (v == -2) return 1;            // DPI_AWARENESS_SYSTEM_AWARE
  if (v == -3 || v == -4) return 2; // DPI_AWARENESS_PER_MONITOR_AWARE
  return 0;                         // DPI_AWARENESS_UNAWARE
}
void* TRT_STDCALL trt_GetThreadDpiAwarenessContext(void) {
  return (void*)t_thread_dpi_ctx;
}
void* TRT_STDCALL trt_GetWindowDpiAwarenessContext(void* hwnd) {
  (void)hwnd;
  return (void*)(intptr_t)-4;
}
int TRT_STDCALL trt_GetSystemMetricsForDpi(int nIndex, u32 dpi) {
  (void)dpi;
  return trt_GetSystemMetrics(nIndex);
}

int TRT_STDCALL trt_SystemParametersInfoW(u32 action, u32 psize, void* param,
                                          u32 flags) {
  (void)flags;
  switch (action) {
    case 0x0003: {  // SPI_GETMOUSE
      // Wine dlls/win32u/sysparams.c:5751-5753,6245-6249 @ 42c95e676ec8:
      // {MouseThreshold1=6, MouseThreshold2=10, MouseSpeed=1}
      // (differs from 10 for MouseSpeed in some legacy docs; follows Wine).
      if (!param) { trt_SetLastError(87); return 0; }
      const i32 vals[3] = {6, 10, 1};
      memcpy(param, vals, sizeof(vals));
      return 1;
    }
    case 0x0005:  // SPI_GETBORDER — Wine sysparams.c:5769,5189,6255-6258 @ 42c95e676ec8
      return spi_write_u32(param, 1u);
    case 0x000A:  // SPI_GETKEYBOARDSPEED — Wine sysparams.c:5733,6262-6264 @ 42c95e676ec8
      return spi_write_u32(param, 31u);
    case 0x000E:  // SPI_GETSCREENSAVETIMEOUT — Wine sysparams.c:5744,6282-6284 @ 42c95e676ec8 (300s; differs from 600s MSDN default)
      return spi_write_u32(param, 300u);
    case 0x0010:  // SPI_GETSCREENSAVEACTIVE — Wine sysparams.c:5762,6288-6290 @ 42c95e676ec8 (TRUE; differs from 0 when no saver set)
      return spi_write_u32(param, 1u);
    case 0x0016:  // SPI_GETKEYBOARDDELAY — Wine sysparams.c:5732,6308-6310 @ 42c95e676ec8
      return spi_write_u32(param, 1u);
    case 0x0019:  // SPI_GETICONTITLEWRAP — Wine sysparams.c:5766,6324-6326 @ 42c95e676ec8
      return spi_write_u32(param, 1u);
    case 0x001B:  // SPI_GETMENUDROPALIGNMENT — Wine sysparams.c:5749,6330-6332 @ 42c95e676ec8
      return spi_write_u32(param, 0u);
    case 0x0026:  // SPI_GETDRAGFULLWINDOWS — Wine sysparams.c:5756,6366-6368 @ 42c95e676ec8 (FALSE; differs from Vista+ default 1)
      return spi_write_u32(param, 0u);
    case 0x0029: {  // SPI_GETNONCLIENTMETRICS
      if (!param) { trt_SetLastError(87); return 0; }
      struct trt_nonclientmetrics_w {
        u32 cbSize;
        i32 iBorderWidth;
        i32 iScrollWidth;
        i32 iScrollHeight;
        i32 iCaptionWidth;
        i32 iCaptionHeight;
        trt_logfont_w lfCaptionFont;
        i32 iSmCaptionWidth;
        i32 iSmCaptionHeight;
        trt_logfont_w lfSmCaptionFont;
        i32 iMenuWidth;
        i32 iMenuHeight;
        trt_logfont_w lfMenuFont;
        trt_logfont_w lfStatusFont;
        trt_logfont_w lfMessageFont;
        i32 iPaddedBorderWidth;
      };
      static_assert(sizeof(trt_nonclientmetrics_w) == 504, "NONCLIENTMETRICSW size");

      u32 caller_size = *(u32*)param;
      if (caller_size != sizeof(trt_nonclientmetrics_w) &&
          caller_size != sizeof(trt_nonclientmetrics_w) - 4) {
        if (psize == sizeof(trt_nonclientmetrics_w) ||
            psize == sizeof(trt_nonclientmetrics_w) - 4) {
          caller_size = psize;
        } else if (caller_size == 0) {
          caller_size = sizeof(trt_nonclientmetrics_w);
        }
      }
      trt_nonclientmetrics_w ncm = {};
      ncm.cbSize = caller_size;
      ncm.iBorderWidth = 1;
      ncm.iScrollWidth = 17;
      ncm.iScrollHeight = 17;
      ncm.iCaptionWidth = 19;
      ncm.iCaptionHeight = 19;
      ncm.iSmCaptionWidth = 15;
      ncm.iSmCaptionHeight = 15;
      ncm.iMenuWidth = 19;
      ncm.iMenuHeight = 19;
      ncm.iPaddedBorderWidth = 4;

      spi_fill_logfont_w(ncm.lfCaptionFont);
      spi_fill_logfont_w(ncm.lfSmCaptionFont);
      spi_fill_logfont_w(ncm.lfMenuFont);
      spi_fill_logfont_w(ncm.lfStatusFont);
      spi_fill_logfont_w(ncm.lfMessageFont);

      const u32 copy_sz = (caller_size < sizeof(trt_nonclientmetrics_w))
                              ? caller_size
                              : (u32)sizeof(trt_nonclientmetrics_w);
      memcpy(param, &ncm, copy_sz);
      return 1;
    }
    case 0x002B: {  // SPI_GETMINIMIZEDMETRICS
      // Wine dlls/win32u/sysparams.c:5735-5738,6426-6440 & winuser.h:2656 @ 42c95e676ec8:
      // cbSize=20, iWidth=154, iHorzGap=0, iVertGap=0, iArrange=ARW_HIDE (8).
      struct trt_minimizedmetrics {
        u32 cbSize;
        i32 iWidth;
        i32 iHorzGap;
        i32 iVertGap;
        i32 iArrange;
      };
      static_assert(sizeof(trt_minimizedmetrics) == 20, "MINIMIZEDMETRICS size");
      auto* mm = static_cast<trt_minimizedmetrics*>(param);
      if (!mm || mm->cbSize != sizeof(*mm) || (psize && psize != sizeof(*mm))) {
        trt_SetLastError(87);
        return 0;
      }
      mm->iWidth = 154;
      mm->iHorzGap = 0;
      mm->iVertGap = 0;
      mm->iArrange = 8;  // ARW_HIDE
      return 1;
    }
    case 0x002D: {  // SPI_GETICONMETRICS
      if (!param) { trt_SetLastError(87); return 0; }
      struct trt_iconmetrics_w {
        u32 cbSize;
        i32 iHorzSpacing;
        i32 iVertSpacing;
        i32 iTitleWrap;
        trt_logfont_w lfFont;
      };
      static_assert(sizeof(trt_iconmetrics_w) == 108, "ICONMETRICSW size");
      u32 caller_size = *(u32*)param;
      if (caller_size == 0) caller_size = sizeof(trt_iconmetrics_w);
      trt_iconmetrics_w im = {};
      im.cbSize = caller_size;
      im.iHorzSpacing = 75;
      im.iVertSpacing = 75;
      im.iTitleWrap = 1;
      spi_fill_logfont_w(im.lfFont);
      const u32 copy_sz = (caller_size < sizeof(trt_iconmetrics_w))
                              ? caller_size
                              : (u32)sizeof(trt_iconmetrics_w);
      memcpy(param, &im, copy_sz);
      return 1;
    }
    case 0x0030: {  // SPI_GETWORKAREA
      if (!param) { trt_SetLastError(87); return 0; }
      auto* area = static_cast<rect_i32*>(param);
      area->l = area->t = 0;
      trt_display_size(&area->r, &area->b);
      return 1;
    }
    case 0x0044:  // SPI_GETKEYBOARDPREF — Wine sysparams.c:5757,6665-6667 @ 42c95e676ec8 (TRUE; differs from MSDN default 0)
      return spi_write_u32(param, 1u);
    case 0x0046:  // SPI_GETSCREENREADER — Wine sysparams.c:5761,6671-6673 @ 42c95e676ec8
      return spi_write_u32(param, 0u);
    case 0x0048: {  // SPI_GETANIMATION
      struct animation_info { u32 size; i32 minimize_animation; };
      auto* info = static_cast<animation_info*>(param);
      if (!info || info->size != sizeof(*info) || (psize && psize != sizeof(*info))) {
        trt_SetLastError(87);
        return 0;
      }
      info->minimize_animation = 0;
      return 1;
    }
    case 0x004A:  // SPI_GETFONTSMOOTHING — Wine sysparams.c:5730,6694-6697 @ 42c95e676ec8
      return spi_write_u32(param, 1u);
    case 0x0062:  // SPI_GETMOUSEHOVERWIDTH — Wine sysparams.c:5741,6762-6764 @ 42c95e676ec8
      return spi_write_u32(param, 4u);
    case 0x0064:  // SPI_GETMOUSEHOVERHEIGHT — Wine sysparams.c:5739,6768-6770 @ 42c95e676ec8
      return spi_write_u32(param, 4u);
    case 0x0066:  // SPI_GETMOUSEHOVERTIME — Wine sysparams.c:5740,6774-6776 @ 42c95e676ec8
      return spi_write_u32(param, 400u);
    case 0x0068:  // SPI_GETWHEELSCROLLLINES — Wine sysparams.c:5746,6780-6782 @ 42c95e676ec8
      return spi_write_u32(param, 3u);
    case 0x006C:  // SPI_GETWHEELSCROLLCHARS — Wine sysparams.c:5745,6792-6794 @ 42c95e676ec8
      return spi_write_u32(param, 3u);
    case 0x006E:  // SPI_GETSHOWIMEUI — MSDN default TRUE (Wine sysparams.c:6799 is WINE_SPI_FIXME)
      return spi_write_u32(param, 1u);
    case 0x0070:  // SPI_GETMOUSESPEED — Wine sysparams.c:5742,6802-6804 @ 42c95e676ec8
      return spi_write_u32(param, 10u);
    case 0x0072:  // SPI_GETSCREENSAVERRUNNING — Wine sysparams.c:5763,6808-6810 @ 42c95e676ec8
      return spi_write_u32(param, 0u);
    case 0x0073: {  // SPI_GETDESKWALLPAPER — Wine sysparams.c:5381,5800,6811-6813 @ 42c95e676ec8
      // uiParam is character capacity (WCHAR count) per MSDN & Wine lstrcpynW(ptr, L"", uiParam).
      if (!param || psize == 0) { trt_SetLastError(87); return 0; }
      *static_cast<u16*>(param) = 0;
      return 1;
    }
    case 0x100A:  // SPI_GETKEYBOARDCUES — Wine sysparams.c:5804,5818,6844-6846 @ 42c95e676ec8 (user_prefs[0]=0x10 & 0x20 == 0)
      return spi_write_u32(param, 0u);
    case 0x1012:  // SPI_GETMENUFADE — Wine sysparams.c:5804,5821,6862-6864 @ 42c95e676ec8 (user_prefs[1]=0x00 & 0x02 == 0)
      return spi_write_u32(param, 0u);
    case 0x1014:  // SPI_GETSELECTIONFADE — Wine sysparams.c:5804,5822,6868-6870 @ 42c95e676ec8 (user_prefs[1]=0x00 & 0x04 == 0)
      return spi_write_u32(param, 0u);
    case 0x1016:  // SPI_GETTOOLTIPANIMATION — Wine sysparams.c:5804,5823,6874-6876 @ 42c95e676ec8 (user_prefs[1]=0x00 & 0x08 == 0)
      return spi_write_u32(param, 0u);
    case 0x101A:  // SPI_GETCURSORSHADOW — Wine sysparams.c:5804,5825,6886-6888 @ 42c95e676ec8 (user_prefs[1]=0x00 & 0x20 == 0)
      return spi_write_u32(param, 0u);
    case 0x101C:  // SPI_GETMOUSESONAR — Wine sysparams.c:5804,5826,6892-6894 @ 42c95e676ec8 (user_prefs[1]=0x00 & 0x40 == 0)
      return spi_write_u32(param, 0u);
    case 0x101E:  // SPI_GETMOUSECLICKLOCK — Wine sysparams.c:5804,5827,6898-6900 @ 42c95e676ec8 (user_prefs[1]=0x00 & 0x80 == 0)
      return spi_write_u32(param, 0u);
    case 0x1020:  // SPI_GETMOUSEVANISH — Wine sysparams.c:5804,5828,6904-6906 @ 42c95e676ec8 (user_prefs[2]=0x00 & 0x01 == 0)
      return spi_write_u32(param, 0u);
    case 0x2006:  // SPI_GETCARETWIDTH — Wine sysparams.c:5786,6979-6981 @ 42c95e676ec8
      return spi_write_u32(param, 1u);
    case 0x2008:  // SPI_GETMOUSECLICKLOCKTIME — Wine sysparams.c:5796,6985-6987 @ 42c95e676ec8
      return spi_write_u32(param, 1200u);
    case 0x200A:  // SPI_GETFONTSMOOTHINGTYPE — Wine sysparams.c:5792,6991-6993 @ 42c95e676ec8 (FE_FONTSMOOTHINGSTANDARD=1; differs from Vista+ ClearType=2)
      return spi_write_u32(param, 1u);
    case 0x200C:  // SPI_GETFONTSMOOTHINGCONTRAST — Wine sysparams.c:5790,6997-6999 @ 42c95e676ec8 (0; differs from MSDN ClearType contrast=1200)
      return spi_write_u32(param, 0u);
    case 0x2012:  // SPI_GETFONTSMOOTHINGORIENTATION — Wine sysparams.c:5791,7015-7017 @ 42c95e676ec8 (FE_FONTSMOOTHINGORIENTATIONRGB=1)
      return spi_write_u32(param, 1u);

    // SET counterparts: accepted with no persistent effect (no system settings
    // to mutate inside the UWP sandbox, and no fake mutable state stored).
    case 0x0004:  // SPI_SETMOUSE
    case 0x0006:  // SPI_SETBORDER
    case 0x000B:  // SPI_SETKEYBOARDSPEED
    case 0x000F:  // SPI_SETSCREENSAVETIMEOUT
    case 0x0011:  // SPI_SETSCREENSAVEACTIVE
    case 0x0014:  // SPI_SETDESKWALLPAPER
    case 0x0017:  // SPI_SETKEYBOARDDELAY
    case 0x001A:  // SPI_SETICONTITLEWRAP
    case 0x001C:  // SPI_SETMENUDROPALIGNMENT
    case 0x0025:  // SPI_SETDRAGFULLWINDOWS
    case 0x002A:  // SPI_SETNONCLIENTMETRICS
    case 0x002C:  // SPI_SETMINIMIZEDMETRICS
    case 0x002E:  // SPI_SETICONMETRICS
    case 0x002F:  // SPI_SETWORKAREA
    case 0x0045:  // SPI_SETKEYBOARDPREF
    case 0x0047:  // SPI_SETSCREENREADER
    case 0x0049:  // SPI_SETANIMATION
    case 0x004B:  // SPI_SETFONTSMOOTHING
    case 0x0061:  // SPI_SETSCREENSAVERRUNNING
    case 0x0063:  // SPI_SETMOUSEHOVERWIDTH
    case 0x0065:  // SPI_SETMOUSEHOVERHEIGHT
    case 0x0067:  // SPI_SETMOUSEHOVERTIME
    case 0x0069:  // SPI_SETWHEELSCROLLLINES
    case 0x006D:  // SPI_SETWHEELSCROLLCHARS
    case 0x006F:  // SPI_SETSHOWIMEUI
    case 0x0071:  // SPI_SETMOUSESPEED
    case 0x100B:  // SPI_SETKEYBOARDCUES
    case 0x1013:  // SPI_SETMENUFADE
    case 0x1015:  // SPI_SETSELECTIONFADE
    case 0x1017:  // SPI_SETTOOLTIPANIMATION
    case 0x101B:  // SPI_SETCURSORSHADOW
    case 0x101D:  // SPI_SETMOUSESONAR
    case 0x101F:  // SPI_SETMOUSECLICKLOCK
    case 0x1021:  // SPI_SETMOUSEVANISH
    case 0x2007:  // SPI_SETCARETWIDTH
    case 0x2009:  // SPI_SETMOUSECLICKLOCKTIME
    case 0x200B:  // SPI_SETFONTSMOOTHINGTYPE
    case 0x200D:  // SPI_SETFONTSMOOTHINGCONTRAST
    case 0x2013:  // SPI_SETFONTSMOOTHINGORIENTATION
      return 1;

    default:
      spi_log_unknown_once(action, psize);
      return 1;
  }
}
int TRT_STDCALL trt_SystemParametersInfoA(u32 action, u32 psize, void* param,
                                          u32 flags) {
  if (action == 0x0029) {  // SPI_GETNONCLIENTMETRICS
    if (!param) { trt_SetLastError(87); return 0; }
    struct trt_nonclientmetrics_a {
      u32 cbSize;
      i32 iBorderWidth;
      i32 iScrollWidth;
      i32 iScrollHeight;
      i32 iCaptionWidth;
      i32 iCaptionHeight;
      trt_logfont_a lfCaptionFont;
      i32 iSmCaptionWidth;
      i32 iSmCaptionHeight;
      trt_logfont_a lfSmCaptionFont;
      i32 iMenuWidth;
      i32 iMenuHeight;
      trt_logfont_a lfMenuFont;
      trt_logfont_a lfStatusFont;
      trt_logfont_a lfMessageFont;
      i32 iPaddedBorderWidth;
    };
    static_assert(sizeof(trt_nonclientmetrics_a) == 344, "NONCLIENTMETRICSA size");

    u32 caller_size = *(u32*)param;
    if (caller_size != sizeof(trt_nonclientmetrics_a) &&
        caller_size != sizeof(trt_nonclientmetrics_a) - 4) {
      if (psize == sizeof(trt_nonclientmetrics_a) ||
          psize == sizeof(trt_nonclientmetrics_a) - 4) {
        caller_size = psize;
      } else if (caller_size == 0) {
        caller_size = sizeof(trt_nonclientmetrics_a);
      }
    }
    trt_nonclientmetrics_a ncm = {};
    ncm.cbSize = caller_size;
    ncm.iBorderWidth = 1;
    ncm.iScrollWidth = 17;
    ncm.iScrollHeight = 17;
    ncm.iCaptionWidth = 19;
    ncm.iCaptionHeight = 19;
    ncm.iSmCaptionWidth = 15;
    ncm.iSmCaptionHeight = 15;
    ncm.iMenuWidth = 19;
    ncm.iMenuHeight = 19;
    ncm.iPaddedBorderWidth = 4;

    spi_fill_logfont_a(ncm.lfCaptionFont);
    spi_fill_logfont_a(ncm.lfSmCaptionFont);
    spi_fill_logfont_a(ncm.lfMenuFont);
    spi_fill_logfont_a(ncm.lfStatusFont);
    spi_fill_logfont_a(ncm.lfMessageFont);

    const u32 copy_sz = (caller_size < sizeof(trt_nonclientmetrics_a))
                            ? caller_size
                            : (u32)sizeof(trt_nonclientmetrics_a);
    memcpy(param, &ncm, copy_sz);
    return 1;
  }
  if (action == 0x002D) {  // SPI_GETICONMETRICS
    if (!param) { trt_SetLastError(87); return 0; }
    struct trt_iconmetrics_a {
      u32 cbSize;
      i32 iHorzSpacing;
      i32 iVertSpacing;
      i32 iTitleWrap;
      trt_logfont_a lfFont;
    };
    static_assert(sizeof(trt_iconmetrics_a) == 76, "ICONMETRICSA size");
    u32 caller_size = *(u32*)param;
    if (caller_size == 0) caller_size = sizeof(trt_iconmetrics_a);
    trt_iconmetrics_a im = {};
    im.cbSize = caller_size;
    im.iHorzSpacing = 75;
    im.iVertSpacing = 75;
    im.iTitleWrap = 1;
    spi_fill_logfont_a(im.lfFont);
    const u32 copy_sz = (caller_size < sizeof(trt_iconmetrics_a))
                            ? caller_size
                            : (u32)sizeof(trt_iconmetrics_a);
    memcpy(param, &im, copy_sz);
    return 1;
  }
  if (action == 0x0073) {  // SPI_GETDESKWALLPAPER — ANSI char buffer
    // Wine user32/sysparams.c:380-386 & win32u/sysparams.c:5800 @ 42c95e676ec8:
    // default wallpaper is empty; uiParam is buffer size in chars. Never write past uiParam bytes.
    if (!param || psize == 0) { trt_SetLastError(87); return 0; }
    *static_cast<char*>(param) = '\0';
    return 1;
  }
  return trt_SystemParametersInfoW(action, psize, param, flags);
}
int TRT_STDCALL trt_SystemParametersInfoForDpi(u32 uiAction, u32 uiParam,
                                               void* pvParam, u32 fWinIni,
                                               u32 dpi) {
  (void)dpi;
  return trt_SystemParametersInfoW(uiAction, uiParam, pvParam, fWinIni);
}
u32 TRT_STDCALL trt_GetSysColor(int nIndex) {
  (void)nIndex;
  return 0x00202020u;
}
void* TRT_STDCALL trt_GetSysColorBrush(int nIndex) {
  (void)nIndex;
  return (void*)(uintptr_t)0x80000014u;  // BLACK_BRUSH stock handle
}

// ---- Dialogs & MessageBox ----
// DialogBoxParamW used to throw the template away, so an engine's own fatal
// message (Unity's "Failed to initialize Direct3D", UE's "LowLevelFatalError")
// never reached the log. These helpers read the DLGTEMPLATE the guest built and
// name its caption and item text before the API returns IDCANCEL.
static u16 rd16le(const u8* p) { return (u16)(p[0] | ((u16)p[1] << 8)); }
static u32 rd32le(const u8* p) {
  return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}
static std::string u16_ascii(const u16* s, size_t max_chars) {
  std::string out;
  if (!s) return out;
  for (size_t i = 0; i < max_chars && s[i]; ++i) {
    const u16 c = s[i];
    out.push_back(c < 0x20 ? ' ' : (c < 0x80 ? (char)c : '?'));
  }
  return out;
}
// One variable-length template string: 0x0000 = empty, 0xFFFF = ordinal in the
// next word, otherwise a NUL-terminated UTF-16 string.
static std::string dlg_field(const u8*& p, const u8* end) {
  std::string out;
  if (p + 2 > end) { p = end; return out; }
  const u16 first = rd16le(p);
  if (first == 0) { p += 2; return out; }
  if (first == 0xFFFF) {
    p += (p + 4 <= end) ? 4 : 2;
    return "<ordinal>";
  }
  while (p + 2 <= end) {
    const u16 c = rd16le(p);
    p += 2;
    if (!c) break;
    out.push_back(c < 0x20 ? ' ' : (c < 0x80 ? (char)c : '?'));
  }
  return out;
}
static void dlg_align(const u8* base, const u8*& p, const u8* end) {
  p += (size_t)(4 - ((size_t)(p - base) & 3)) & 3;
  if (p > end) p = end;
}
static void log_dialog_template(const void* tmpl, const char* api) {
  const u8* base = (const u8*)tmpl;
  if (!base) {
    char line[160];
    snprintf(line, sizeof(line), "%s -> -1 (null template; no dialog host)", api);
    LOG(line);
    return;
  }
  const u8* end = base + (64u * 1024u);  // guard against a runaway walk
  const u32 style = rd32le(base);
  const u32 exstyle = rd32le(base + 4);
  const u16 cdit = rd16le(base + 8);
  const i16 x = (i16)rd16le(base + 10), y = (i16)rd16le(base + 12);
  const i16 cx = (i16)rd16le(base + 14), cy = (i16)rd16le(base + 16);
  const u8* p = base + 18;
  const std::string menu = dlg_field(p, end);
  const std::string cls = dlg_field(p, end);
  const std::string title = dlg_field(p, end);
  char head[640];
  snprintf(head, sizeof(head),
           "%s [%s] class=%s menu=%s items=%u style=0x%08x exstyle=0x%08x "
           "size=%dx%d@%d,%d",
           api, title.empty() ? "<no caption>" : title.c_str(),
           cls.empty() ? "default" : cls.c_str(),
           menu.empty() ? "none" : menu.c_str(), (unsigned)cdit, style, exstyle,
           (int)cx, (int)cy, (int)x, (int)y);
  LOG(head);
  for (u16 i = 0; i < cdit && i < 32 && p + 18 <= end; ++i) {
    const u32 istyle = rd32le(p);
    const u16 iid = rd16le(p + 16);
    p += 18;
    const std::string icls = dlg_field(p, end);
    const std::string itext = dlg_field(p, end);
    u16 extra = 0;
    if (p + 2 <= end) { extra = rd16le(p); p += 2; }
    p += (p + extra <= end) ? extra : (size_t)(end - p);
    dlg_align(base, p, end);
    if (itext.empty()) continue;  // a control with no text has nothing to name
    char line[640];
    snprintf(line, sizeof(line), "%s item #%u (%s, style=0x%08x): %s", api,
             (unsigned)iid, icls.empty() ? "default class" : icls.c_str(),
             istyle, itext.c_str());
    LOG(line);
  }
  char tail[192];
  snprintf(tail, sizeof(tail),
           "%s -> -1 (no dialog host: the text above is the game's own "
           "message, not drawn)",
           api);
  LOG(tail);
}

int TRT_STDCALL trt_MessageBoxW(void* parent, const u16* text, const u16* cap,
                                u32 type) {
  (void)parent; (void)type;
  char t[128] = {}, c[64] = {};
  size_t i = 0;
  for (; text && text[i] && i < sizeof(t) - 1; ++i) t[i] = (char)text[i];
  for (i = 0; cap && cap[i] && i < sizeof(c) - 1; ++i) c[i] = (char)cap[i];
  char line[256];
  snprintf(line, sizeof(line), "user32: MessageBoxW [%s] %s -> ID_OK "
           "(no modal UI on console)", c, t);
  LOG(line);
  return 1;
}
int TRT_STDCALL trt_MessageBoxA(void* parent, const char* text, const char* cap,
                                u32 type) {
  char line[256];
  snprintf(line, sizeof(line), "user32: MessageBoxA [%s] %s -> ID_OK "
           "(no modal UI on console)", cap ? cap : "", text ? text : "");
  LOG(line);
  (void)parent; (void)type;
  return 1;
}
int TRT_STDCALL trt_MessageBoxExW(void* hWnd, const u16* lpText,
                                  const u16* lpCaption, u32 uType,
                                  u16 wLanguageId) {
  (void)wLanguageId;
  return trt_MessageBoxW(hWnd, lpText, lpCaption, uType);
}
int TRT_STDCALL trt_MessageBoxExA(void* hWnd, const char* lpText,
                                  const char* lpCaption, u32 uType,
                                  u16 wLanguageId) {
  (void)wLanguageId;
  return trt_MessageBoxA(hWnd, lpText, lpCaption, uType);
}
int TRT_STDCALL trt_MessageBoxIndirectW(const void* lpmbp) {
  if (!lpmbp) return 1;
  const u8* b = (const u8*)lpmbp;
  const u32 cb = rd32le(b);
  // MSGBOXPARAMSW field order. The pointers are guest-width, and cbSize tells
  // which layout the guest built: a PE32 guest's struct is 40 bytes, a PE64
  // guest's is 80.
  const size_t pw = (cb && cb < 56) ? 4 : 8;
  const size_t off = (pw == 8) ? 8 : 4;  // after cbSize + alignment
  auto rd_ptr = [&](size_t o) -> const void* {
    if (pw == 8) {
      u64 v = 0;
      memcpy(&v, b + o, 8);
      return (const void*)(uintptr_t)v;
    }
    u32 v = 0;
    memcpy(&v, b + o, 4);
    return (const void*)(uintptr_t)v;
  };
  const u16* text = (const u16*)rd_ptr(off + 2 * pw);
  const u16* cap = (const u16*)rd_ptr(off + 3 * pw);
  const u32 style = rd32le(b + off + 4 * pw);
  char line[640];
  snprintf(line, sizeof(line),
           "user32: MessageBoxIndirectW [%s] %s (style=0x%08x) -> ID_OK "
           "(no modal UI on console)",
           u16_ascii(cap, 80).c_str(), u16_ascii(text, 400).c_str(), style);
  LOG(line);
  return 1;
}
int TRT_STDCALL trt_MessageBoxIndirectA(const void* lpmbp) {
  if (!lpmbp) return 1;
  const u8* b = (const u8*)lpmbp;
  const u32 cb = rd32le(b);
  const size_t pw = (cb && cb < 56) ? 4 : 8;
  const size_t off = (pw == 8) ? 8 : 4;
  auto rd_ptr = [&](size_t o) -> const void* {
    if (pw == 8) {
      u64 v = 0;
      memcpy(&v, b + o, 8);
      return (const void*)(uintptr_t)v;
    }
    u32 v = 0;
    memcpy(&v, b + o, 4);
    return (const void*)(uintptr_t)v;
  };
  const char* text = (const char*)rd_ptr(off + 2 * pw);
  const char* cap = (const char*)rd_ptr(off + 3 * pw);
  const u32 style = rd32le(b + off + 4 * pw);
  char line[640];
  snprintf(line, sizeof(line),
           "user32: MessageBoxIndirectA [%s] %s (style=0x%08x) -> ID_OK "
           "(no modal UI on console)",
           cap ? cap : "", text ? text : "", style);
  LOG(line);
  return 1;
}

extern "C" int trt_user32_icon_free(void* hicon);
int TRT_STDCALL trt_DestroyIcon(void* icon) {
  if (!icon) return 0;
  return trt_user32_icon_free(icon) ? 1 : 1;  // stock icons remain valid no-op, dynamic icons freed
}

int TRT_STDCALL trt_DrawTextW(void* hdc, u16* text, int count, void* rect,
                              u32 format) {
  if (!hdc || !text || !rect) return 0;
  if (count < 0) {  // -1 = NUL-terminated
    count = 0;
    while (text[count]) ++count;
  }
  return trt_gdi_draw_text(hdc, text, count, rect, format);
}
int TRT_STDCALL trt_DrawTextA(void* hdc, const char* text, int count,
                              void* rect, u32 format) {
  if (!hdc || !text || !rect) return 0;
  if (count < 0) {
    count = 0;
    while (text[count]) ++count;
  }
  if (count > 8192) count = 8192;
  std::vector<u16> wide((size_t)count + 1);
  for (int i = 0; i < count; ++i) wide[(size_t)i] = (u16)(u8)text[i];
  return trt_gdi_draw_text(hdc, wide.data(), count, rect, format);
}
int TRT_STDCALL trt_DrawFocusRect(void* dc, const i32* r) {
  return r && trt_user32_dc_is_valid(dc) && trt_raster::focus_frame(dc, r[0], r[1], r[2], r[3]);
}
int TRT_STDCALL trt_DrawEdge(void* dc, i32* rect, u32 edge, u32 flags) {
  if (!rect || !trt_user32_dc_is_valid(dc)) return 0;
  // Rectangular BDR_OUTER / BDR_INNER bevels. Diagonal and soft styles
  // need distinct raster rules and must not be reported as drawn.
  if (!edge || edge > 15 || (edge & 3) == 3 || (edge & 12) == 12 ||
      !(flags & 15) || (flags & ~0xe80fu)) { trt_SetLastError(50); return 0; }
  i32 l=rect[0], t=rect[1], r=rect[2], b=rect[3];
  if (l >= r || t >= b) return 0;
  for (int pass=0; pass<2; ++pass) {
    const u32 kind = (edge >> (2*pass)) & 3;
    if (!kind || l >= r || t >= b) continue;
    u32 light = pass ? 0xc8d0d4 : 0xffffff;
    u32 dark = pass ? 0x808080 : 0x404040;
    if (flags & 0x8000) light = dark = 0;
    else if (flags & 0x4000) light = dark = 0x808080;
    const u32 top = kind==1 ? light : dark, bottom = kind==1 ? dark : light;
    if (flags & 1) trt_raster::fill(dc,l,t,l+1,b,top);
    if (flags & 2) trt_raster::fill(dc,l,t,r,t+1,top);
    if (flags & 4) trt_raster::fill(dc,r-1,t,r,b,bottom);
    if (flags & 8) trt_raster::fill(dc,l,b-1,r,b,bottom);
    l += !!(flags&1); t += !!(flags&2); r -= !!(flags&4); b -= !!(flags&8);
  }
  if ((flags & 0x800) && l < r && t < b)
    trt_raster::fill(dc,l,t,r,b,(flags & 0x8000) ? 0xffffff : 0xc8d0d4);
  if (flags & 0x2000) { rect[0]=l; rect[1]=t; rect[2]=r; rect[3]=b; }
  return 1;
}
struct text_params { u32 size; i32 tab, left, right; u32 drawn; };
extern "C" int TRT_STDCALL trt_MultiByteToWideChar(u32,u32,const char*,int,u16*,int);
static int draw_extended(void* dc, const void* text, i32 count, i32* rect,
                         u32 flags, text_params* params, bool wide) {
  if (!rect || !text || count < -1 || count > 32767 ||
      (params && params->size != sizeof(text_params))) {
    trt_SetLastError(87); return 0;
  }
  if (flags & ~0xc7fu) { trt_SetLastError(50); return 0; }
  const int left = params ? params->left : 0, right = params ? params->right : 0;
  if (left < 0 || right < 0 || left > 32767 || right > 32767) return 0;
  for (int i=0; i<4; ++i) if (rect[i] < -1000000 || rect[i] > 1000000) return 0;
  i32 rc[4] = {rect[0]+left,rect[1],rect[2]-right,rect[3]};
  if (count == -1) {
    count = 0;
    while (count < 32767 && (wide ? ((const u16*)text)[count] : ((const char*)text)[count])) ++count;
    if (count == 32767) return 0;
  }
  std::vector<u16> tmp;
  if (!wide) {
    tmp.resize(count + 1);
    if (count && trt_MultiByteToWideChar(0,0,(const char*)text,count,tmp.data(),count) != count) return 0;
    text = tmp.data();
  }
  const int height = trt_gdi_draw_text(dc,(const u16*)text,count,rc,flags);
  if (height > 0) {
    if (params) params->drawn = (u32)count;
    if (flags & 0x400) { rect[2]=rc[2]+right; rect[3]=rc[3]; }
  }
  return height;
}
int TRT_STDCALL trt_DrawTextExA(void* dc, char* s, int n, i32* r, u32 f, text_params* p) {
  return draw_extended(dc,s,n,r,f,p,false);
}
int TRT_STDCALL trt_DrawTextExW(void* dc, u16* s, int n, i32* r, u32 f, text_params* p) {
  return draw_extended(dc,s,n,r,f,p,true);
}

u32 TRT_STDCALL trt_GetDialogBaseUnits(void) {
  return (16u << 16) | 8u;
}
// The sandbox has no modal desktop dialog loop. Do not report an OK click.
void* TRT_STDCALL trt_DialogBoxIndirectParamA(void*,const void* tmpl,void*,void*,i64) {
  trt_SetLastError(tmpl ? 50 : 87);
  return (void*)(intptr_t)-1;
}
int TRT_STDCALL trt_OemToCharA(const char* src,char* dest) {
  if (!src || !dest) { trt_SetLastError(87); return 0; }
  // Guest OEM 437 -> ANSI 1252. Unrepresentable glyphs use the ANSI fallback.
  static constexpr u8 high[] = {199,252,233,226,228,224,229,231,234,235,232,239,238,236,196,197,201,230,198,244,246,242,251,249,255,214,220,162,163,165,63,131,225,237,243,250,241,209,170,186,191,63,172,189,188,161,171,187,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,63,223,63,63,63,63,181,63,63,63,63,63,63,63,63,63,63,177,63,63,63,63,247,63,176,63,183,63,63,178,63,160};
  for (;;) {
    u8 ch=(u8)*src++;
    *dest++=(char)(ch<128 ? ch : high[ch-128]);
    if (!ch) return 1;
  }
}
extern "C" int TRT_GUEST_ABI trt_GetTextExtentPoint32W(void*,const u16*,int,void*);
u32 TRT_STDCALL trt_GetTabbedTextExtentW(void* dc,const u16* s,int n,int tabs,const int* stops) {
  if (!s || n<0 || n>32767 || tabs<0 || tabs>4096 || (tabs && !stops) ||
      !trt_user32_dc_is_valid(dc)) return 0;
  i32 size[2]={};
  const u16 space=32;
  if (!trt_GetTextExtentPoint32W(dc,&space,1,size)) return 0;
  const i64 step=tabs==1 ? stops[0] : 8*size[0];
  if (step<=0) return 0;
  i64 x=0;
  int tab=0,start=0;
  for (int i=0; i<=n; ++i) {
    if (i<n && s[i]!=9) continue;
    if (i>start) {
      if (!trt_GetTextExtentPoint32W(dc,s+start,i-start,size)) return 0;
      x+=size[0];
    }
    if (i<n) {
      if (tabs>1) while (tab<tabs && stops[tab]<=x) ++tab;
      x=(tabs>1 && tab<tabs) ? stops[tab++] : (x/step+1)*step;
    }
    start=i+1;
  }
  return (u32(x)&0xffffu)|(u32(size[1])<<16);
}
extern "C" i16 TRT_STDCALL trt_GetKeyState(int);
int TRT_STDCALL trt_TranslateMDISysAccel(void* client,const void* msg) {
  if (!client || !msg) return 0;
  const auto* words=(const u32*)msg;
  if (words[2]!=0x100 || !(trt_GetKeyState(17)&0x8000) || (trt_GetKeyState(18)&0x8000))
    return 0;
  if (words[4]!=9 && words[4]!=0x75) return 0;
  return trt_PostMessageW(client,0x224,0,(trt_GetKeyState(16)&0x8000)!=0); // WM_MDINEXT
}
void* TRT_STDCALL trt_DialogBoxIndirectParamW(void* inst, const void* tmpl,
                                              void* parent, void* proc,
                                              i64 init) {
  (void)inst; (void)parent; (void)proc; (void)init;
  log_dialog_template(tmpl, "user32: DialogBoxIndirectParamW");
  return (void*)(uintptr_t)-1;
}
void* TRT_STDCALL trt_DialogBoxParamW(void* inst, const u16* tmpl, void* parent,
                                      void* proc, i64 init) {
  (void)inst; (void)parent; (void)proc; (void)init;
  const uintptr_t v = (uintptr_t)tmpl;
  if (v <= 0xFFFF) {
    // A template from the exe's own resources: the id is all we can name
    // without walking the resource section.
    char line[160];
    snprintf(line, sizeof(line),
             "user32: DialogBoxParamW -> -1 (template resource #%u; no dialog "
             "host)",
             (unsigned)v);
    LOG(line);
  } else {
    log_dialog_template(tmpl, "user32: DialogBoxParamW");
  }
  return (void*)(uintptr_t)-1;
}
int TRT_STDCALL trt_SetDlgItemTextW(void* hDlg, int nIDDlgItem, const u16* lpString) {
  (void)hDlg; (void)nIDDlgItem; (void)lpString;
  return 1;
}
int TRT_STDCALL trt_SetDlgItemTextA(void* hDlg, int nIDDlgItem, const char* lpString) {
  (void)hDlg; (void)nIDDlgItem; (void)lpString;
  return 1;
}
u32 TRT_STDCALL trt_GetDlgItemTextW(void* hDlg, int nIDDlgItem, u16* lpString, int cchMax) {
  (void)hDlg; (void)nIDDlgItem;
  if (lpString && cchMax > 0) lpString[0] = 0;
  return 0;
}
u32 TRT_STDCALL trt_GetDlgItemTextA(void* hDlg, int nIDDlgItem, char* lpString, int cchMax) {
  (void)hDlg; (void)nIDDlgItem;
  if (lpString && cchMax > 0) lpString[0] = 0;
  return 0;
}
int TRT_STDCALL trt_CheckDlgButton(void* hDlg, int nIDButton, u32 uCheck) {
  (void)hDlg; (void)nIDButton; (void)uCheck;
  return 1;
}
u32 TRT_STDCALL trt_IsDlgButtonChecked(void* hDlg, int nIDButton) {
  (void)hDlg; (void)nIDButton;
  return 0;
}
i64 TRT_STDCALL trt_SendDlgItemMessageW(void* hDlg, int nIDDlgItem, u32 Msg,
                                        u64 wParam, i64 lParam) {
  (void)hDlg; (void)nIDDlgItem; (void)Msg; (void)wParam; (void)lParam;
  return 0;
}
int TRT_STDCALL trt_IsDialogMessageW(void* hDlg, void* lpMsg) {
  (void)hDlg; (void)lpMsg;
  return 0;
}
int TRT_STDCALL trt_IsDialogMessageA(void* hDlg, void* lpMsg) {
  (void)hDlg; (void)lpMsg;
  return 0;
}

int TRT_STDCALL trt_ShutdownBlockReasonCreate(u64 hwnd, const u16* reason) {
  (void)hwnd; (void)reason;
  return 1;
}
int TRT_STDCALL trt_ShutdownBlockReasonDestroy(u64 hwnd) {
  (void)hwnd;
  return 1;
}

// ---- Char / String helpers ----
u16* TRT_STDCALL trt_CharUpperW(u16* lpsz) {
  if (((uintptr_t)lpsz >> 16) == 0) {
    u16 c = (u16)(uintptr_t)lpsz;
    if (c >= 'a' && c <= 'z') c = (u16)(c - 'a' + 'A');
    return (u16*)(uintptr_t)c;
  }
  for (u16* p = lpsz; *p; ++p)
    if (*p >= 'a' && *p <= 'z') *p = (u16)(*p - 'a' + 'A');
  return lpsz;
}
char* TRT_STDCALL trt_CharUpperA(char* lpsz) {
  if (((uintptr_t)lpsz >> 16) == 0) {
    u8 c = (u8)(uintptr_t)lpsz;
    if (c >= 'a' && c <= 'z') c = (u8)(c - 'a' + 'A');
    return (char*)(uintptr_t)c;
  }
  for (char* p = lpsz; *p; ++p)
    if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 'a' + 'A');
  return lpsz;
}
u32 TRT_STDCALL trt_CharUpperBuffW(u16* lpsz, u32 cchLength) {
  if (!lpsz) return 0;
  for (u32 i = 0; i < cchLength; ++i)
    if (lpsz[i] >= 'a' && lpsz[i] <= 'z') lpsz[i] = (u16)(lpsz[i] - 'a' + 'A');
  return cchLength;
}
u32 TRT_STDCALL trt_CharUpperBuffA(char* lpsz, u32 cchLength) {
  if (!lpsz) return 0;
  for (u32 i = 0; i < cchLength; ++i)
    if (lpsz[i] >= 'a' && lpsz[i] <= 'z') lpsz[i] = (char)(lpsz[i] - 'a' + 'A');
  return cchLength;
}
u16* TRT_STDCALL trt_CharLowerW(u16* lpsz) {
  if (((uintptr_t)lpsz >> 16) == 0) {
    u16 c = (u16)(uintptr_t)lpsz;
    if (c >= 'A' && c <= 'Z') c = (u16)(c - 'A' + 'a');
    return (u16*)(uintptr_t)c;
  }
  for (u16* p = lpsz; *p; ++p)
    if (*p >= 'A' && *p <= 'Z') *p = (u16)(*p - 'A' + 'a');
  return lpsz;
}
char* TRT_STDCALL trt_CharLowerA(char* lpsz) {
  if (((uintptr_t)lpsz >> 16) == 0) {
    u8 c = (u8)(uintptr_t)lpsz;
    if (c >= 'A' && c <= 'Z') c = (u8)(c - 'A' + 'a');
    return (char*)(uintptr_t)c;
  }
  for (char* p = lpsz; *p; ++p)
    if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
  return lpsz;
}
u32 TRT_STDCALL trt_CharLowerBuffW(u16* lpsz, u32 cchLength) {
  if (!lpsz) return 0;
  for (u32 i = 0; i < cchLength; ++i)
    if (lpsz[i] >= 'A' && lpsz[i] <= 'Z') lpsz[i] = (u16)(lpsz[i] - 'A' + 'a');
  return cchLength;
}
u32 TRT_STDCALL trt_CharLowerBuffA(char* lpsz, u32 cchLength) {
  if (!lpsz) return 0;
  for (u32 i = 0; i < cchLength; ++i)
    if (lpsz[i] >= 'A' && lpsz[i] <= 'Z') lpsz[i] = (char)(lpsz[i] - 'A' + 'a');
  return cchLength;
}
u16* TRT_STDCALL trt_CharNextW(const u16* lpsz) {
  if (!lpsz) return nullptr;
  return (u16*)(*lpsz ? lpsz + 1 : lpsz);
}
char* TRT_STDCALL trt_CharNextA(const char* lpsz) {
  if (!lpsz) return nullptr;
  return (char*)(*lpsz ? lpsz + 1 : lpsz);
}
u16* TRT_STDCALL trt_CharPrevW(const u16* lpszStart, const u16* lpszCurrent) {
  if (!lpszStart || !lpszCurrent) return nullptr;
  return (u16*)(lpszCurrent > lpszStart ? lpszCurrent - 1 : lpszStart);
}
char* TRT_STDCALL trt_CharPrevA(const char* lpszStart, const char* lpszCurrent) {
  if (!lpszStart || !lpszCurrent) return nullptr;
  return (char*)(lpszCurrent > lpszStart ? lpszCurrent - 1 : lpszStart);
}
int TRT_STDCALL trt_IsCharAlphaW(u16 ch) {
  return ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) ? 1 : 0;
}
int TRT_STDCALL trt_IsCharAlphaNumericW(u16 ch) {
  return (trt_IsCharAlphaW(ch) || (ch >= '0' && ch <= '9')) ? 1 : 0;
}
// ---- wsprintf (H4): real MSVC-compatible formatting ----
// Wine (dlls/user32/wsprintf.c): wsprintf/wvsprintf format into a 1024-char
// buffer and return 1024 on truncation. The narrow path reuses the shared
// CRT format core; the wide path is a compact local formatter (the CRT wide
// core is a template internal to bridge_msvcrt.cpp and cannot be linked).
namespace {
// Reader over Win64 vararg slots (wvsprintf's va_list is a char* pointing
// at stacked 64-bit slots, exactly like the CRT _vsnprintf bridge).
struct ws_slots_ctx {
  const u64* va;
  size_t idx;
};
u64 ws_slots_next_u64(void* user, bool /*is_64*/) {
  auto* ctx = static_cast<ws_slots_ctx*>(user);
  return ctx->va ? ctx->va[ctx->idx++] : 0;
}
u64 ws_slots_next_f64(void* user) {
  auto* ctx = static_cast<ws_slots_ctx*>(user);
  return ctx->va ? ctx->va[ctx->idx++] : 0;
}
// Reader over a live __builtin_ms_va_list (wsprintf's own ...).
struct ws_msva_ctx {
  __builtin_ms_va_list* ap;
};
u64 ws_msva_next_u64(void* user, bool /*is_64*/) {
  auto* ctx = static_cast<ws_msva_ctx*>(user);
  return va_arg(*ctx->ap, u64);
}
u64 ws_msva_next_f64(void* user) {
  auto* ctx = static_cast<ws_msva_ctx*>(user);
  double d = va_arg(*ctx->ap, double);
  u64 bits;
  memcpy(&bits, &d, sizeof(bits));
  return bits;
}
const char* ws_identity_cstr(void*, u64 v) {
  return (const char*)(uintptr_t)v;
}
const u16* ws_identity_wstr(void*, u64 v) {
  return (const u16*)(uintptr_t)v;
}

// Wide formatter: %d %i %u %x %X %o %c %C %s %S %p %%, width, precision,
// -, +, space, 0, # flags, h/l/ll length modifiers. (Windows long is
// 32-bit: %ld reads a 32-bit slot; %lld reads 64-bit.) Args come from a
// next_u64 callback returning the next 64-bit vararg slot (a template
// cannot live inside this file's extern "C" block, so the reader is a
// plain function pointer + context). Returns the would-be length
// (snprintf-style); the caller clamps to 1024.
int ws_wformat_impl(u16* out, size_t cap, const u16* wfmt,
                    u64 (*next_u64)(void*, bool), void* ctx) {
  size_t pos = 0;  // would-be length
  auto putc_w = [&](u16 c) {
    if (out && pos + 1 < cap) out[pos] = c;
    ++pos;
  };
  auto puts_w = [&](const u16* s, size_t n) {
    if (!s) {
      static const u16 nullw[] = {u'(', u'n', u'u', u'l', u'l', u')', 0};
      s = nullw;
      n = 6;
    }
    for (size_t i = 0; i < n && s[i]; ++i) putc_w(s[i]);
  };
  auto puts_a = [&](const char* s, size_t n) {
    if (!s) {
      static const char nulla[] = "(null)";
      s = nulla;
      n = 6;
    }
    for (size_t i = 0; i < n && s[i]; ++i) putc_w((u16)(u8)s[i]);
  };
  // Format an unsigned value into tmp (reversed), returns digit count.
  auto utoa = [&](u64 v, unsigned base, bool upper, u16* tmp) {
    static const char digits_l[] = "0123456789abcdef";
    static const char digits_u[] = "0123456789ABCDEF";
    const char* digits = upper ? digits_u : digits_l;
    size_t n = 0;
    if (v == 0) tmp[n++] = u'0';
    while (v) {
      tmp[n++] = (u16)(u8)digits[v % base];
      v /= base;
    }
    return n;  // digits are reversed in tmp
  };
  auto emit_num = [&](bool neg, u64 mag, unsigned base, bool upper,
                      int width, int prec, bool flag_minus, bool flag_plus,
                      bool flag_space, bool flag_zero, u16 prefix2) {
    // prefix2: second char of a 0x/0X/0 prefix ('x', 'X', '0', or 0).
    u16 digits[32];
    size_t nd = utoa(mag, base, upper, digits);
    // Precision: minimum digit count (zero-pad). A precision of 0 with
    // value 0 prints nothing (MSVC behaviour).
    size_t zeros = 0;
    if (prec >= 0) {
      if (prec == 0 && mag == 0) nd = 0;
      else if ((size_t)prec > nd) zeros = (size_t)prec - nd;
    }
    const size_t sign_len = neg ? 1 : (flag_plus || flag_space) ? 1 : 0;
    const size_t prefix_len = prefix2 ? (prefix2 == u'0' ? 1 : 2) : 0;
    const size_t num_len = sign_len + prefix_len + zeros + nd;
    const bool pad_zero = flag_zero && !flag_minus && prec < 0;
    size_t pad = 0;
    if (width > 0 && (size_t)width > num_len) pad = (size_t)width - num_len;
    if (!flag_minus && !pad_zero)
      for (size_t i = 0; i < pad; ++i) putc_w(u' ');
    if (neg) putc_w(u'-');
    else if (flag_plus) putc_w(u'+');
    else if (flag_space) putc_w(u' ');
    if (prefix_len == 2) {
      putc_w(u'0');
      putc_w(prefix2);
    } else if (prefix_len == 1) {
      putc_w(u'0');
    }
    if (!flag_minus && pad_zero)
      for (size_t i = 0; i < pad; ++i) putc_w(u'0');
    for (size_t i = 0; i < zeros; ++i) putc_w(u'0');
    for (size_t i = nd; i > 0; --i) putc_w(digits[i - 1]);
    if (flag_minus)
      for (size_t i = 0; i < pad; ++i) putc_w(u' ');
  };
  for (const u16* p = wfmt; p && *p; ++p) {
    if (*p != u'%') {
      putc_w(*p);
      continue;
    }
    ++p;
    if (*p == u'%') {
      putc_w(u'%');
      continue;
    }
    bool flag_minus = false, flag_plus = false, flag_space = false;
    bool flag_zero = false, flag_hash = false;
    bool more = true;
    while (more) {
      switch (*p) {
        case u'-': flag_minus = true; ++p; break;
        case u'+': flag_plus = true; ++p; break;
        case u' ': flag_space = true; ++p; break;
        case u'0': flag_zero = true; ++p; break;
        case u'#': flag_hash = true; ++p; break;
        default: more = false; break;
      }
    }
    int width = 0;
    bool width_star = false;
    if (*p == u'*') {
      width_star = true;
      ++p;
    } else {
      while (*p >= u'0' && *p <= u'9') {
        width = width * 10 + (*p - u'0');
        ++p;
      }
    }
    int prec = -1;
    if (*p == u'.') {
      ++p;
      prec = 0;
      if (*p == u'*') {
        prec = (int)next_u64(ctx, false);
        ++p;
      } else {
        while (*p >= u'0' && *p <= u'9') {
          prec = prec * 10 + (*p - u'0');
          ++p;
        }
      }
    }
    int length = 0;  // 0 none, 1 h, 2 l, 3 ll, 4 w
    if (*p == u'h') {
      length = 1;
      ++p;
      if (*p == u'h') ++p;
    } else if (*p == u'l') {
      length = 2;
      ++p;
      if (*p == u'l') {
        length = 3;
        ++p;
      }
    } else if (*p == u'w') {
      length = 4;
      ++p;
    } else if (*p == u'I') {
      ++p;
      if (p[0] == u'6' && p[1] == u'4') {
        length = 3;
        p += 2;
      } else if (p[0] == u'3' && p[1] == u'2') {
        length = 2;
        p += 2;
      }
    }
    if (width_star) {
      const int w = (int)(i32)(u32)next_u64(ctx, false);
      if (w < 0) {
        flag_minus = true;
        width = -w;
      } else {
        width = w;
      }
    }
    const u16 spec = *p;
    const u64 arg = (spec == 0) ? 0 : next_u64(ctx, false);
    switch (spec) {
      case u'd':
      case u'i': {
        const i64 v = (length == 3)
                          ? (i64)arg
                          : (i64)(i32)(u32)arg;
        emit_num(v < 0, v < 0 ? (u64)(-v) : (u64)v, 10, false, width, prec,
                 flag_minus, flag_plus, flag_space, flag_zero, 0);
        break;
      }
      case u'u': {
        const u64 v = (length == 3) ? arg : (u64)(u32)arg;
        emit_num(false, v, 10, false, width, prec, flag_minus, flag_plus,
                 flag_space, flag_zero, 0);
        break;
      }
      case u'x':
      case u'X': {
        const u64 v = (length == 3) ? arg : (u64)(u32)arg;
        emit_num(false, v, 16, spec == u'X', width, prec, flag_minus,
                 flag_plus, flag_space, flag_zero,
                 (flag_hash && v != 0) ? spec : (u16)0);
        break;
      }
      case u'o': {
        const u64 v = (length == 3) ? arg : (u64)(u32)arg;
        emit_num(false, v, 8, false, width, prec, flag_minus, flag_plus,
                 flag_space, flag_zero,
                 (flag_hash && v != 0) ? u'0' : (u16)0);
        break;
      }
      case u'c': {
        const u16 c = (u16)(arg & 0xFFFFu);
        if (!flag_minus)
          for (int i = 1; i < width; ++i) putc_w(u' ');
        putc_w(c);
        if (flag_minus)
          for (int i = 1; i < width; ++i) putc_w(u' ');
        break;
      }
      case u'C': {
        const u16 c = (u16)(u8)(arg & 0xFFu);
        if (!flag_minus)
          for (int i = 1; i < width; ++i) putc_w(u' ');
        putc_w(c);
        if (flag_minus)
          for (int i = 1; i < width; ++i) putc_w(u' ');
        break;
      }
      case u's': {
        const u16* s = (const u16*)(uintptr_t)arg;
        size_t len = 0;
        if (s)
          while (s[len]) ++len;
        if (prec >= 0 && len > (size_t)prec) len = (size_t)prec;
        if (!flag_minus)
          for (size_t i = len; (int)i < width; ++i) putc_w(u' ');
        puts_w(s, len);
        if (flag_minus)
          for (size_t i = len; (int)i < width; ++i) putc_w(u' ');
        break;
      }
      case u'S': {
        const char* s = (const char*)(uintptr_t)arg;
        size_t len = 0;
        if (s)
          while (s[len]) ++len;
        if (prec >= 0 && len > (size_t)prec) len = (size_t)prec;
        if (!flag_minus)
          for (size_t i = len; (int)i < width; ++i) putc_w(u' ');
        puts_a(s, len);
        if (flag_minus)
          for (size_t i = len; (int)i < width; ++i) putc_w(u' ');
        break;
      }
      case u'p': {
        putc_w(u'0');
        putc_w(u'x');
        u16 digits[32];
        size_t nd = utoa(arg, 16, false, digits);
        for (size_t i = nd; i > 0; --i) putc_w(digits[i - 1]);
        break;
      }
      case 0:
        --p;  // trailing '%' with nothing after it: stop
        break;
      default:
        // Unknown specifier: emit it literally so the output stays
        // visible instead of silently dropping the argument.
        putc_w(u'%');
        putc_w(spec);
        break;
    }
  }
  if (out && cap > 0) out[pos < cap ? pos : cap - 1] = 0;
  return (int)pos;
}
}  // namespace

int TRT_STDCALL trt_wsprintfA(char* out, const char* fmt, ...) {
  if (!out || !fmt) return 0;
  __builtin_ms_va_list ap;
  __builtin_ms_va_start(ap, fmt);
  ws_msva_ctx ctx{&ap};
  const trt_crt_va_reader rd{&ctx, true, &ws_msva_next_u64,
                             &ws_msva_next_f64, &ws_identity_cstr,
                             &ws_identity_wstr};
  const int n = trt_crt_format_va(out, 1025, fmt, true, &rd);
  __builtin_ms_va_end(ap);
  if (n < 0) return 0;
  return n > 1024 ? 1024 : n;
}
int TRT_STDCALL trt_wsprintfW(u16* out, const u16* fmt, ...) {
  if (!out || !fmt) return 0;
  __builtin_ms_va_list ap;
  __builtin_ms_va_start(ap, fmt);
  ws_msva_ctx ctx{&ap};
  const int n = ws_wformat_impl(out, 1025, fmt, &ws_msva_next_u64, &ctx);
  __builtin_ms_va_end(ap);
  if (n < 0) return 0;
  return n > 1024 ? 1024 : n;
}
int TRT_STDCALL trt_wvsprintfA(char* out, const char* fmt, void* arglist) {
  if (!out || !fmt) return 0;
  ws_slots_ctx ctx{(const u64*)arglist, 0};
  const trt_crt_va_reader rd{&ctx, true, &ws_slots_next_u64,
                             &ws_slots_next_f64, &ws_identity_cstr,
                             &ws_identity_wstr};
  const int n = trt_crt_format_va(out, 1025, fmt, true, &rd);
  if (n < 0) return 0;
  return n > 1024 ? 1024 : n;
}
int TRT_STDCALL trt_wvsprintfW(u16* out, const u16* fmt, void* arglist) {
  if (!out || !fmt) return 0;
  ws_slots_ctx ctx{(const u64*)arglist, 0};
  const int n = ws_wformat_impl(out, 1025, fmt, &ws_slots_next_u64, &ctx);
  if (n < 0) return 0;
  return n > 1024 ? 1024 : n;
}

// ---- Hooks & HotKeys ----
int TRT_STDCALL trt_RegisterHotKey(void* hWnd, int id, u32 fsModifiers, u32 vk) {
  (void)hWnd; (void)id; (void)fsModifiers; (void)vk;
  return 1;
}
int TRT_STDCALL trt_UnregisterHotKey(void* hWnd, int id) {
  (void)hWnd; (void)id;
  return 1;
}
void* TRT_STDCALL trt_SetWindowsHookExW(int idHook, void* lpfn, void* hmod, u32 dwThreadId) {
  (void)idHook; (void)lpfn; (void)hmod; (void)dwThreadId;
  return (void*)(uintptr_t)0x000A0001ULL;
}
void* TRT_STDCALL trt_SetWindowsHookExA(int idHook, void* lpfn, void* hmod, u32 dwThreadId) {
  (void)idHook; (void)lpfn; (void)hmod; (void)dwThreadId;
  return (void*)(uintptr_t)0x000A0001ULL;
}
int TRT_STDCALL trt_UnhookWindowsHookEx(void* hhk) { (void)hhk; return 1; }
i64 TRT_STDCALL trt_CallNextHookEx(void* hhk, int nCode, u64 wParam, i64 lParam) {
  (void)hhk; (void)nCode; (void)wParam; (void)lParam;
  return 0;
}
void* TRT_STDCALL trt_SetWinEventHook(u32 eventMin, u32 eventMax, void* hmodWinEventProc,
                                      void* pfnWinEventProc, u32 idProcess, u32 idThread,
                                      u32 dwFlags) {
  (void)eventMin; (void)eventMax; (void)hmodWinEventProc; (void)pfnWinEventProc;
  (void)idProcess; (void)idThread; (void)dwFlags;
  return (void*)(uintptr_t)0x000A0002ULL;
}
int TRT_STDCALL trt_UnhookWinEvent(void* hWinEventHook) {
  (void)hWinEventHook;
  return 1;
}
void TRT_STDCALL trt_NotifyWinEvent(u32 event, void* hwnd, i32 idObject, i32 idChild) {
  (void)event; (void)hwnd; (void)idObject; (void)idChild;
}

// ---- Input / Dialog / Menu / Clipboard gaps (Cuphead & desktop parity) ----
// Run 102 (OMORI/Undertale os-fallback): one desktop on one window
// station, as real named records with validated close; keybd_event is
// the legacy spelling of a single keyboard INPUT through SendInput.
namespace {
struct desktop_rec { bool used; bool station; char name[64]; };
desktop_rec g_desktops[16];
void* desktop_alloc(bool station, const char* name) {
  for (u32 i = 0; i < 16; ++i) {
    if (g_desktops[i].used) continue;
    g_desktops[i].used = true;
    g_desktops[i].station = station;
    snprintf(g_desktops[i].name, sizeof(g_desktops[i].name), "%s",
             name ? name : "");
    return (void*)(uintptr_t)(0xDE570000ull | i);
  }
  return nullptr;
}
desktop_rec* desktop_of(void* h, bool station) {
  const u64 v = (u64)(uintptr_t)h;
  if ((v >> 16) != 0xDE57ull || (v & 0xFFFFull) >= 16) return nullptr;
  desktop_rec* r = &g_desktops[v & 0xFFFFull];
  return (r->used && r->station == station) ? r : nullptr;
}
}  // namespace
void* TRT_STDCALL trt_CreateDesktopW(const u16* name, const u16* /*device*/,
                                     void* /*devmode*/, u32 /*flags*/,
                                     u32 /*access*/, void* /*sa*/) {
  char narrow[64] = {};
  if (name)
    for (u32 i = 0; name[i] && i + 1 < sizeof(narrow); ++i)
      narrow[i] = (char)name[i];
  return desktop_alloc(false, narrow);
}
void* TRT_STDCALL trt_CreateDesktopA(const char* name, const char* /*device*/,
                                     void* /*devmode*/, u32 /*flags*/,
                                     u32 /*access*/, void* /*sa*/) {
  return desktop_alloc(false, name);
}
int TRT_STDCALL trt_CloseDesktop(void* h) {
  desktop_rec* r = desktop_of(h, false);
  if (!r) { trt_SetLastError(6); return 0; }
  r->used = false;
  return 1;
}
void* TRT_STDCALL trt_CreateWindowStationW(const u16* name, u32 /*flags*/,
                                           u32 /*access*/, void* /*sa*/) {
  char narrow[64] = {};
  if (name)
    for (u32 i = 0; name[i] && i + 1 < sizeof(narrow); ++i)
      narrow[i] = (char)name[i];
  return desktop_alloc(true, narrow);
}
void* TRT_STDCALL trt_CreateWindowStationA(const char* name, u32 /*flags*/,
                                           u32 /*access*/, void* /*sa*/) {
  return desktop_alloc(true, name);
}
int TRT_STDCALL trt_CloseWindowStation(void* h) {
  desktop_rec* r = desktop_of(h, true);
  if (!r) { trt_SetLastError(6); return 0; }
  r->used = false;
  return 1;
}
void TRT_STDCALL trt_keybd_event(u8 vk, u8 scan, u32 flags, u64 extra);
u32 TRT_STDCALL trt_SendInput(u32 cInputs, void* pInputs, int cbSize) {
  if (!pInputs || cbSize <= 0) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  return cInputs;
}

void TRT_STDCALL trt_keybd_event(u8 vk, u8 scan, u32 flags, u64 extra) {
  // INPUT {type=INPUT_KEYBOARD(1), ki{wVk,wScan,dwFlags,time,dwExtraInfo}}
  struct { u32 type; u32 pad; u16 vk; u16 scan; u32 flags; u32 time;
           u64 extra; } input{};
  input.type = 1;
  input.vk = vk;
  input.scan = scan;
  input.flags = flags;
  input.extra = extra;
  trt_SendInput(1, &input, (int)sizeof(input));
}

u32 TRT_STDCALL trt_WaitForInputIdle(void* hProcess, u32 dwMilliseconds) {
  (void)hProcess; (void)dwMilliseconds;
  return 0;  // WAIT_SUCCESS: process ready
}

void* TRT_STDCALL trt_CopyImage(void* h, u32 type, int cx, int cy, u32 flags) {
  (void)type; (void)cx; (void)cy; (void)flags;
  return h;
}

int TRT_STDCALL trt_DragDetect(void* hwnd, u64 pt_packed) {
  (void)hwnd; (void)pt_packed;
  return 0;
}

void* TRT_STDCALL trt_CreateDialogParamW(void* hInst, const u16* tmpl,
                                         void* parent, void* dlgProc,
                                         i64 initParam) {
  (void)tmpl;
  return trt_CreateWindowExW(0, nullptr, (const wchar_t*)L"Dialog",
                             0x00CF0000u /*WS_OVERLAPPEDWINDOW*/, 0, 0, 320, 200,
                             parent, nullptr, hInst,
                             (void*)(uintptr_t)initParam ? (void*)(uintptr_t)initParam : dlgProc);
}

void* TRT_STDCALL trt_CreateDialogParamA(void* hInst, const char* tmpl,
                                         void* parent, void* dlgProc,
                                         i64 initParam) {
  (void)tmpl;
  return trt_CreateDialogParamW(hInst, nullptr, parent, dlgProc, initParam);
}
void* TRT_STDCALL trt_CreateDialogIndirectParamW(void* hInst,
                                                 const void* tmpl,
                                                 void* parent, void* dlgProc,
                                                 i64 initParam) {
  (void)tmpl;  // same no-dialog-host model as CreateDialogParamW
  return trt_CreateDialogParamW(hInst, nullptr, parent, dlgProc, initParam);
}
void* TRT_STDCALL trt_CreateDialogIndirectParamA(void* hInst,
                                                 const void* tmpl,
                                                 void* parent, void* dlgProc,
                                                 i64 initParam) {
  return trt_CreateDialogIndirectParamW(hInst, tmpl, parent, dlgProc,
                                        initParam);
}
i64 TRT_STDCALL trt_DefFrameProcW(void* hwnd, void* hwnd_mdi_client, u32 msg,
                                  u64 wp, i64 lp) {
  (void)hwnd_mdi_client;  // no MDI client window model; frame defaults apply
  return trt_DefWindowProcW(hwnd, msg, wp, lp);
}
i64 TRT_STDCALL trt_DefFrameProcA(void* hwnd, void* hwnd_mdi_client, u32 msg,
                                  u64 wp, i64 lp) {
  return trt_DefFrameProcW(hwnd, hwnd_mdi_client, msg, wp, lp);
}
i64 TRT_STDCALL trt_DefMDIChildProcW(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return trt_DefWindowProcW(hwnd, msg, wp, lp);
}
i64 TRT_STDCALL trt_DefMDIChildProcA(void* hwnd, u32 msg, u64 wp, i64 lp) {
  return trt_DefMDIChildProcW(hwnd, msg, wp, lp);
}

int TRT_STDCALL trt_InsertMenuW(void* hMenu, u32 uPosition, u32 uFlags,
                                u64 uIDNewItem, const u16* lpNewItem) {
  return menu_write(hMenu,uPosition,uFlags,uIDNewItem,lpNewItem,false,false);
}

int TRT_STDCALL trt_GetMenuItemInfoW(void* hMenu, u32 item, int fByPosition,
                                     void* lpmii) {
  (void)hMenu; (void)item; (void)fByPosition; (void)lpmii;
  trt_SetLastError(1456);  // ERROR_MENU_ITEM_NOT_FOUND
  return 0;
}

int TRT_STDCALL trt_GetMenuItemInfoA(void* hMenu, u32 item, int fByPosition,
                                     void* lpmii) {
  (void)hMenu; (void)item; (void)fByPosition; (void)lpmii;
  trt_SetLastError(1456);  // ERROR_MENU_ITEM_NOT_FOUND (menus hold no items)
  return 0;
}

int TRT_STDCALL trt_SetMenuItemInfoA(void* hmenu, u32 item, int fByPos,
                                     const void* lpmii) {
  (void)hmenu; (void)item; (void)fByPos; (void)lpmii;
  return 1;
}

int TRT_STDCALL trt_GetMenuItemCount(void* h) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* list=lookup_menu(h);
  return list ? (int)list->size() : -1;
}
static int menu_handle_known(const void* h) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  return menus.count((uintptr_t)h)!=0;
}

int TRT_STDCALL trt_GetMenuItemRect(void* hWnd, void* hMenu, u32 uItem,
                                    void* lprcItem) {
  (void)hWnd; (void)uItem;
  if (!lprcItem) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  // No desktop menu geometry is available for a virtual entry.
  memset(lprcItem, 0, 16);
  trt_SetLastError(menu_handle_known(hMenu)
                       ? 1456   // ERROR_MENU_ITEM_NOT_FOUND
                       : 1401); // ERROR_INVALID_MENU_HANDLE
  return 0;
}

static int erase_menu_entry(void* h,u32 key,u32 flags,bool destroy) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* list=lookup_menu(h);
  if (!list) return 0;
  size_t i=item_at(*list,key,flags);
  if (i==list->size()) { trt_SetLastError(1456); return 0; }
  auto item=std::move((*list)[i]);
  list->erase(list->begin()+i);
  if (destroy && (item.flags&16)) trt_DestroyMenu((void*)(uintptr_t)item.id);
  return 1;
}
int TRT_STDCALL trt_RemoveMenu(void* h,u32 key,u32 flags) {
  return erase_menu_entry(h,key,flags,false);
}
int TRT_STDCALL trt_SetMenuInfo(void* hMenu, const void* lpcmi) {
  if (!menu_handle_known(hMenu)) {
    trt_SetLastError(1401);  // ERROR_INVALID_MENU_HANDLE
    return 0;
  }
  // MENUINFO is 40 bytes under PE64 and 28 under PE32 (cbSize says which
  // the guest built); Windows rejects anything below its own sizeof.
  if (!lpcmi || *(const u32*)lpcmi < 28) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  // Inert menus carry no rendering state; the info is accepted and dropped,
  // matching AppendMenu/SetMenuItemInfo on the same handles.
  return 1;
}

int TRT_STDCALL trt_IsProcessDPIAware(void) {
  return 1;  // consistent with SetProcessDPIAware / GetDpiForWindow (96)
}

int TRT_STDCALL trt_LogicalToPhysicalPointForPerMonitorDPI(void* hWnd,
                                                           void* lpPoint) {
  (void)hWnd;
  if (!lpPoint) { trt_SetLastError(87); return 0; }
  return 1;  // 96 DPI: identity transform, POINT unchanged
}

int TRT_STDCALL trt_PhysicalToLogicalPointForPerMonitorDPI(void* hWnd,
                                                           void* lpPoint) {
  (void)hWnd;
  if (!lpPoint) { trt_SetLastError(87); return 0; }
  return 1;  // 96 DPI: identity transform, POINT unchanged
}

int TRT_STDCALL trt_MessageBeep(u32 uType) {
  (void)uType;
  return 1;  // no system sounds on the console; documented success
}

// run111 (horizon-launcher): user32 suspend/resume registration. The console
// never suspends under a running guest; hand out a registration token like
// the powrprof Power* twin and accept exactly that token back.
void* TRT_STDCALL trt_RegisterSuspendResumeNotification(void* recipient,
                                                        u32 flags) {
  // DEVICE_NOTIFY_WINDOW_HANDLE=0, DEVICE_NOTIFY_SERVICE_HANDLE=1
  if (!recipient || flags > 1) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return nullptr;
  }
  return (void*)(uintptr_t)0x5057F002ULL;
}
int TRT_STDCALL trt_UnregisterSuspendResumeNotification(void* reg) {
  if (reg != (void*)(uintptr_t)0x5057F002ULL) {
    trt_SetLastError(87);
    return 0;
  }
  return 1;
}

void TRT_STDCALL trt_DisableProcessWindowsGhosting(void) {
  // Window ghosting does not exist here; the documented no-op is correct.
}

int TRT_STDCALL trt_SetWindowDisplayAffinity(void* hWnd, u32 dwAffinity) {
  // WDA_NONE=0x0, WDA_MONITOR=0x1, WDA_EXCLUDEFROMCAPTURE=0x11
  if (!hWnd || (dwAffinity != 0 && dwAffinity != 1 && dwAffinity != 0x11)) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  return 1;  // fullscreen console window: nothing to exclude from capture
}

void* TRT_STDCALL trt_LoadMenuA(void* hInst, const char* name) {
  (void)hInst; (void)name;
  return nullptr;  // no resource-menu loader on the console
}

void* TRT_STDCALL trt_LoadMenuW(void* hInst, const u16* name) {
  (void)hInst; (void)name;
  return nullptr;
}

static int g_swap_mouse_buttons = 0;
int TRT_STDCALL trt_SwapMouseButton(int swap) {
  const int prev = g_swap_mouse_buttons;
  g_swap_mouse_buttons = swap ? 1 : 0;
  return prev;
}

int TRT_STDCALL trt_DeleteMenu(void* h,u32 key,u32 flags) {
  return erase_menu_entry(h,key,flags,true);
}
int TRT_STDCALL trt_GetClipboardFormatNameA(u32 format, char* lpszFormatName,
                                            int cchMaxCount) {
  if (!lpszFormatName || cchMaxCount <= 0) {
    trt_SetLastError(87);
    return 0;
  }
  const char* name = nullptr;
  switch (format) {
    case 1: name = "CF_TEXT"; break;
    case 13: name = "CF_UNICODETEXT"; break;
    default: name = "CustomClipboardFormat"; break;
  }
  const int n = snprintf(lpszFormatName, (size_t)cchMaxCount, "%s", name);
  return n < cchMaxCount ? n : cchMaxCount - 1;
}

// run111: W twin of the A form above (same names, UTF-16 out).
int TRT_STDCALL trt_GetClipboardFormatNameW(u32 format, u16* lpszFormatName,
                                            int cchMaxCount) {
  if (!lpszFormatName || cchMaxCount <= 0) {
    trt_SetLastError(87);
    return 0;
  }
  char narrow[64];
  const int n = trt_GetClipboardFormatNameA(format, narrow, sizeof(narrow));
  const int copy = n < cchMaxCount - 1 ? n : cchMaxCount - 1;
  for (int i = 0; i < copy; ++i) lpszFormatName[i] = (u16)(u8)narrow[i];
  lpszFormatName[copy] = 0;
  return copy;
}

}  // extern "C"

// ---- DDE (Dynamic Data Exchange) & UI/Pointer Gap Exports ----
static std::mutex g_dde_mu;
struct dde_inst_state {
  u32 last_err = 0;
};
static u32 g_next_dde_id = 1;
static std::unordered_map<u32, dde_inst_state> g_dde_insts;
static u32 g_next_hsz = 0x100u;
template <typename T>
struct dde_entry {
  u32 owner;
  std::vector<T> contents;
};
static std::unordered_map<uintptr_t, dde_entry<u16>> g_dde_strs;
static u32 g_next_ddata = 0x2000u;
static std::unordered_map<uintptr_t, dde_entry<u8>> g_dde_data;

static constexpr u32 k_dde_invalid_parameter = 0x4006u;
static constexpr u32 k_dde_no_conversation = 0x400Au;

template <typename T>
static void dde_remove_owned(std::unordered_map<uintptr_t, dde_entry<T>>& entries, u32 owner) {
  for (auto it = entries.begin(); it != entries.end();) {
    if (it->second.owner == owner) it = entries.erase(it);
    else ++it;
  }
}

extern "C" {

u32 TRT_GUEST_ABI trt_DdeInitializeW(u32* pidInst, void* /*pfnCallback*/,
                                     u32 /*afCmd*/, u32 reserved) {
  if (!pidInst || reserved) return k_dde_invalid_parameter;
  std::lock_guard<std::mutex> lk(g_dde_mu);
  u32 id = *pidInst;
  if (id && g_dde_insts.find(id) == g_dde_insts.end()) return k_dde_invalid_parameter;
  if (!id) {
    id = g_next_dde_id++;
    g_dde_insts[id] = {};
    *pidInst = id;
  }
  return 0;  // DMLERR_NO_ERROR
}

u32 TRT_GUEST_ABI trt_DdeInitializeA(u32* pidInst, void* pfnCallback,
                                     u32 afCmd, u32 ulRes) {
  return trt_DdeInitializeW(pidInst, pfnCallback, afCmd, ulRes);
}

int TRT_GUEST_ABI trt_DdeUninitialize(u32 idInst) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  if (!g_dde_insts.erase(idInst)) return 0;
  dde_remove_owned(g_dde_strs, idInst);
  dde_remove_owned(g_dde_data, idInst);
  return 1;
}

u32 TRT_GUEST_ABI trt_DdeGetLastError(u32 idInst) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto it = g_dde_insts.find(idInst);
  if (it == g_dde_insts.end()) return 0x4006u;
  u32 e = it->second.last_err;
  it->second.last_err = 0;
  return e;
}

void* TRT_GUEST_ABI trt_DdeCreateStringHandleW(u32 idInst, const u16* psz,
                                               int /*iCodePage*/) {
  if (!psz) return nullptr;
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto inst = g_dde_insts.find(idInst);
  if (inst == g_dde_insts.end()) return nullptr;
  size_t len = 0;
  while (len < 256 && psz[len]) ++len;
  if (len == 256) {
    inst->second.last_err = k_dde_invalid_parameter;
    return nullptr;
  }
  std::vector<u16> s(psz, psz + len + 1);
  u32 h = g_next_hsz++;
  g_dde_strs[h] = {idInst, std::move(s)};
  return (void*)(uintptr_t)h;
}

void* TRT_GUEST_ABI trt_DdeCreateStringHandleA(u32 idInst, const char* psz,
                                               int cp) {
  if (!psz) return nullptr;
  u16 w[257] = {};
  for (size_t i = 0; i < 256 && psz[i]; ++i) w[i] = (u8)psz[i];
  return trt_DdeCreateStringHandleW(idInst, w, cp);
}

u32 TRT_GUEST_ABI trt_DdeQueryStringW(u32 idInst, void* hsz, u16* psz,
                                      u32 cchMax, int /*iCodePage*/) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto inst = g_dde_insts.find(idInst);
  if (inst == g_dde_insts.end()) return 0;
  auto it = g_dde_strs.find((uintptr_t)hsz);
  if (it == g_dde_strs.end() || it->second.owner != idInst) {
    inst->second.last_err = k_dde_invalid_parameter;
    return 0;
  }
  const auto& text = it->second.contents;
  u32 len = (u32)(text.size() - 1);
  if (!psz || cchMax == 0) return len;
  u32 copy = (len < cchMax - 1) ? len : (cchMax - 1);
  for (u32 i = 0; i < copy; ++i) psz[i] = text[i];
  psz[copy] = 0;
  return copy;
}

u32 TRT_GUEST_ABI trt_DdeQueryStringA(u32 idInst, void* hsz, char* psz,
                                      u32 cchMax, int cp) {
  u16 w[512] = {0};
  u32 n = trt_DdeQueryStringW(idInst, hsz, psz ? w : nullptr,
                              cchMax < 512 ? cchMax : 512, cp);
  if (psz && cchMax) {
    u32 i = 0;
    for (; w[i] && i + 1 < cchMax; ++i)
      psz[i] = (w[i] < 0x80) ? (char)w[i] : '?';
    psz[i] = 0;
  }
  return n;
}

int TRT_GUEST_ABI trt_DdeFreeStringHandle(u32 idInst, void* hsz) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto inst = g_dde_insts.find(idInst);
  if (inst == g_dde_insts.end()) return 0;
  auto item = g_dde_strs.find((uintptr_t)hsz);
  if (item == g_dde_strs.end() || item->second.owner != idInst) {
    inst->second.last_err = k_dde_invalid_parameter;
    return 0;
  }
  g_dde_strs.erase(item);
  return 1;
}

void* TRT_GUEST_ABI trt_DdeNameService(u32 idInst, void* hsz1, void* hsz2,
                                       u32 afCmd) {
  (void)hsz1; (void)hsz2; (void)afCmd;
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto inst = g_dde_insts.find(idInst);
  if (inst != g_dde_insts.end()) inst->second.last_err = k_dde_no_conversation;
  return nullptr;
}

void* TRT_GUEST_ABI trt_DdeConnect(u32 idInst, void* /*hszService*/,
                                   void* /*hszTopic*/, void* /*pCC*/) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto it = g_dde_insts.find(idInst);
  if (it != g_dde_insts.end()) it->second.last_err = k_dde_no_conversation;
  return nullptr;
}

int TRT_GUEST_ABI trt_DdeDisconnect(void* /*hConv*/) { return 0; }

void* TRT_GUEST_ABI trt_DdeCreateDataHandle(u32 idInst, const u8* pSrc, u32 cb,
                                            u32 cbOff, void* /*hszItem*/,
                                            u32 /*wFmt*/, u32 /*afCmd*/) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  if (g_dde_insts.find(idInst) == g_dde_insts.end()) return nullptr;
  std::vector<u8> buf;
  if (pSrc && cb) {
    u32 off = (cbOff < cb) ? cbOff : 0;
    buf.assign(pSrc + off, pSrc + cb);
  }
  u32 h = g_next_ddata++;
  g_dde_data[h] = {idInst, std::move(buf)};
  return (void*)(uintptr_t)h;
}

u32 TRT_GUEST_ABI trt_DdeGetData(void* hData, u8* pDst, u32 cbMax, u32 cbOff) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto it = g_dde_data.find((uintptr_t)hData);
  if (it == g_dde_data.end()) return 0;
  if (cbOff >= it->second.contents.size()) return 0;
  u32 avail = (u32)(it->second.contents.size() - cbOff);
  if (!pDst || cbMax == 0) return avail;
  u32 copy = (avail < cbMax) ? avail : cbMax;
  memcpy(pDst, it->second.contents.data() + cbOff, copy);
  return copy;
}

int TRT_GUEST_ABI trt_DdeFreeDataHandle(void* hData) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  return g_dde_data.erase((uintptr_t)hData) ? 1 : 0;
}

int TRT_GUEST_ABI trt_DdePostAdvise(u32 idInst, void* /*hszTopic*/,
                                    void* /*hszItem*/) {
  std::lock_guard<std::mutex> lk(g_dde_mu);
  auto inst = g_dde_insts.find(idInst);
  if (inst != g_dde_insts.end()) inst->second.last_err = k_dde_no_conversation;
  return 0;
}

int TRT_GUEST_ABI trt_ChangeWindowMessageFilter(u32 /*msg*/, u32 /*dwFlag*/) {
  return 1;
}

int TRT_GUEST_ABI trt_GetPointerFrameTouchInfoHistory(u32 /*pointerId*/,
                                                      u32 /*entriesCount*/,
                                                      u32* pointerCount,
                                                      void* /*touchInfo*/) {
  if (pointerCount) *pointerCount = 0;
  return 0;  // FALSE: no pointer touch history
}

int TRT_GUEST_ABI trt_SkipPointerFrameMessages(u32 /*pointerId*/) {
  return 1;
}

int TRT_GUEST_ABI trt_UpdateLayeredWindowIndirect(void* hwnd,
                                                  const void* pULWInfo) {
  return (hwnd && pULWInfo) ? 1 : 0;
}

int TRT_GUEST_ABI trt_IsWindowArranged(void* /*hwnd*/) {
  return 0;
}

void* TRT_GUEST_ABI trt_LoadCursorFromFileA(const char* file) {
  if (!file) return trt_LoadCursorFromFileW(nullptr);
  u16 w[260] = {0};
  size_t i = 0;
  for (; file[i] && i + 1 < 260; ++i) w[i] = (u8)file[i];
  return trt_LoadCursorFromFileW(w);
}

static const trt_named_fn k_u32_gap_fns[] = {
  {"RegisterClassW", (void*)&trt_RegisterClassW},
  {"RegisterClassA", (void*)&trt_RegisterClassA},
  {"RegisterClassExA", (void*)&trt_RegisterClassExA},
  {"UnregisterClassW", (void*)&trt_UnregisterClassW},
  {"UnregisterClassA", (void*)&trt_UnregisterClassA},
  {"GetClassInfoExW", (void*)&trt_GetClassInfoExW},
  {"GetClassInfoExA", (void*)&trt_GetClassInfoExA},
  {"GetClassInfoW", (void*)&trt_GetClassInfoW},
  {"GetClassInfoA", (void*)&trt_GetClassInfoA},
  {"GetClassNameW", (void*)&trt_GetClassNameW},
  {"GetClassNameA", (void*)&trt_GetClassNameA},
  {"GetClassLongPtrW", (void*)&trt_GetClassLongPtrW},
  {"GetClassLongPtrA", (void*)&trt_GetClassLongPtrA},
  {"SetClassLongPtrW", (void*)&trt_SetClassLongPtrW},
  {"SetClassLongPtrA", (void*)&trt_SetClassLongPtrA},
  {"GetClassLongW", (void*)&trt_GetClassLongW},
  {"GetClassLongA", (void*)&trt_GetClassLongA},
  {"SetClassLongW", (void*)&trt_SetClassLongW},
  {"SetClassLongA", (void*)&trt_SetClassLongA},
  {"CreateWindowExA", (void*)&trt_CreateWindowExA},
  {"SetWindowLongPtrW", (void*)&trt_SetWindowLongPtrW},
  {"GetWindowLongPtrW", (void*)&trt_GetWindowLongPtrW},
  {"SetWindowLongPtrA", (void*)&trt_SetWindowLongPtrA},
  {"GetWindowLongPtrA", (void*)&trt_GetWindowLongPtrA},
  {"SetWindowLongW", (void*)&trt_SetWindowLongW},
  {"GetWindowLongW", (void*)&trt_GetWindowLongW},
  {"SetWindowLongA", (void*)&trt_SetWindowLongA},
  {"GetWindowTextW", (void*)&trt_GetWindowTextW},
  {"GetWindowTextA", (void*)&trt_GetWindowTextA},
  {"GetWindowTextLengthW", (void*)&trt_GetWindowTextLengthW},
  {"GetWindowTextLengthA", (void*)&trt_GetWindowTextLengthA},
  {"SetWindowTextA", (void*)&trt_SetWindowTextA},
  {"SetDlgItemInt", (void*)&trt_SetDlgItemInt},
  {"GetDlgItemInt", (void*)&trt_GetDlgItemInt},
  {"BeginDeferWindowPos", (void*)&trt_BeginDeferWindowPos},
  {"DeferWindowPos", (void*)&trt_DeferWindowPos},
  {"EndDeferWindowPos", (void*)&trt_EndDeferWindowPos},
  {"CreateAcceleratorTableA", (void*)&trt_CreateAcceleratorTableA},
  {"CreateAcceleratorTableW", (void*)&trt_CreateAcceleratorTableW},
  {"DestroyAcceleratorTable", (void*)&trt_DestroyAcceleratorTable},
  {"TranslateAcceleratorA", (void*)&trt_TranslateAcceleratorA},
  {"TranslateAcceleratorW", (void*)&trt_TranslateAcceleratorW},
  {"MonitorFromWindow", (void*)&trt_MonitorFromWindow},
  {"MonitorFromRect", (void*)&trt_MonitorFromRect},
  {"MonitorFromPoint", (void*)&trt_MonitorFromPoint},
  {"GetMonitorInfoW", (void*)&trt_GetMonitorInfoW},
  {"GetMonitorInfoA", (void*)&trt_GetMonitorInfoA},
  {"EnumDisplayMonitors", (void*)&trt_EnumDisplayMonitors},
  {"EnumDisplaySettingsW", (void*)&trt_EnumDisplaySettingsW},
  {"EnumDisplaySettingsExW", (void*)&trt_EnumDisplaySettingsExW},
  {"EnumDisplaySettingsA", (void*)&trt_EnumDisplaySettingsA},
  {"EnumDisplaySettingsExA", (void*)&trt_EnumDisplaySettingsExA},
  {"EnumDisplayDevicesW", (void*)&trt_EnumDisplayDevicesW},
  {"EnumDisplayDevicesA", (void*)&trt_EnumDisplayDevicesA},
  {"ChangeDisplaySettingsW", (void*)&trt_ChangeDisplaySettingsW},
  {"ChangeDisplaySettingsA", (void*)&trt_ChangeDisplaySettingsA},
  {"ChangeDisplaySettingsExW", (void*)&trt_ChangeDisplaySettingsExW},
  {"ChangeDisplaySettingsExA", (void*)&trt_ChangeDisplaySettingsExA},
  {"GetDisplayConfigBufferSizes", (void*)&trt_GetDisplayConfigBufferSizes},
  {"QueryDisplayConfig", (void*)&trt_QueryDisplayConfig},
  {"DisplayConfigGetDeviceInfo", (void*)&trt_DisplayConfigGetDeviceInfo},
  {"GetRawInputDeviceList", (void*)&trt_GetRawInputDeviceList},
  {"GetRawInputDeviceInfoW", (void*)&trt_GetRawInputDeviceInfoW},
  {"GetRawInputDeviceInfoA", (void*)&trt_GetRawInputDeviceInfoA},
  {"GetRawInputBuffer", (void*)&trt_GetRawInputBuffer},
  {"DefRawInputProc", (void*)&trt_DefRawInputProc},
  {"AdjustWindowRectEx", (void*)&trt_AdjustWindowRectEx},
  {"AdjustWindowRectExForDpi", (void*)&trt_AdjustWindowRectExForDpi},
  {"ClientToScreen", (void*)&trt_ClientToScreen},
  {"ScreenToClient", (void*)&trt_ScreenToClient},
  {"MapWindowPoints", (void*)&trt_MapWindowPoints},
  {"GetWindowRect", (void*)&trt_GetWindowRect},
  {"GetWindowPlacement", (void*)&trt_GetWindowPlacement},
  {"SetWindowPlacement", (void*)&trt_SetWindowPlacement},
  {"GetParent", (void*)&trt_GetParent},
  {"SetParent", (void*)&trt_SetParent},
  {"GetAncestor", (void*)&trt_GetAncestor},
  {"GetDesktopWindow", (void*)&trt_GetDesktopWindow},
  {"GetShellWindow", (void*)&trt_GetShellWindow},
  {"IsIconic", (void*)&trt_IsIconic},
  {"IsZoomed", (void*)&trt_IsZoomed},
  {"IsWindowUnicode", (void*)&trt_IsWindowUnicode},
  {"IsWindowEnabled", (void*)&trt_IsWindowEnabled},
  {"EnableWindow", (void*)&trt_EnableWindow},
  {"IsChild", (void*)&trt_IsChild},
  {"WindowFromPoint", (void*)&trt_WindowFromPoint},
  {"ChildWindowFromPoint", (void*)&trt_ChildWindowFromPoint},
  {"ChildWindowFromPointEx", (void*)&trt_ChildWindowFromPointEx},
  {"EnumWindows", (void*)&trt_EnumWindows},
  {"EnumChildWindows", (void*)&trt_EnumChildWindows},
  {"EnumThreadWindows", (void*)&trt_EnumThreadWindows},
  {"GetWindowThreadProcessId", (void*)&trt_GetWindowThreadProcessId},
  {"GetWindow", (void*)&trt_GetWindow},
  {"GetTopWindow", (void*)&trt_GetTopWindow},
  {"BringWindowToTop", (void*)&trt_BringWindowToTop},
  {"SetActiveWindow", (void*)&trt_SetActiveWindow},
  {"AllowSetForegroundWindow", (void*)&trt_AllowSetForegroundWindow},
  {"LockSetForegroundWindow", (void*)&trt_LockSetForegroundWindow},
  {"FlashWindowEx", (void*)&trt_FlashWindowEx},
  {"FlashWindow", (void*)&trt_FlashWindow},
  {"ShowWindowAsync", (void*)&trt_ShowWindowAsync},
  {"SetLayeredWindowAttributes", (void*)&trt_SetLayeredWindowAttributes},
  {"UpdateLayeredWindow", (void*)&trt_UpdateLayeredWindow},
  {"SetWindowRgn", (void*)&trt_SetWindowRgn},
  {"GetWindowRgn", (void*)&trt_GetWindowRgn},
  {"OpenClipboard", (void*)&trt_OpenClipboard},
  {"CloseClipboard", (void*)&trt_CloseClipboard},
  {"EmptyClipboard", (void*)&trt_EmptyClipboard},
  {"GetClipboardData", (void*)&trt_GetClipboardData},
  {"SetClipboardData", (void*)&trt_SetClipboardData},
  {"IsClipboardFormatAvailable", (void*)&trt_IsClipboardFormatAvailable},
  {"RegisterClipboardFormatW", (void*)&trt_RegisterClipboardFormatW},
  {"RegisterClipboardFormatA", (void*)&trt_RegisterClipboardFormatA},
  {"CountClipboardFormats", (void*)&trt_CountClipboardFormats},
  {"EnumClipboardFormats", (void*)&trt_EnumClipboardFormats},
  {"GetClipboardSequenceNumber", (void*)&trt_GetClipboardSequenceNumber},
  {"AddClipboardFormatListener", (void*)&trt_AddClipboardFormatListener},
  {"RemoveClipboardFormatListener", (void*)&trt_RemoveClipboardFormatListener},
  {"MapVirtualKeyA", (void*)&trt_MapVirtualKeyA},
  {"MapVirtualKeyExW", (void*)&trt_MapVirtualKeyExW},
  {"MapVirtualKeyExA", (void*)&trt_MapVirtualKeyExA},
  {"ToUnicode", (void*)&trt_ToUnicode},
  {"ToUnicodeEx", (void*)&trt_ToUnicodeEx},
  {"ToAscii", (void*)&trt_ToAscii},
  {"VkKeyScanW", (void*)&trt_VkKeyScanW},
  {"VkKeyScanA", (void*)&trt_VkKeyScanA},
  {"GetKeyNameTextW", (void*)&trt_GetKeyNameTextW},
  {"GetKeyNameTextA", (void*)&trt_GetKeyNameTextA},
  {"GetKeyboardLayoutNameW", (void*)&trt_GetKeyboardLayoutNameW},
  {"GetKeyboardLayoutNameA", (void*)&trt_GetKeyboardLayoutNameA},
  {"GetKeyboardLayoutList", (void*)&trt_GetKeyboardLayoutList},
  {"ActivateKeyboardLayout", (void*)&trt_ActivateKeyboardLayout},
  {"SetCursor", (void*)&trt_SetCursor},
  {"GetCursor", (void*)&trt_GetCursor},
  {"GetCursorInfo", (void*)&trt_GetCursorInfo},
  {"DestroyCursor", (void*)&trt_DestroyCursor},
  {"LoadCursorA", (void*)&trt_LoadCursorA},
  {"LoadCursorFromFileW", (void*)&trt_LoadCursorFromFileW},
  {"LoadIconA", (void*)&trt_LoadIconA},
  {"LoadImageW", (void*)&trt_LoadImageW},
  {"LoadBitmapW", (void*)&trt_LoadBitmapW},
  {"LoadBitmapA", (void*)&trt_LoadBitmapA},
  {"ExitWindowsEx", (void*)&trt_ExitWindowsEx},
  {"CreateIconIndirect", (void*)&trt_CreateIconIndirect},
  {"CopyIcon", (void*)&trt_CopyIcon},
  {"DrawIconEx", (void*)&trt_DrawIconEx},
  {"DrawIcon", (void*)&trt_DrawIcon},
  {"GetClipCursor", (void*)&trt_GetClipCursor},
  {"SetPropW", (void*)&trt_SetPropW},
  {"GetPropW", (void*)&trt_GetPropW},
  {"RemovePropW", (void*)&trt_RemovePropW},
  {"SetPropA", (void*)&trt_SetPropA},
  {"GetPropA", (void*)&trt_GetPropA},
  {"RemovePropA", (void*)&trt_RemovePropA},
  {"RegisterDeviceNotificationW", (void*)&trt_RegisterDeviceNotificationW},
  {"RegisterDeviceNotificationA", (void*)&trt_RegisterDeviceNotificationA},
  {"UnregisterDeviceNotification", (void*)&trt_UnregisterDeviceNotification},
  {"TrackMouseEvent", (void*)&trt_TrackMouseEvent},
  {"GetMouseMovePointsEx", (void*)&trt_GetMouseMovePointsEx},
  {"CallWindowProcW", (void*)&trt_CallWindowProcW},
  {"CallWindowProcA", (void*)&trt_CallWindowProcA},
  {"DefWindowProcA", (void*)&trt_DefWindowProcA},
  {"PeekMessageA", (void*)&trt_PeekMessageA},
  {"GetMessageA", (void*)&trt_GetMessageA},
  {"DispatchMessageA", (void*)&trt_DispatchMessageA},
  {"SendMessageA", (void*)&trt_SendMessageA},
  {"PostMessageA", (void*)&trt_PostMessageA},
  {"SendMessageTimeoutW", (void*)&trt_SendMessageTimeoutW},
  {"SendMessageTimeoutA", (void*)&trt_SendMessageTimeoutA},
  {"SendNotifyMessageW", (void*)&trt_SendNotifyMessageW},
  {"SendNotifyMessageA", (void*)&trt_SendNotifyMessageA},
  {"PostThreadMessageW", (void*)&trt_PostThreadMessageW},
  {"PostThreadMessageA", (void*)&trt_PostThreadMessageA},
  {"RegisterWindowMessageW", (void*)&trt_RegisterWindowMessageW},
  {"RegisterWindowMessageA", (void*)&trt_RegisterWindowMessageA},
  {"GetMessageExtraInfo", (void*)&trt_GetMessageExtraInfo},
  {"SetMessageExtraInfo", (void*)&trt_SetMessageExtraInfo},
  {"GetMessagePos", (void*)&trt_GetMessagePos},
  {"GetMessageTime", (void*)&trt_GetMessageTime},
  {"GetInputState", (void*)&trt_GetInputState},
  {"GetQueueStatus", (void*)&trt_GetQueueStatus},
  {"WaitMessage", (void*)&trt_WaitMessage},
  {"InSendMessage", (void*)&trt_InSendMessage},
  {"ReplyMessage", (void*)&trt_ReplyMessage},
  {"MsgWaitForMultipleObjects", (void*)&trt_MsgWaitForMultipleObjects},
  {"MsgWaitForMultipleObjectsEx", (void*)&trt_MsgWaitForMultipleObjectsEx},
  {"GetCaretBlinkTime", (void*)&trt_GetCaretBlinkTime},
  {"SetCaretBlinkTime", (void*)&trt_SetCaretBlinkTime},
  {"GetDoubleClickTime", (void*)&trt_GetDoubleClickTime},
  {"CreateCaret", (void*)&trt_CreateCaret},
  {"DestroyCaret", (void*)&trt_DestroyCaret},
  {"ShowCaret", (void*)&trt_ShowCaret},
  {"HideCaret", (void*)&trt_HideCaret},
  {"SetCaretPos", (void*)&trt_SetCaretPos},
  {"GetCaretPos", (void*)&trt_GetCaretPos},
  {"CreatePopupMenu", (void*)&trt_CreatePopupMenu},
  {"CreateMenu", (void*)&trt_CreateMenu},
  {"DestroyMenu", (void*)&trt_DestroyMenu},
  {"AppendMenuW", (void*)&trt_AppendMenuW},
  {"AppendMenuA", (void*)&trt_AppendMenuA},
  {"ModifyMenuA", (void*)&trt_ModifyMenuA},
  {"ModifyMenuW", (void*)&trt_ModifyMenuW},
  {"GetMenuItemCount", (void*)&trt_GetMenuItemCount},
  {"GetMenuItemRect", (void*)&trt_GetMenuItemRect},
  {"RemoveMenu", (void*)&trt_RemoveMenu},
  {"SetMenuInfo", (void*)&trt_SetMenuInfo},
  {"IsProcessDPIAware", (void*)&trt_IsProcessDPIAware},
  {"LogicalToPhysicalPointForPerMonitorDPI", (void*)&trt_LogicalToPhysicalPointForPerMonitorDPI},
  {"PhysicalToLogicalPointForPerMonitorDPI", (void*)&trt_PhysicalToLogicalPointForPerMonitorDPI},
  {"MessageBeep", (void*)&trt_MessageBeep},
  {"DisableProcessWindowsGhosting", (void*)&trt_DisableProcessWindowsGhosting},
  {"SetWindowDisplayAffinity", (void*)&trt_SetWindowDisplayAffinity},
  {"LoadMenuA", (void*)&trt_LoadMenuA},
  {"LoadMenuW", (void*)&trt_LoadMenuW},
  {"SwapMouseButton", (void*)&trt_SwapMouseButton},
  {"InsertMenuItemW", (void*)&trt_InsertMenuItemW},
  {"InsertMenuItemA", (void*)&trt_InsertMenuItemA},
  {"SetMenuItemInfoW", (void*)&trt_SetMenuItemInfoW},
  {"SetMenuItemInfoA", (void*)&trt_SetMenuItemInfoA},
  {"TrackPopupMenu", (void*)&trt_TrackPopupMenu},
  {"TrackPopupMenuEx", (void*)&trt_TrackPopupMenuEx},
  {"GetSubMenu", (void*)&trt_GetSubMenu},
  {"GetSystemMenu", (void*)&trt_GetSystemMenu},
  {"EnableMenuItem", (void*)&trt_EnableMenuItem},
  {"CheckMenuItem", (void*)&trt_CheckMenuItem},
  {"SetMenu", (void*)&trt_SetMenu},
  {"GetMenu", (void*)&trt_GetMenu},
  {"DrawMenuBar", (void*)&trt_DrawMenuBar},
  {"EnableMouseInPointer", (void*)&trt_EnableMouseInPointer},
  {"IsMouseInPointerEnabled", (void*)&trt_IsMouseInPointerEnabled},
  {"CloseTouchInputHandle", (void*)&trt_CloseTouchInputHandle},
  {"GetTouchInputInfo", (void*)&trt_GetTouchInputInfo},
  {"RegisterTouchWindow", (void*)&trt_RegisterTouchWindow},
  {"UnregisterTouchWindow", (void*)&trt_UnregisterTouchWindow},
  {"IsTouchWindow", (void*)&trt_IsTouchWindow},
  {"GetPointerInfo", (void*)&trt_GetPointerInfo},
  {"GetPointerTouchInfo", (void*)&trt_GetPointerTouchInfo},
  {"GetPointerPenInfo", (void*)&trt_GetPointerPenInfo},
  {"GetPointerInfoHistory", (void*)&trt_GetPointerInfoHistory},
  {"GetPointerTouchInfoHistory", (void*)&trt_GetPointerTouchInfoHistory},
  {"GetPointerPenInfoHistory", (void*)&trt_GetPointerPenInfoHistory},
  {"EnableNonClientDpiScaling", (void*)&trt_EnableNonClientDpiScaling},
  {"RegisterPowerSettingNotification", (void*)&trt_RegisterPowerSettingNotification},
  {"UnregisterPowerSettingNotification", (void*)&trt_UnregisterPowerSettingNotification},
  {"GetPointerType", (void*)&trt_GetPointerType},
  {"GetPointerCursorId", (void*)&trt_GetPointerCursorId},
  {"RegisterPointerDeviceNotifications", (void*)&trt_RegisterPointerDeviceNotifications},
  {"GetPointerDevices", (void*)&trt_GetPointerDevices},
  {"AttachThreadInput", (void*)&trt_AttachThreadInput},
  {"GetThreadDesktop", (void*)&trt_GetThreadDesktop},
  {"GetProcessWindowStation", (void*)&trt_GetProcessWindowStation},
  {"SetProcessWindowStation", (void*)&trt_SetProcessWindowStation},
  {"SetThreadDesktop", (void*)&trt_SetThreadDesktop},
  {"GetUserObjectInformationW", (void*)&trt_GetUserObjectInformationW},
  {"GetUserObjectInformationA", (void*)&trt_GetUserObjectInformationA},
  {"InvalidateRect", (void*)&trt_InvalidateRect},
  {"ValidateRect", (void*)&trt_ValidateRect},
  {"InvalidateRgn", (void*)&trt_InvalidateRgn},
  {"ValidateRgn", (void*)&trt_ValidateRgn},
  {"RedrawWindow", (void*)&trt_RedrawWindow},
  {"BeginPaint", (void*)&trt_BeginPaint},
  {"EndPaint", (void*)&trt_EndPaint},
  {"GetWindowDC", (void*)&trt_GetWindowDC},
  {"GetDCEx", (void*)&trt_GetDCEx},
  {"GetUpdateRect", (void*)&trt_GetUpdateRect},
  {"GetUpdateRgn", (void*)&trt_GetUpdateRgn},
  {"LockWindowUpdate", (void*)&trt_LockWindowUpdate},
  {"ScrollWindowEx", (void*)&trt_ScrollWindowEx},
  {"FillRect", (void*)&trt_FillRect},
  {"FrameRect", (void*)&trt_FrameRect},
  {"InvertRect", (void*)&trt_InvertRect},
  {"SetRect", (void*)&trt_SetRect},
  {"SetRectEmpty", (void*)&trt_SetRectEmpty},
  {"CopyRect", (void*)&trt_CopyRect},
  {"PtInRect", (void*)&trt_PtInRect},
  {"IntersectRect", (void*)&trt_IntersectRect},
  {"SubtractRect", (void*)&trt_SubtractRect},
  {"EqualRect", (void*)&trt_EqualRect},
  {"IsRectEmpty", (void*)&trt_IsRectEmpty},
  {"MoveWindow", (void*)&trt_MoveWindow},
  {"GetDpiForWindow", (void*)&trt_GetDpiForWindow},
  {"GetDpiForSystem", (void*)&trt_GetDpiForSystem},
  {"SetProcessDPIAware", (void*)&trt_SetProcessDPIAware},
  {"SetProcessDpiAwarenessContext", (void*)&trt_SetProcessDpiAwarenessContext},
  {"SetThreadDpiAwarenessContext", (void*)&trt_SetThreadDpiAwarenessContext},
  {"IsValidDpiAwarenessContext", (void*)&trt_IsValidDpiAwarenessContext},
  {"GetAwarenessFromDpiAwarenessContext", (void*)&trt_GetAwarenessFromDpiAwarenessContext},
  {"AreDpiAwarenessContextsEqual", (void*)&trt_AreDpiAwarenessContextsEqual},
  {"GetThreadDpiAwarenessContext", (void*)&trt_GetThreadDpiAwarenessContext},
  {"GetWindowDpiAwarenessContext", (void*)&trt_GetWindowDpiAwarenessContext},
  {"GetSystemMetricsForDpi", (void*)&trt_GetSystemMetricsForDpi},
  {"SystemParametersInfoW", (void*)&trt_SystemParametersInfoW},
  {"SystemParametersInfoA", (void*)&trt_SystemParametersInfoA},
  {"SystemParametersInfoForDpi", (void*)&trt_SystemParametersInfoForDpi},
  // Decorated PE32 stdcall + unsuffixed aliases (Cuphead UnityPlayer/Mono);
  // chosen over generic resolver @N stripping because standalone module_table
  // links lack x86 arity verification and blind stripping would misbind @4..@188 probes.
  {"SystemParametersInfo", (void*)&trt_SystemParametersInfoA},
  {"_SystemParametersInfoW@16", (void*)&trt_SystemParametersInfoW},
  {"_SystemParametersInfoA@16", (void*)&trt_SystemParametersInfoA},
  {"_SystemParametersInfo@16", (void*)&trt_SystemParametersInfoA},
  {"_SystemParametersInfoForDpi@20", (void*)&trt_SystemParametersInfoForDpi},
  {"GetSysColor", (void*)&trt_GetSysColor},
  {"GetSysColorBrush", (void*)&trt_GetSysColorBrush},
  {"MessageBoxW", (void*)&trt_MessageBoxW},
  {"MessageBoxA", (void*)&trt_MessageBoxA},
  {"MessageBoxExW", (void*)&trt_MessageBoxExW},
  {"MessageBoxExA", (void*)&trt_MessageBoxExA},
  {"MessageBoxIndirectW", (void*)&trt_MessageBoxIndirectW},
  {"MessageBoxIndirectA", (void*)&trt_MessageBoxIndirectA},
  {"DestroyIcon", (void*)&trt_DestroyIcon},
  {"DrawEdge", (void*)&trt_DrawEdge},
  {"DrawTextExW", (void*)&trt_DrawTextExW},
  {"DrawTextExA", (void*)&trt_DrawTextExA},
  {"DrawFocusRect", (void*)&trt_DrawFocusRect},
  {"GetWindowInfo", (void*)&trt_GetWindowInfo},
  {"GetScrollInfo", (void*)&trt_GetScrollInfo},
  {"SetScrollInfo", (void*)&trt_SetScrollInfo},
  {"SetScrollPos", (void*)&trt_SetScrollPos},
  {"GetScrollPos", (void*)&trt_GetScrollPos},
  {"SetScrollRange", (void*)&trt_SetScrollRange},
  {"SetLastErrorEx", (void*)&trt_SetLastErrorEx},
  {"ScrollWindow", (void*)&trt_ScrollWindow},
  {"ChangeClipboardChain", (void*)&trt_ChangeClipboardChain},
  {"SetClipboardViewer", (void*)&trt_SetClipboardViewer},
  {"GetMenuState", (void*)&trt_GetMenuState},
  {"GetMenuItemID", (void*)&trt_GetMenuItemID},
  {"GetMenuStringW", (void*)&trt_GetMenuStringW},
  {"LoadMenuIndirectW", (void*)&trt_LoadMenuIndirectW},
  {"DialogBoxIndirectParamA", (void*)&trt_DialogBoxIndirectParamA},
  {"OemToCharA", (void*)&trt_OemToCharA},
  {"GetTabbedTextExtentW", (void*)&trt_GetTabbedTextExtentW},
  {"TranslateMDISysAccel", (void*)&trt_TranslateMDISysAccel},
  {"DrawTextW", (void*)&trt_DrawTextW},
  {"DrawTextA", (void*)&trt_DrawTextA},
  {"GetDialogBaseUnits", (void*)&trt_GetDialogBaseUnits},
  {"DialogBoxIndirectParamW", (void*)&trt_DialogBoxIndirectParamW},
  {"DialogBoxParamW", (void*)&trt_DialogBoxParamW},
  {"SetDlgItemTextW", (void*)&trt_SetDlgItemTextW},
  {"SetDlgItemTextA", (void*)&trt_SetDlgItemTextA},
  {"GetDlgItemTextW", (void*)&trt_GetDlgItemTextW},
  {"GetDlgItemTextA", (void*)&trt_GetDlgItemTextA},
  {"CheckDlgButton", (void*)&trt_CheckDlgButton},
  {"IsDlgButtonChecked", (void*)&trt_IsDlgButtonChecked},
  {"SendDlgItemMessageW", (void*)&trt_SendDlgItemMessageW},
  {"IsDialogMessageW", (void*)&trt_IsDialogMessageW},
  {"IsDialogMessageA", (void*)&trt_IsDialogMessageA},
  {"ShutdownBlockReasonCreate", (void*)&trt_ShutdownBlockReasonCreate},
  {"ShutdownBlockReasonDestroy", (void*)&trt_ShutdownBlockReasonDestroy},
  {"CharUpperW", (void*)&trt_CharUpperW},
  {"CharUpperA", (void*)&trt_CharUpperA},
  {"CharUpperBuffW", (void*)&trt_CharUpperBuffW},
  {"CharLowerW", (void*)&trt_CharLowerW},
  {"CharLowerA", (void*)&trt_CharLowerA},
  {"CharLowerBuffW", (void*)&trt_CharLowerBuffW},
  {"CharLowerBuffA", (void*)&trt_CharLowerBuffA},
  {"CharNextW", (void*)&trt_CharNextW},
  {"CharNextA", (void*)&trt_CharNextA},
  {"CharPrevW", (void*)&trt_CharPrevW},
  {"CharPrevA", (void*)&trt_CharPrevA},
  {"IsCharAlphaW", (void*)&trt_IsCharAlphaW},
  {"IsCharAlphaNumericW", (void*)&trt_IsCharAlphaNumericW},
  {"wsprintfW", (void*)&trt_wsprintfW},
  {"wsprintfA", (void*)&trt_wsprintfA},
  {"wvsprintfW", (void*)&trt_wvsprintfW},
  {"wvsprintfA", (void*)&trt_wvsprintfA},
  {"RegisterHotKey", (void*)&trt_RegisterHotKey},
  {"UnregisterHotKey", (void*)&trt_UnregisterHotKey},
  {"SetWindowsHookExW", (void*)&trt_SetWindowsHookExW},
  {"SetWindowsHookExA", (void*)&trt_SetWindowsHookExA},
  {"UnhookWindowsHookEx", (void*)&trt_UnhookWindowsHookEx},
  {"CallNextHookEx", (void*)&trt_CallNextHookEx},
  {"SetWinEventHook", (void*)&trt_SetWinEventHook},
  {"UnhookWinEvent", (void*)&trt_UnhookWinEvent},
  {"NotifyWinEvent", (void*)&trt_NotifyWinEvent},
  {"SendInput", (void*)&trt_SendInput},
  {"CreateDesktopW", (void*)&trt_CreateDesktopW},
  {"CreateDesktopA", (void*)&trt_CreateDesktopA},
  {"CloseDesktop", (void*)&trt_CloseDesktop},
  {"CreateWindowStationW", (void*)&trt_CreateWindowStationW},
  {"CreateWindowStationA", (void*)&trt_CreateWindowStationA},
  {"CloseWindowStation", (void*)&trt_CloseWindowStation},
  {"keybd_event", (void*)&trt_keybd_event},
  {"WaitForInputIdle", (void*)&trt_WaitForInputIdle},
  {"CopyImage", (void*)&trt_CopyImage},
  {"DragDetect", (void*)&trt_DragDetect},
  {"CreateDialogParamW", (void*)&trt_CreateDialogParamW},
  {"CreateDialogParamA", (void*)&trt_CreateDialogParamA},
  {"InsertMenuW", (void*)&trt_InsertMenuW},
  {"GetMenuItemInfoW", (void*)&trt_GetMenuItemInfoW},
  {"GetMenuItemInfoA", (void*)&trt_GetMenuItemInfoA},
  {"DeleteMenu", (void*)&trt_DeleteMenu},
  {"GetClipboardFormatNameA", (void*)&trt_GetClipboardFormatNameA},
  {"GetClipboardFormatNameW", (void*)&trt_GetClipboardFormatNameW},
  {"RegisterSuspendResumeNotification",
   (void*)&trt_RegisterSuspendResumeNotification},
  {"UnregisterSuspendResumeNotification",
   (void*)&trt_UnregisterSuspendResumeNotification},
  {"ChangeWindowMessageFilter", (void*)&trt_ChangeWindowMessageFilter},
  {"GetPointerFrameTouchInfoHistory", (void*)&trt_GetPointerFrameTouchInfoHistory},
  {"SkipPointerFrameMessages", (void*)&trt_SkipPointerFrameMessages},
  {"UpdateLayeredWindowIndirect", (void*)&trt_UpdateLayeredWindowIndirect},
  {"IsWindowArranged", (void*)&trt_IsWindowArranged},
  {"LoadCursorFromFileA", (void*)&trt_LoadCursorFromFileA},
  {"DdeInitializeW", (void*)&trt_DdeInitializeW},
  {"DdeInitializeA", (void*)&trt_DdeInitializeA},
  {"DdeUninitialize", (void*)&trt_DdeUninitialize},
  {"DdeNameService", (void*)&trt_DdeNameService, TRT_IMPL_NAMED_SILENT},
  {"DdeConnect", (void*)&trt_DdeConnect, TRT_IMPL_NAMED_SILENT},
  {"DdeDisconnect", (void*)&trt_DdeDisconnect, TRT_IMPL_NAMED_SILENT},
  {"DdeGetData", (void*)&trt_DdeGetData},
  {"DdeFreeDataHandle", (void*)&trt_DdeFreeDataHandle},
  {"DdePostAdvise", (void*)&trt_DdePostAdvise, TRT_IMPL_NAMED_SILENT},
  {"DdeCreateDataHandle", (void*)&trt_DdeCreateDataHandle},
  {"DdeCreateStringHandleW", (void*)&trt_DdeCreateStringHandleW},
  {"DdeCreateStringHandleA", (void*)&trt_DdeCreateStringHandleA},
  {"DdeQueryStringW", (void*)&trt_DdeQueryStringW},
  {"DdeQueryStringA", (void*)&trt_DdeQueryStringA},
  {"DdeFreeStringHandle", (void*)&trt_DdeFreeStringHandle},
  {"DdeGetLastError", (void*)&trt_DdeGetLastError},
  // run113 Portal/Source-tools os-fallback surface
  {"CharUpperBuffA", (void*)&trt_CharUpperBuffA},
  {"CopyAcceleratorTableA", (void*)&trt_CopyAcceleratorTableA},
  {"CopyAcceleratorTableW", (void*)&trt_CopyAcceleratorTableW},
  {"CreateDialogIndirectParamA", (void*)&trt_CreateDialogIndirectParamA},
  {"CreateDialogIndirectParamW", (void*)&trt_CreateDialogIndirectParamW},
  {"DefFrameProcA", (void*)&trt_DefFrameProcA},
  {"DefFrameProcW", (void*)&trt_DefFrameProcW},
  {"DefMDIChildProcA", (void*)&trt_DefMDIChildProcA},
  {"DefMDIChildProcW", (void*)&trt_DefMDIChildProcW},
};

void trt_u32_gap_register(void) {
  extern void trt_module_register(const char* name, trt_route route,
                                  const trt_named_fn* fns, int count);
  trt_module_register("user32.dll", TRT_ROUTE_BUILTIN, k_u32_gap_fns,
                      (int)(sizeof(k_u32_gap_fns) / sizeof(k_u32_gap_fns[0])));
}

}  // extern "C"
