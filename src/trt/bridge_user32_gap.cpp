// tiramisu/src/trt/bridge_user32_gap.cpp
// Complete user32.dll desktop compatibility surface for Xbox Series X|S UWP.
// Implements monitor/display enumeration (1920x1080@60Hz primary monitor),
// window long slots (distinct per-offset table so GWLP_USERDATA -21 never
// collides with GWL_STYLE -16 / GWL_EXSTYLE -20), window geometry, raw input
// device list, clipboard, keyboard layout/translation, cursor/icon records,
// window properties, touch/pointer stubs, menus, paint/rect helpers, DPI
// awareness, and ANSI/Wide wrappers.
#include "bridge_gdi.h"
#include "bridge_hid.h"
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
#include <unordered_set>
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
    const u16* cls, const u16* title, u32 style, int x, int y,
    int w, int h, void* parent, void* menu, void* inst, void* param);
extern "C" i64 TRT_STDCALL trt_DefWindowProcW(void* hwnd, u32 msg, u64 wp, i64 lp);
extern "C" void* TRT_STDCALL trt_GetActiveWindow(void);
extern "C" int TRT_STDCALL trt_GetMessageW(void* out, void* hwnd, u32 min, u32 max);
extern "C" int TRT_STDCALL trt_IsWindow(void* hwnd);
extern "C" u32 TRT_STDCALL trt_GetModuleFileNameW(void* mod, u16* buf, u32 len);
extern "C" u32 TRT_STDCALL trt_GetModuleFileNameA(void* mod, char* buf, u32 len);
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
                const u16* menu; const u16* name; };
  struct wcw { u32 style; void* proc; i32 cls_x; i32 win_x; void* inst;
               void* icon; void* cursor; void* brush; const u16* menu;
               const u16* name; };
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
                const u16* menu; const u16* name; };
  if (!wcx) return 0;
  const wcxa* ca = (const wcxa*)wcx;
  u16 wname[64] = {};
  if (ca->name && ((uintptr_t)ca->name >> 16) != 0) {
    for (int i = 0; i < 63 && ca->name[i]; ++i) wname[i] = (u16)(u8)ca->name[i];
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
  if (!buf || max_cnt <= 0) { trt_SetLastError(87); return 0; }
  trt_window_info info;
  if ((u64)(uintptr_t)hwnd == 0x00010000ULL) {
    static const char k_desk[] = "Desktop";
    int i = 0;
    for (; k_desk[i] && i < max_cnt - 1; ++i) buf[i] = (u16)k_desk[i];
    buf[i] = 0;
    return i;
  }
  if (!trt_user32_window_info((u64)(uintptr_t)hwnd, &info)) {
    trt_SetLastError(1400);
    return 0;
  }
  int i = 0;
  for (; info.class_name[i] && i < max_cnt - 1; ++i)
    buf[i] = info.class_name[i];
  buf[i] = 0;
  return i;
}
int TRT_STDCALL trt_GetClassNameA(void* hwnd, char* buf, int max_cnt) {
  if (!buf || max_cnt <= 0) { trt_SetLastError(87); return 0; }
  u16 wide[64];
  const int n = trt_GetClassNameW(hwnd, wide, 64);
  if (!n) return 0;
  int i = 0;
  for (; i < n && i < max_cnt - 1; ++i) buf[i] = (char)(wide[i] & 0xFFu);
  buf[i] = 0;
  return i;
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
  u16 wcls[64] = {}, wtitle[64] = {};
  const u16* cls_arg = nullptr;
  if (cls) {
    if (((uintptr_t)cls >> 16) == 0) {
      cls_arg = reinterpret_cast<const u16*>(cls);  // ATOM cast in low 16 bits
    } else {
      for (int i = 0; i < 63 && cls[i]; ++i) wcls[i] = (u16)(u8)cls[i];
      cls_arg = wcls;
    }
  }
  const u16* title_arg = nullptr;
  if (title) {
    for (int i = 0; i < 63 && title[i]; ++i) wtitle[i] = (u16)(u8)title[i];
    title_arg = wtitle;
  }
  return trt_CreateWindowExW(exstyle, cls_arg, title_arg, style, x, y, w, h,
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
  {
    std::lock_guard<std::mutex> lk(g_dlg_int_mu);
    g_dlg_ints[((u64)(uintptr_t)dlg << 32) | (u32)id] = v;
  }
  // A real dialog control shows the number as its text.
  char num[32];
  snprintf(num, sizeof(num), is_signed ? "%d" : "%u",
           is_signed ? (int)(i32)value : value);
  u16 wide[32];
  int i = 0;
  for (; num[i]; ++i) wide[i] = (u8)num[i];
  wide[i] = 0;
  trt_dialog_set_item_text(dlg, id, wide);
  return 1;
}
u32 TRT_STDCALL trt_GetDlgItemInt(void* dlg, int id, int* translated,
                                  int is_signed) {
  if (translated) *translated = 0;
  if (!dlg) return 0;
  u16 text[64] = {};
  const int len = trt_dialog_item_text(dlg, id, text, 64);
  if (len >= 0) {
    int i = 0;
    while (i < len && text[i] == ' ') ++i;
    bool neg = false;
    if (i < len && (text[i] == '-' || text[i] == '+')) neg = text[i++] == '-';
    if (i >= len || text[i] < '0' || text[i] > '9') return 0;
    u64 v = 0;
    for (; i < len && text[i] >= '0' && text[i] <= '9'; ++i)
      v = v * 10 + (u64)(text[i] - '0');
    if (translated) *translated = 1;
    if (is_signed) return (u32)(i32)(neg ? -(i64)v : (i64)v);
    return (u32)v;
  }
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
  if (!numPath || !numMode) return 87;
  const u32 scope = flags & 0x0Fu;
  if (scope != 1u && scope != 2u && scope != 4u) return 87;
  *numPath = 1;
  *numMode = 2;
  return 0;
}
i32 TRT_STDCALL trt_QueryDisplayConfig(u32 flags, u32* numPath, void* pathArr,
                                       u32* numMode, void* modeArr,
                                       void* topologyId) {
  if (!numPath || !numMode || !pathArr || !modeArr) return 87;
  const u32 scope = flags & 0x0Fu;
  if (scope != 1u && scope != 2u && scope != 4u) return 87;
  if (*numPath < 1 || *numMode < 2) { *numPath = 1; *numMode = 2; return 122; }
  memset(pathArr, 0, 72);
  u32* path = (u32*)pathArr;
  path[0] = 1; path[3] = 0; path[4] = 1;
  path[5] = 1; path[7] = 1; path[8] = 1;
  path[9] = 5; path[10] = 1; path[11] = 1;
  path[12] = 60; path[13] = 1; path[14] = 1;
  path[15] = 1; path[16] = 1; path[17] = 1;
  memset(modeArr, 0, 128);
  u32* m0 = (u32*)modeArr;
  m0[0] = 1; m0[1] = 0; m0[2] = 1; m0[4] = 1920; m0[5] = 1080; m0[6] = 4;
  u32* m1 = (u32*)((u8*)modeArr + 64);
  m1[0] = 2; m1[1] = 1; m1[2] = 1; m1[4] = 148500000u;
  m1[6] = 67500u; m1[7] = 1u; m1[8] = 60u; m1[9] = 1u;
  m1[10] = 1920u; m1[11] = 1080u; m1[12] = 2200u; m1[13] = 1125u;
  m1[14] = 16u; m1[15] = 1u;
  *numPath = 1; *numMode = 2;
  if (topologyId) *(u32*)topologyId = 1;
  return 0;
}
i32 TRT_STDCALL trt_DisplayConfigGetDeviceInfo(void* requestPacket) {
  if (!requestPacket) return 87;
  struct dc_hdr { i32 type; u32 size; u32 luid_lo; i32 luid_hi; u32 id; };
  const auto* h = (const dc_hdr*)requestPacket;
  if (h->size < sizeof(dc_hdr)) return 87;
  auto write_wstr = [](u16* dst, size_t cap, const char* s) {
    size_t i = 0;
    for (; s[i] && i + 1 < cap; ++i) dst[i] = (u16)(u8)s[i];
    if (cap > 0) dst[i] = 0;
  };
  if (h->type == 1) {
    if (h->size < sizeof(dc_hdr) + 64) return 122;
    write_wstr((u16*)((u8*)requestPacket + sizeof(dc_hdr)), 32, "\\\\.\\DISPLAY1");
    return 0;
  }
  if (h->type == 2) {
    if (h->size < sizeof(dc_hdr) + 400) return 122;
    u8* base = (u8*)requestPacket + sizeof(dc_hdr);
    memset(base, 0, h->size - sizeof(dc_hdr));
    *(u32*)(base + 0) = 1; *(u32*)(base + 4) = 5;
    *(u16*)(base + 8) = 0x5452; *(u16*)(base + 10) = 1;
    write_wstr((u16*)(base + 16), 64, "Tiramisu Primary Display");
    write_wstr((u16*)(base + 144), 128, "\\\\?\\DISPLAY#TRT0001#1");
    return 0;
  }
  if (h->type == 3) {
    if (h->size < sizeof(dc_hdr) + 8) return 122;
    u32* out = (u32*)((u8*)requestPacket + sizeof(dc_hdr));
    out[0] = 1920; out[1] = 1080;
    return 0;
  }
  if (h->type == 4) {
    if (h->size < sizeof(dc_hdr) + 256) return 122;
    write_wstr((u16*)((u8*)requestPacket + sizeof(dc_hdr)), 128, "\\\\?\\PCI#VEN_1002&DEV_0001");
    return 0;
  }
  return 50;
}
i32 TRT_STDCALL trt_SetDisplayConfig(u32 nPath, void* pPath, u32 nMode, void* pMode, u32 flags) {
  (void)nPath; (void)pPath; (void)nMode; (void)pMode;
  if (flags == 0) return 87;
  return 0;
}

// ---- Raw Input extensions ----
u32 TRT_STDCALL trt_GetRawInputDeviceList(void* list, u32* numDevices, u32 cbSize) {
  struct rid_list { u64 hDevice; u32 dwType; u32 _pad; };
  static_assert(sizeof(rid_list) == 16, "RAWINPUTDEVICELIST Win64 layout");
  if (!numDevices || cbSize != sizeof(rid_list)) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return (u32)-1;
  }
  // Report the synthetic devices backed by Tiramisu's keyboard, pointer
  // and gamepad paths. SDL2/FNA-class engines find controllers ONLY
  // through this list (RawInput HID) -- omitting the pad here is why
  // games with controller support saw no controller at all.
  u32 total = 2;
  for (u32 i = 0; i < 4; ++i) if (trt_pad_connected(i)) ++total;
  if (!list) {
    *numDevices = total;
    return 0;
  }
  if (*numDevices < total) {
    *numDevices = total;
    trt_SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
    return (u32)-1;
  }
  rid_list* out = (rid_list*)list;
  out[0] = {0x00060001ULL, 0 /*RIM_TYPEMOUSE*/, 0};
  out[1] = {0x00060002ULL, 1 /*RIM_TYPEKEYBOARD*/, 0};
  u32 n = 2;
  for (u32 i = 0; i < 4; ++i)
    if (trt_pad_connected(i))
      out[n++] = {0x00060003ULL + i, 2 /*RIM_TYPEHID*/, 0};
  *numDevices = n;
  return n;
}

u32 trt_raw_device_info(void* device, u32 command, void* data,
                        u32* size, bool wide) {
  const auto handle = reinterpret_cast<uintptr_t>(device);
  const bool keyboard = handle == 0x00060002u;
  const bool pad = handle >= 0x00060003u && handle <= 0x00060006u;
  if (!size || (command != 0x20000005u /*RIDI_PREPARSEDDATA*/ &&
                command != 0x20000007u /*RIDI_DEVICENAME*/ &&
                command != 0x2000000bu /*RIDI_DEVICEINFO*/)) {
    trt_SetLastError(87);
    return (u32)-1;
  }
  if (!keyboard && !pad && handle != 0x00060001u) {
    trt_SetLastError(6);
    return (u32)-1;
  }
  if (pad && !trt_pad_connected((u32)(handle - 0x00060003u))) {
    trt_SetLastError(1167);  // ERROR_DEVICE_NOT_CONNECTED
    return (u32)-1;
  }
  if (command == 0x20000007u /*RIDI_DEVICENAME*/) {
    // IG_00 marks an XInput device to SDL2/Rewired/InControl; VID/PID are
    // the Xbox One S controller (045E:02EA) present in every SDL2 mapping
    // database, and the path matches bridge_hid's canonical HID path
    // (index 2+pad) so CreateFileW/SetupAPI/RawInput all correlate.
    char pad_name[160];
    snprintf(pad_name, sizeof(pad_name),
             "\\\\?\\HID#VID_045E&PID_02EA&IG_00#6&%u&0&0000#"
             "{4D1E55B2-F16F-11CF-88CB-001111000030}",
             (unsigned)(2u + (handle - 0x00060003u)));
    const char* name = pad ? pad_name
                           : keyboard ? "Tiramisu Keyboard" : "Tiramisu Mouse";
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
  if (command == 0x20000005u /*RIDI_PREPARSEDDATA*/) {
    // Windows returns an opaque HIDP_PREPARSED_DATA blob that callers hand
    // to HidP_*. bridge_hid's synthesized blob is that same format here.
    const u32 need = trt_hid_preparsed_blob_size();
    const u32 capacity = data ? *size : 0;
    *size = need;
    if (!data) return 0;
    if (capacity < need) {
      trt_SetLastError(122);
      return (u32)-1;
    }
    const u32 hid_index = keyboard ? 0u
                          : pad ? (2u + (u32)(handle - 0x00060003u))
                                : 1u;
    if (!trt_hid_copy_preparsed_blob(hid_index, data)) {
      trt_SetLastError(1167);  // ERROR_DEVICE_NOT_CONNECTED
      return (u32)-1;
    }
    return need;
  }
  // RID_DEVICE_INFO has a two-DWORD header and a six-DWORD union.
  u32 info[8] = {sizeof(info), pad ? 2u : keyboard ? 1u : 0u};
  if (pad) {
    info[2] = 0x045Eu;  // dwVendorId (Microsoft)
    info[3] = 0x02EAu;  // dwProductId (Xbox One S Controller)
    info[4] = 0x0100u;  // dwVersionNumber
    info[5] = 0x0001u | (0x0005u << 16);  // usUsagePage=1, usUsage=5 (gamepad)
  } else if (keyboard) {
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
// R17 window hierarchy/state truthfulness. The previous bodies in this
// section answered from constants: GetParent always NULL, EnumWindows
// only the active window, ChildWindowFromPoint echoed its argument,
// IsZoomed always TRUE, EnableWindow changed nothing, SetWindowRgn
// discarded the region and returned TRUE. Everything below answers
// from the real window records (trt_user32_window_snapshot) plus the
// GWL style slots, and fails with ERROR_INVALID_WINDOW_HANDLE for
// handles that are not windows. Desktop handle 0x10000 is the one
// non-record window; there is no shell window (no explorer), so
// GetShellWindow/GetProgmanWindow/GetTaskmanWindow answer NULL.
namespace {
constexpr u64 k_desktop_hwnd = 0x00010000ULL;
constexpr u32 k_ws_child = 0x40000000u;
constexpr u32 k_ws_visible = 0x10000000u;
constexpr u32 k_ws_minimize = 0x20000000u;
constexpr u32 k_ws_maximize = 0x01000000u;
constexpr u32 k_ws_disabled = 0x08000000u;

bool win_valid(u64 hwnd) {
  return hwnd == k_desktop_hwnd || trt_user32_window_exists(hwnd) != 0;
}
bool win_info(u64 hwnd, trt_window_info* out) {
  if (hwnd == k_desktop_hwnd) {
    memset(out, 0, sizeof(*out));
    out->handle = k_desktop_hwnd;
    int w = 1920, h = 1080;
    trt_display_size(&w, &h);
    out->cx = w; out->cy = h;
    return true;
  }
  return trt_user32_window_info(hwnd, out) != 0;
}
u32 win_style(u64 hwnd) {
  if (hwnd == k_desktop_hwnd) return k_ws_visible;
  return (u32)trt_GetWindowLongW(hwnd, -16 /*GWL_STYLE*/);
}
u32 win_exstyle(u64 hwnd) {
  if (hwnd == k_desktop_hwnd) return 0;
  return (u32)trt_GetWindowLongW(hwnd, -20 /*GWL_EXSTYLE*/);
}
static std::vector<trt_window_info> win_snapshot() {
  const int total = trt_user32_window_snapshot(nullptr, 0);
  std::vector<trt_window_info> wins(total > 0 ? (size_t)total : 0);
  if (total > 0) trt_user32_window_snapshot(wins.data(), total);
  return wins;
}
bool win_is_top_level(const trt_window_info& w) {
  return !(win_style(w.handle) & k_ws_child);
}
bool win_descendant_of(u64 hwnd, u64 ancestor) {
  for (u64 cur = hwnd; cur && cur != k_desktop_hwnd;) {
    trt_window_info info;
    if (!trt_user32_window_info(cur, &info)) return false;
    if (info.parent == ancestor) return true;
    cur = info.parent;
  }
  return false;
}
void win_invalid() { trt_SetLastError(1400); }  // ERROR_INVALID_WINDOW_HANDLE
}  // namespace

int TRT_STDCALL trt_ClientToScreen(void* hwnd, void* lpPoint) {
  if (!lpPoint) { trt_SetLastError(87); return 0; }
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info)) { win_invalid(); return 0; }
  point_i32* pt = (point_i32*)lpPoint;
  pt->x += info.x;
  pt->y += info.y;
  return 1;
}
int TRT_STDCALL trt_ScreenToClient(void* hwnd, void* lpPoint) {
  if (!lpPoint) { trt_SetLastError(87); return 0; }
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info)) { win_invalid(); return 0; }
  point_i32* pt = (point_i32*)lpPoint;
  pt->x -= info.x;
  pt->y -= info.y;
  return 1;
}
int TRT_STDCALL trt_MapWindowPoints(void* hWndFrom, void* hWndTo, void* lpPoints,
                                    u32 cPoints) {
  if (!lpPoints && cPoints) { trt_SetLastError(87); return 0; }
  trt_window_info from{}, to{};
  const u64 fh = (u64)(uintptr_t)hWndFrom, th = (u64)(uintptr_t)hWndTo;
  if (fh && !win_info(fh, &from)) { win_invalid(); return 0; }
  if (th && !win_info(th, &to)) { win_invalid(); return 0; }
  const i32 dx = from.x - to.x, dy = from.y - to.y;
  point_i32* pts = (point_i32*)lpPoints;
  for (u32 i = 0; i < cPoints; ++i) { pts[i].x += dx; pts[i].y += dy; }
  return (int)(((u32)(u16)dy << 16) | (u32)(u16)dx);
}
int TRT_STDCALL trt_GetWindowRect(void* hwnd, void* lpRect) {
  if (!lpRect) { trt_SetLastError(87); return 0; }
  if ((u64)(uintptr_t)hwnd == k_desktop_hwnd) {
    trt_window_info info;
    win_info(k_desktop_hwnd, &info);
    rect_i32* r = (rect_i32*)lpRect;
    *r = {0, 0, info.cx, info.cy};
    return 1;
  }
  if (!trt_user32_window_rect(hwnd, static_cast<i32*>(lpRect))) {
    win_invalid();
    return 0;
  }
  return 1;
}
int TRT_STDCALL trt_GetWindowInfo(void* hwnd,void* out) {
  if (!out || *(u32*)out!=60) { trt_SetLastError(87); return 0; }
  auto* info=(u32*)out;
  i32 rect[4];
  if (!trt_GetWindowRect(hwnd,rect)) { trt_SetLastError(1400); return 0; }
  // Our windows have no non-client border. Report both in screen coordinates.
  memcpy(info+1,rect,16); memcpy(info+5,rect,16);
  info[9]=win_style((u64)(uintptr_t)hwnd);
  info[10]=win_exstyle((u64)(uintptr_t)hwnd);
  info[11]=info[12]=info[13]=info[14]=0;
  return 1;
}
int TRT_STDCALL trt_GetWindowPlacement(void* hwnd, void* lpwndpl) {
  struct wndpl {
    u32 length; u32 flags; u32 showCmd;
    point_i32 ptMin; point_i32 ptMax; rect_i32 rcNormal;
  };
  wndpl* p = (wndpl*)lpwndpl;
  if (!p || p->length != sizeof(wndpl)) { trt_SetLastError(87); return 0; }
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info)) { win_invalid(); return 0; }
  const u32 style = win_style(info.handle);
  p->flags = 0;
  p->showCmd = (style & k_ws_minimize) ? 2 /*SW_SHOWMINIMIZED*/
               : (style & k_ws_maximize) ? 3 /*SW_SHOWMAXIMIZED*/
               : (style & k_ws_visible) ? 1 /*SW_SHOWNORMAL*/ : 0 /*SW_HIDE*/;
  p->ptMin = {-1, -1};
  p->ptMax = {0, 0};
  p->rcNormal = {info.x, info.y, info.x + info.cx, info.y + info.cy};
  return 1;
}
extern "C" int TRT_STDCALL trt_ShowWindow(void* hwnd, int cmd);
int TRT_STDCALL trt_SetWindowPlacement(void* hwnd, const void* lpwndpl) {
  struct wndpl {
    u32 length; u32 flags; u32 showCmd;
    point_i32 ptMin; point_i32 ptMax; rect_i32 rcNormal;
  };
  const wndpl* p = (const wndpl*)lpwndpl;
  if (!p || p->length != sizeof(wndpl)) { trt_SetLastError(87); return 0; }
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info) ||
      info.handle == k_desktop_hwnd) { win_invalid(); return 0; }
  const rect_i32& r = p->rcNormal;
  if (r.r > r.l && r.b > r.t)
    trt_SetWindowPos(hwnd, nullptr, r.l, r.t, r.r - r.l, r.b - r.t,
                     0x0004 /*SWP_NOZORDER*/ | 0x0010 /*SWP_NOACTIVATE*/);
  trt_ShowWindow(hwnd, (int)p->showCmd);
  return 1;
}
void* TRT_STDCALL trt_GetParent(void* hwnd) {
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info)) { win_invalid(); return nullptr; }
  if (info.handle == k_desktop_hwnd) return nullptr;
  // WS_CHILD: parent. Top-level: owner (NULL when unowned). A parent of
  // the desktop handle reads back as NULL, as on Windows.
  if (!info.parent || info.parent == k_desktop_hwnd) return nullptr;
  return (void*)(uintptr_t)info.parent;
}
void* TRT_STDCALL trt_SetParent(void* child, void* newParent) {
  const u64 ch = (u64)(uintptr_t)child;
  const u64 np = (u64)(uintptr_t)newParent;
  trt_window_info info;
  if (!win_info(ch, &info) || ch == k_desktop_hwnd) {
    win_invalid();
    return nullptr;
  }
  if (np && !win_valid(np)) { win_invalid(); return nullptr; }
  void* prev = trt_GetParent(child);
  if (!trt_user32_window_set_parent(ch, np)) {
    trt_SetLastError(87);  // cycle / self-parent
    return nullptr;
  }
  // Windows does not rewrite WS_CHILD/WS_POPUP for the caller; the
  // style stays as the guest set it. WM_PARENTNOTIFY is not sent
  // (no parent-notification model); the tree itself is real.
  trt_SetLastError(0);
  return prev;
}
void* TRT_STDCALL trt_GetAncestor(void* hwnd, u32 gaFlags) {
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info)) { win_invalid(); return nullptr; }
  if (gaFlags == 1 /*GA_PARENT*/) return trt_GetParent(hwnd);
  if (gaFlags != 2 /*GA_ROOT*/ && gaFlags != 3 /*GA_ROOTOWNER*/) {
    trt_SetLastError(87);
    return nullptr;
  }
  u64 cur = info.handle;
  for (;;) {
    trt_window_info ci;
    if (!win_info(cur, &ci) || !ci.parent || ci.parent == k_desktop_hwnd)
      break;
    if (gaFlags == 2 && !(win_style(cur) & k_ws_child)) break;
    cur = ci.parent;
  }
  return (void*)(uintptr_t)cur;
}
void* TRT_STDCALL trt_GetDesktopWindow(void) {
  return (void*)(uintptr_t)k_desktop_hwnd;
}
void* TRT_STDCALL trt_GetShellWindow(void) {
  return nullptr;  // no explorer shell on console; never fake one
}
int TRT_STDCALL trt_IsIconic(void* hwnd) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  return (win_style(hv) & k_ws_minimize) ? 1 : 0;
}
int TRT_STDCALL trt_IsZoomed(void* hwnd) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  return (win_style(hv) & k_ws_maximize) ? 1 : 0;
}
int TRT_STDCALL trt_IsWindowUnicode(void* hwnd) {
  // Window records are created through the W path (A entry points
  // convert), so a real record is a Unicode window; anything else is
  // not a window at all.
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  return 1;
}
int TRT_STDCALL trt_IsWindowEnabled(void* hwnd) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  return (win_style(hv) & k_ws_disabled) ? 0 : 1;
}
int TRT_STDCALL trt_EnableWindow(void* hwnd, int bEnable) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv) || hv == k_desktop_hwnd) { win_invalid(); return 0; }
  const u32 style = win_style(hv);
  const int was_disabled = (style & k_ws_disabled) ? 1 : 0;
  const u32 next = bEnable ? (style & ~k_ws_disabled)
                           : (style | k_ws_disabled);
  if (next != style) {
    trt_SetWindowLongW(hv, -16 /*GWL_STYLE*/, (i32)next);
    trt_PostMessageW(hwnd, 0x000A /*WM_ENABLE*/, bEnable ? 1 : 0, 0);
  }
  return was_disabled;  // nonzero if previously disabled
}
int TRT_STDCALL trt_IsChild(void* parent, void* hwnd) {
  const u64 ph = (u64)(uintptr_t)parent, hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(ph) || !win_valid(hv)) { win_invalid(); return 0; }
  if (ph == k_desktop_hwnd) return hv != k_desktop_hwnd ? 1 : 0;
  return win_descendant_of(hv, ph) ? 1 : 0;
}
namespace {
// Topmost (last in z order) window whose rect contains the point.
// Children are stored in parent coordinates only when the guest
// created them that way; our records keep the creation x/y verbatim,
// so hit-testing uses the same coordinates GetWindowRect reports.
bool win_contains(const trt_window_info& w, i32 px, i32 py) {
  return px >= w.x && px < w.x + w.cx && py >= w.y && py < w.y + w.cy;
}
}  // namespace
void* TRT_STDCALL trt_WindowFromPoint(u64 pt) {
  const i32 px = (i32)(i16)(pt & 0xFFFFu);
  const i32 py = (i32)(i16)((pt >> 16) & 0xFFFFu);
  const auto wins = win_snapshot();
  for (size_t i = wins.size(); i > 0; --i) {
    const trt_window_info& w = wins[i - 1];
    if (!win_is_top_level(w)) continue;
    if (!(win_style(w.handle) & k_ws_visible)) continue;
    if (win_contains(w, px, py)) return (void*)(uintptr_t)w.handle;
  }
  trt_window_info desk;
  win_info(k_desktop_hwnd, &desk);
  if (px >= 0 && py >= 0 && px < desk.cx && py < desk.cy)
    return (void*)(uintptr_t)k_desktop_hwnd;
  return nullptr;
}
namespace {
void* child_from_point(void* hwnd, u64 pt, u32 flags, bool real) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  trt_window_info parent;
  if (!win_info(hv, &parent)) { win_invalid(); return nullptr; }
  const i32 px = (i32)(i16)(pt & 0xFFFFu);
  const i32 py = (i32)(i16)((pt >> 16) & 0xFFFFu);
  const auto wins = win_snapshot();
  for (size_t i = wins.size(); i > 0; --i) {
    const trt_window_info& w = wins[i - 1];
    if (w.parent != hv) continue;
    const u32 style = win_style(w.handle);
    if (!real) {
      if ((flags & 0x0001 /*CWP_SKIPINVISIBLE*/) &&
          !(style & k_ws_visible)) continue;
      if ((flags & 0x0002 /*CWP_SKIPDISABLED*/) &&
          (style & k_ws_disabled)) continue;
      if ((flags & 0x0004 /*CWP_SKIPTRANSPARENT*/) &&
          (win_exstyle(w.handle) & 0x00000020u /*WS_EX_TRANSPARENT*/))
        continue;
    }
    if (win_contains(w, px, py)) return (void*)(uintptr_t)w.handle;
  }
  // No child contains the point: Windows returns the parent itself
  // when the point is inside it, NULL when it is not.
  return win_contains(parent, px, py) ? hwnd : nullptr;
}
}  // namespace
void* TRT_STDCALL trt_ChildWindowFromPoint(void* hwnd, u64 pt) {
  return child_from_point(hwnd, pt, 0, false);
}
void* TRT_STDCALL trt_ChildWindowFromPointEx(void* hwnd, u64 pt, u32 flags) {
  return child_from_point(hwnd, pt, flags, false);
}
void* TRT_STDCALL trt_RealChildWindowFromPoint(void* hwnd, u64 pt) {
  return child_from_point(hwnd, pt, 0, true);
}

using wnd_enum_proc_t = int(TRT_GUEST_ABI*)(void* hwnd, i64 lParam);
int TRT_STDCALL trt_EnumWindows(void* lpEnumFunc, i64 lParam) {
  if (!lpEnumFunc) { trt_SetLastError(87); return 0; }
  const auto wins = win_snapshot();
  for (const trt_window_info& w : wins) {
    if (!win_is_top_level(w)) continue;
    if (!((wnd_enum_proc_t)lpEnumFunc)((void*)(uintptr_t)w.handle, lParam))
      return 0;  // callback asked to stop; last error is the guest's
  }
  return 1;
}
int TRT_STDCALL trt_EnumChildWindows(void* parent, void* lpEnumFunc, i64 lParam) {
  if (!lpEnumFunc) { trt_SetLastError(87); return 0; }
  const u64 ph = (u64)(uintptr_t)parent;
  if (ph && !win_valid(ph)) { win_invalid(); return 0; }
  const auto wins = win_snapshot();
  for (const trt_window_info& w : wins) {
    const bool member = !ph || ph == k_desktop_hwnd
                            ? win_is_top_level(w)
                            : win_descendant_of(w.handle, ph);
    if (!member) continue;
    if (!((wnd_enum_proc_t)lpEnumFunc)((void*)(uintptr_t)w.handle, lParam))
      return 0;
  }
  return 1;
}
int TRT_STDCALL trt_EnumThreadWindows(u32 dwThreadId, void* lpfn, i64 lParam) {
  if (!lpfn) { trt_SetLastError(87); return 0; }
  const auto wins = win_snapshot();
  for (const trt_window_info& w : wins) {
    if (w.thread_id != dwThreadId) continue;
    if (!win_is_top_level(w)) continue;
    if (!((wnd_enum_proc_t)lpfn)((void*)(uintptr_t)w.handle, lParam))
      return 0;
  }
  return 1;
}
extern "C" u32 TRT_STDCALL trt_GetCurrentThreadId(void);
u32 TRT_STDCALL trt_GetWindowThreadProcessId(void* hwnd, u32* lpdwProcessId) {
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info)) {
    win_invalid();
    if (lpdwProcessId) *lpdwProcessId = 0;
    return 0;
  }
  if (lpdwProcessId) *lpdwProcessId = trt_GetCurrentProcessId();
  return info.handle == k_desktop_hwnd ? trt_GetCurrentThreadId()
                                       : info.thread_id;
}
void* TRT_STDCALL trt_GetWindow(void* hwnd, u32 uCmd) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  trt_window_info info;
  if (!win_info(hv, &info)) { win_invalid(); return nullptr; }
  const auto wins = win_snapshot();
  // Sibling set: same parent (top-level windows are siblings under the
  // desktop). Snapshot order is z order, first = bottom.
  auto sibling = [&](const trt_window_info& w) {
    return (w.parent == info.parent) ||
           (win_is_top_level(w) && win_is_top_level(info) &&
            (!w.parent || w.parent == k_desktop_hwnd) &&
            (!info.parent || info.parent == k_desktop_hwnd));
  };
  switch (uCmd) {
    case 0 /*GW_HWNDFIRST*/:
    case 1 /*GW_HWNDLAST*/: {
      const trt_window_info* found = nullptr;
      for (const trt_window_info& w : wins) {
        if (!sibling(w)) continue;
        found = &w;
        if (uCmd == 0) break;
      }
      return found ? (void*)(uintptr_t)found->handle : nullptr;
    }
    case 2 /*GW_HWNDNEXT*/:
    case 3 /*GW_HWNDPREV*/: {
      for (size_t i = 0; i < wins.size(); ++i) {
        if (wins[i].handle != hv) continue;
        if (uCmd == 2) {
          for (size_t j = i + 1; j < wins.size(); ++j)
            if (sibling(wins[j])) return (void*)(uintptr_t)wins[j].handle;
        } else {
          for (size_t j = i; j > 0; --j)
            if (sibling(wins[j - 1])) return (void*)(uintptr_t)wins[j - 1].handle;
        }
        return nullptr;
      }
      return nullptr;
    }
    case 4 /*GW_OWNER*/:
      return win_is_top_level(info) ? trt_GetParent(hwnd) : nullptr;
    case 5 /*GW_CHILD*/: {
      const trt_window_info* found = nullptr;
      for (const trt_window_info& w : wins)
        if (w.parent == hv) found = &w;  // topmost child
      return found ? (void*)(uintptr_t)found->handle : nullptr;
    }
    default:
      trt_SetLastError(87);
      return nullptr;
  }
}
void* TRT_STDCALL trt_GetTopWindow(void* hwnd) {
  if (!hwnd) {
    const auto wins = win_snapshot();
    const trt_window_info* found = nullptr;
    for (const trt_window_info& w : wins)
      if (win_is_top_level(w)) found = &w;
    return found ? (void*)(uintptr_t)found->handle : nullptr;
  }
  return trt_GetWindow(hwnd, 5 /*GW_CHILD*/);
}
extern "C" void* TRT_STDCALL trt_SetFocus(void* hwnd);
int TRT_STDCALL trt_BringWindowToTop(void* hwnd) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv) || hv == k_desktop_hwnd) { win_invalid(); return 0; }
  if (!trt_user32_window_raise(hv)) { win_invalid(); return 0; }
  return 1;
}
void* TRT_STDCALL trt_SetActiveWindow(void* hwnd) {
  void* prev = trt_GetActiveWindow();
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv) || hv == k_desktop_hwnd) { win_invalid(); return nullptr; }
  trt_user32_window_raise(hv);
  trt_SetFocus(hwnd);
  return prev;
}
int TRT_STDCALL trt_AllowSetForegroundWindow(u32 dwProcessId) {
  // Single guest process: granting foreground rights to itself (or
  // ASFW_ANY=-1) is real; any other pid does not exist here.
  if (dwProcessId == 0xFFFFFFFFu ||
      dwProcessId == trt_GetCurrentProcessId())
    return 1;
  trt_SetLastError(87);
  return 0;
}
namespace {
std::atomic<int> g_foreground_locked{0};
}
int TRT_STDCALL trt_LockSetForegroundWindow(u32 uLockCode) {
  if (uLockCode == 1 /*LSFW_LOCK*/) { g_foreground_locked = 1; return 1; }
  if (uLockCode == 2 /*LSFW_UNLOCK*/) { g_foreground_locked = 0; return 1; }
  trt_SetLastError(87);
  return 0;
}
int TRT_STDCALL trt_FlashWindowEx(void* pfwi) {
  // No taskbar/caption to flash on console. Validate the struct and
  // report the documented return (was the window active?) without
  // claiming a visual flash happened.
  struct flashwinfo { u32 cbSize; void* hwnd; u32 dwFlags; u32 uCount; u32 dwTimeout; };
  const flashwinfo* f = (const flashwinfo*)pfwi;
  if (!f || f->cbSize < 20) { trt_SetLastError(87); return 0; }  // PE32=20, PE64=24
  if (!win_valid((u64)(uintptr_t)f->hwnd)) { win_invalid(); return 0; }
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: FlashWindowEx -> no taskbar on console (not flashed)");
  return trt_GetActiveWindow() == f->hwnd ? 1 : 0;
}
int TRT_STDCALL trt_FlashWindow(void* hwnd, int bInvert) {
  (void)bInvert;
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: FlashWindow -> no taskbar on console (not flashed)");
  return trt_GetActiveWindow() == hwnd ? 1 : 0;
}
int TRT_STDCALL trt_ShowWindowAsync(void* hwnd, int nCmdShow) {
  // Same guest thread owns every window, so async show is a direct
  // show; the state change itself is real either way.
  return trt_ShowWindow(hwnd, nCmdShow);
}
struct layered_attr_rec { u32 key; u8 alpha; u32 flags; };
static std::mutex g_lwa_mu;
static std::unordered_map<uintptr_t, layered_attr_rec> g_lwa_map;
int TRT_STDCALL trt_SetLayeredWindowAttributes(void* hwnd, u32 crKey, u8 bAlpha, u32 dwFlags) {
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  std::lock_guard<std::mutex> lk(g_lwa_mu);
  g_lwa_map[(uintptr_t)hwnd] = {crKey, bAlpha, dwFlags};
  return 1;
}
int TRT_STDCALL trt_GetLayeredWindowAttributes(void* hwnd, u32* pcrKey, u8* pbAlpha, u32* pdwFlags) {
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  std::lock_guard<std::mutex> lk(g_lwa_mu);
  const auto it = g_lwa_map.find((uintptr_t)hwnd);
  if (it == g_lwa_map.end()) { trt_SetLastError(87); return 0; }
  if (pcrKey) *pcrKey = it->second.key;
  if (pbAlpha) *pbAlpha = it->second.alpha;
  if (pdwFlags) *pdwFlags = it->second.flags;
  return 1;
}
int TRT_STDCALL trt_UpdateLayeredWindow(void* hwnd, void* hdcDst, void* pptDst,
                                        void* psize, void* hdcSrc, void* pptSrc,
                                        u32 crKey, void* pblend, u32 dwFlags) {
  (void)hdcDst; (void)pptDst; (void)psize; (void)hdcSrc;
  (void)pptSrc; (void)crKey; (void)pblend; (void)dwFlags;
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  // No layered compositor uploads a guest DC to the swapchain, so the
  // pixels would never reach the screen. Named failure, never TRUE.
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: UpdateLayeredWindow -> ERROR_NOT_SUPPORTED (no layered compositor)");
  trt_SetLastError(50);  // ERROR_NOT_SUPPORTED
  return 0;
}
// Window regions are real GDI region objects kept per window.
// SetWindowRgn takes ownership (Windows deletes the region when the
// window is destroyed or the region replaced); GetWindowRgn copies.
namespace {
std::mutex g_win_rgn_mu;
std::unordered_map<u64, void*> g_win_rgn;
extern "C" int TRT_GUEST_ABI trt_CombineRgn(void* dst, void* s1, void* s2, int mode);
extern "C" int TRT_GUEST_ABI trt_GetRgnBox(void* hrgn, void* lprc);
extern "C" int TRT_GUEST_ABI trt_DeleteObject(void* hobj);
}  // namespace
int TRT_STDCALL trt_SetWindowRgn(void* hwnd, void* hRgn, int bRedraw) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv) || hv == k_desktop_hwnd) { win_invalid(); return 0; }
  void* old = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_win_rgn_mu);
    const auto it = g_win_rgn.find(hv);
    if (it != g_win_rgn.end()) old = it->second;
    if (hRgn) g_win_rgn[hv] = hRgn;
    else g_win_rgn.erase(hv);
  }
  if (old && old != hRgn) trt_DeleteObject(old);
  if (bRedraw) trt_user32_invalidate(hwnd, nullptr);
  return 1;
}
int TRT_STDCALL trt_GetWindowRgn(void* hwnd, void* hRgn) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }  // ERROR
  if (!hRgn) { trt_SetLastError(87); return 0; }
  std::lock_guard<std::mutex> lk(g_win_rgn_mu);
  const auto it = g_win_rgn.find(hv);
  if (it == g_win_rgn.end()) return 0;  // ERROR: no window region set
  return trt_CombineRgn(hRgn, it->second, nullptr, 5 /*RGN_COPY*/);
}
int TRT_STDCALL trt_GetWindowRgnBox(void* hwnd, void* lprc) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  if (!lprc) { trt_SetLastError(87); return 0; }
  std::lock_guard<std::mutex> lk(g_win_rgn_mu);
  const auto it = g_win_rgn.find(hv);
  if (it == g_win_rgn.end()) {
    // No region: the box is the window rect, type SIMPLEREGION.
    return trt_GetWindowRect(hwnd, lprc) ? 2 /*SIMPLEREGION*/ : 0;
  }
  return trt_GetRgnBox(it->second, lprc);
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
static std::mutex g_cb_mu;
static std::vector<std::pair<u32, void*>> g_cb_formats;
static std::vector<std::pair<u32, std::string>> g_cb_reg_names;
static u32 g_cb_next_reg_fmt = 0xC000u;
static u32 g_cb_seq = 1;
static void* g_cb_owner = nullptr;
static void* g_cb_open_hwnd = nullptr;
static bool g_cb_is_open = false;

static u32 cb_register_name_locked(const std::string& name) {
  if (name.empty()) { trt_SetLastError(87); return 0; }
  for (const auto& kv : g_cb_reg_names) {
    if (kv.second.size() == name.size()) {
      bool eq = true;
      for (size_t i = 0; i < name.size(); ++i) {
        char a = kv.second[i], b = name[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) { eq = false; break; }
      }
      if (eq) return kv.first;
    }
  }
  if (g_cb_next_reg_fmt > 0xFFFFu) { trt_SetLastError(8); return 0; }
  const u32 id = g_cb_next_reg_fmt++;
  g_cb_reg_names.push_back({id, name});
  return id;
}
int TRT_STDCALL trt_OpenClipboard(void* hwndNewOwner) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  g_cb_open_hwnd = hwndNewOwner; g_cb_is_open = true;
  return 1;
}
int TRT_STDCALL trt_CloseClipboard(void) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  g_cb_open_hwnd = nullptr; g_cb_is_open = false;
  return 1;
}
int TRT_STDCALL trt_EmptyClipboard(void) {
  { std::lock_guard<std::mutex> lk(g_cb_mu);
    g_cb_formats.clear(); g_cb_owner = g_cb_open_hwnd; ++g_cb_seq; }
  changed_clipboard();
  return 1;
}
void* TRT_STDCALL trt_GetClipboardData(u32 uFormat) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  for (const auto& kv : g_cb_formats) if (kv.first == uFormat) return kv.second;
  return nullptr;
}
void* TRT_STDCALL trt_SetClipboardData(u32 uFormat, void* hMem) {
  { std::lock_guard<std::mutex> lk(g_cb_mu);
    bool updated = false;
    for (auto& kv : g_cb_formats) {
      if (kv.first == uFormat) { kv.second = hMem; updated = true; break; }
    }
    if (!updated) g_cb_formats.push_back({uFormat, hMem});
    ++g_cb_seq; }
  changed_clipboard();
  return hMem;
}
int TRT_STDCALL trt_IsClipboardFormatAvailable(u32 format) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  for (const auto& kv : g_cb_formats) if (kv.first == format) return 1;
  return 0;
}
u32 TRT_STDCALL trt_RegisterClipboardFormatW(const u16* lpszFormat) {
  if (!lpszFormat || !lpszFormat[0]) { trt_SetLastError(87); return 0; }
  std::string s;
  for (size_t i = 0; i < 256 && lpszFormat[i]; ++i) s.push_back((char)(lpszFormat[i] & 0x7Fu));
  std::lock_guard<std::mutex> lk(g_cb_mu);
  return cb_register_name_locked(s);
}
u32 TRT_STDCALL trt_RegisterClipboardFormatA(const char* lpszFormat) {
  if (!lpszFormat || !lpszFormat[0]) { trt_SetLastError(87); return 0; }
  std::string s(lpszFormat, strnlen(lpszFormat, 256));
  std::lock_guard<std::mutex> lk(g_cb_mu);
  return cb_register_name_locked(s);
}
int TRT_STDCALL trt_CountClipboardFormats(void) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  return (int)g_cb_formats.size();
}
u32 TRT_STDCALL trt_EnumClipboardFormats(u32 format) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  if (g_cb_formats.empty()) { trt_SetLastError(0); return 0; }
  if (format == 0) return g_cb_formats[0].first;
  for (size_t i = 0; i < g_cb_formats.size(); ++i) {
    if (g_cb_formats[i].first == format) {
      if (i + 1 < g_cb_formats.size()) return g_cb_formats[i + 1].first;
      trt_SetLastError(0); return 0;
    }
  }
  trt_SetLastError(0); return 0;
}
u32 TRT_STDCALL trt_GetClipboardSequenceNumber(void) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  return g_cb_seq;
}
void* TRT_STDCALL trt_GetClipboardOwner(void) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  return g_cb_owner;
}
void* TRT_STDCALL trt_GetOpenClipboardWindow(void) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  return g_cb_is_open ? g_cb_open_hwnd : nullptr;
}
void* TRT_STDCALL trt_GetClipboardViewer(void) {
  std::lock_guard<std::mutex> lock(controls_mu);
  return viewers.empty() ? nullptr : viewers.front();
}
int TRT_STDCALL trt_GetPriorityClipboardFormat(const u32* list, int cFormats) {
  std::lock_guard<std::mutex> lk(g_cb_mu);
  if (g_cb_formats.empty()) return 0;
  if (!list || cFormats <= 0) return -1;
  for (int i = 0; i < cFormats; ++i)
    for (const auto& kv : g_cb_formats)
      if (kv.first == list[i]) return (int)list[i];
  return -1;
}
int TRT_STDCALL trt_GetUpdatedClipboardFormats(u32* out, u32 cFormats, u32* pcOut) {
  if (!pcOut) { trt_SetLastError(87); return 0; }
  std::lock_guard<std::mutex> lk(g_cb_mu);
  const u32 n = (u32)g_cb_formats.size();
  *pcOut = n;
  if (n > cFormats) { trt_SetLastError(122); return 0; }
  if (out) for (u32 i = 0; i < n; ++i) out[i] = g_cb_formats[i].first;
  return 1;
}
int TRT_STDCALL trt_AddClipboardFormatListener(void* hwnd) { (void)hwnd; return 1; }
int TRT_STDCALL trt_RemoveClipboardFormatListener(void* hwnd) { (void)hwnd; return 1; }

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
// ToAsciiEx(vk, scan, keyState, lpChar, flags, hkl): 6 args. (b12-t3's
// 4-arg code-page version was not this API and was not ported.)
int TRT_STDCALL trt_ToAsciiEx(u32 uVirtKey, u32 uScanCode,
                              const u8* lpKeyState, u16* lpChar, u32 uFlags,
                              void* dwhkl) {
  (void)dwhkl;
  return trt_ToAscii(uVirtKey, uScanCode, lpKeyState, lpChar, uFlags);
}
i16 TRT_STDCALL trt_VkKeyScanW(u16 ch) {
  return trt_char_to_vk_scan(ch);
}
i16 TRT_STDCALL trt_VkKeyScanA(char ch) {
  return trt_VkKeyScanW((u16)(u8)ch);
}
static const char* scan_code_key_name(u32 scan, bool ext) {
  if (ext) {
    switch (scan) {
      case 0x1C: return "Num Enter"; case 0x1D: return "Right Ctrl";
      case 0x35: return "Num /"; case 0x37: return "Prnt Scrn"; case 0x38: return "Right Alt";
      case 0x47: return "Home"; case 0x48: return "Up"; case 0x49: return "Page Up";
      case 0x4B: return "Left"; case 0x4D: return "Right"; case 0x4F: return "End";
      case 0x50: return "Down"; case 0x51: return "Page Down";
      case 0x52: return "Insert"; case 0x53: return "Delete";
      default: break;
    }
  }
  switch (scan) {
    case 0x01: return "Esc"; case 0x02: return "1"; case 0x03: return "2"; case 0x04: return "3";
    case 0x05: return "4"; case 0x06: return "5"; case 0x07: return "6"; case 0x08: return "7";
    case 0x09: return "8"; case 0x0A: return "9"; case 0x0B: return "0"; case 0x0C: return "-";
    case 0x0D: return "="; case 0x0E: return "Backspace"; case 0x0F: return "Tab";
    case 0x10: return "Q"; case 0x11: return "W"; case 0x12: return "E"; case 0x13: return "R";
    case 0x14: return "T"; case 0x15: return "Y"; case 0x16: return "U"; case 0x17: return "I";
    case 0x18: return "O"; case 0x19: return "P"; case 0x1A: return "["; case 0x1B: return "]";
    case 0x1C: return "Enter"; case 0x1D: return "Ctrl"; case 0x1E: return "A"; case 0x1F: return "S";
    case 0x20: return "D"; case 0x21: return "F"; case 0x22: return "G"; case 0x23: return "H";
    case 0x24: return "J"; case 0x25: return "K"; case 0x26: return "L"; case 0x27: return ";";
    case 0x28: return "'"; case 0x29: return "`"; case 0x2A: return "Shift"; case 0x2B: return "\\";
    case 0x2C: return "Z"; case 0x2D: return "X"; case 0x2E: return "C"; case 0x2F: return "V";
    case 0x30: return "B"; case 0x31: return "N"; case 0x32: return "M"; case 0x33: return ",";
    case 0x34: return "."; case 0x35: return "/"; case 0x36: return "Right Shift";
    case 0x37: return "Num *"; case 0x38: return "Alt"; case 0x39: return "Space";
    case 0x3A: return "Caps Lock"; case 0x3B: return "F1"; case 0x3C: return "F2"; case 0x3D: return "F3";
    case 0x3E: return "F4"; case 0x3F: return "F5"; case 0x40: return "F6"; case 0x41: return "F7";
    case 0x42: return "F8"; case 0x43: return "F9"; case 0x44: return "F10"; case 0x45: return "Num Lock";
    case 0x46: return "Scroll Lock"; case 0x47: return "Num 7"; case 0x48: return "Num 8";
    case 0x49: return "Num 9"; case 0x4A: return "Num -"; case 0x4B: return "Num 4";
    case 0x4C: return "Num 5"; case 0x4D: return "Num 6"; case 0x4E: return "Num +";
    case 0x4F: return "Num 1"; case 0x50: return "Num 2"; case 0x51: return "Num 3";
    case 0x52: return "Num 0"; case 0x53: return "Num Del"; case 0x57: return "F11"; case 0x58: return "F12";
    default: return "Key";
  }
}
int TRT_STDCALL trt_GetKeyNameTextA(i32 lParam, char* lpString, int cchSize) {
  if (!lpString || cchSize <= 0) return 0;
  const char* name = scan_code_key_name(((u32)lParam >> 16) & 0xFFu, (((u32)lParam >> 24) & 1u) != 0);
  const int n = snprintf(lpString, (size_t)cchSize, "%s", name);
  return n < cchSize ? n : cchSize - 1;
}
int TRT_STDCALL trt_GetKeyNameTextW(i32 lParam, u16* lpString, int cchSize) {
  if (!lpString || cchSize <= 0) return 0;
  char narrow[32];
  const int n = trt_GetKeyNameTextA(lParam, narrow, (int)sizeof(narrow));
  const int copy = n < cchSize - 1 ? n : cchSize - 1;
  for (int i = 0; i < copy; ++i) lpString[i] = (u16)(u8)narrow[i];
  lpString[copy] = 0;
  return copy;
}
static void* g_current_hkl = (void*)(uintptr_t)0x04090409ULL;
static u32 g_current_klid = 0x00000409u;
static bool parse_klid_chars(const u32* chars, u32* langid_out) {
  u32 val = 0;
  for (int i = 0; i < 8; ++i) {
    u32 c = chars[i];
    u32 d = 0;
    if (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10u;
    else if (c >= 'A' && c <= 'F') d = c - 'A' + 10u;
    else return false;
    val = (val << 4) | d;
  }
  if (chars[8] != 0) return false;
  u32 langid = val & 0xFFFFu;
  if (langid == 0) return false;
  *langid_out = val;
  return true;
}
static bool parse_klid_a(const char* klid, u32* klid_out) {
  if (!klid) return false;
  u32 chars[9] = {};
  for (int i = 0; i < 9 && klid[i]; ++i) chars[i] = (u32)(u8)klid[i];
  return parse_klid_chars(chars, klid_out);
}
static bool parse_klid_w(const u16* klid, u32* klid_out) {
  if (!klid) return false;
  u32 chars[9] = {};
  for (int i = 0; i < 9 && klid[i]; ++i) chars[i] = (u32)klid[i];
  return parse_klid_chars(chars, klid_out);
}
// HKL for a KLID: default layout of a language is (langid<<16)|langid;
// alternate layouts (KLID high word nonzero) get the 0xF000 device range,
// matching Windows (e.g. KLID 00010409 -> HKL 0xF0010409).
static void* hkl_for_klid(u32 klid) {
  u32 langid = klid & 0xFFFFu;
  u32 variant = (klid >> 16) & 0xFFFFu;
  u32 hi = variant ? (0xF000u | variant) : langid;
  return (void*)(uintptr_t)((hi << 16) | langid);
}
static std::unordered_set<void*> g_loaded_hkls;
static std::mutex g_loaded_hkls_mu;

void* TRT_STDCALL trt_LoadKeyboardLayoutA(const char* klid, u32 flags) {
  u32 klid_val = 0;
  if (!parse_klid_a(klid, &klid_val)) { trt_SetLastError(87); return nullptr; }
  void* hkl = hkl_for_klid(klid_val);
  {
    std::lock_guard<std::mutex> lk(g_loaded_hkls_mu);
    g_loaded_hkls.insert(hkl);
  }
  if (flags & 0x1u) { g_current_hkl = hkl; g_current_klid = klid_val; }
  return hkl;
}
void* TRT_STDCALL trt_LoadKeyboardLayoutW(const u16* klid, u32 flags) {
  u32 klid_val = 0;
  if (!parse_klid_w(klid, &klid_val)) { trt_SetLastError(87); return nullptr; }
  void* hkl = hkl_for_klid(klid_val);
  {
    std::lock_guard<std::mutex> lk(g_loaded_hkls_mu);
    g_loaded_hkls.insert(hkl);
  }
  if (flags & 0x1u) { g_current_hkl = hkl; g_current_klid = klid_val; }
  return hkl;
}
int TRT_STDCALL trt_UnloadKeyboardLayout(void* hkl) {
  if (!hkl) { trt_SetLastError(87); return 0; }
  std::lock_guard<std::mutex> lk(g_loaded_hkls_mu);
  auto it = g_loaded_hkls.find(hkl);
  if (it == g_loaded_hkls.end()) {
    trt_SetLastError(87);
    return 0;
  }
  g_loaded_hkls.erase(it);
  if (g_current_hkl == hkl) {
    g_current_hkl = (void*)(uintptr_t)0x04090409u;
    g_current_klid = 0x0409u;
  }
  return 1;
}
int TRT_STDCALL trt_GetKeyboardLayoutNameA(char* pwszKLID) {
  if (!pwszKLID) return 0;
  snprintf(pwszKLID, 9, "%08X", g_current_klid);
  return 1;
}
int TRT_STDCALL trt_GetKeyboardLayoutNameW(u16* pwszKLID) {
  if (!pwszKLID) return 0;
  char narrow[9];
  trt_GetKeyboardLayoutNameA(narrow);
  for (int i = 0; i < 9; ++i) pwszKLID[i] = (u16)(u8)narrow[i];
  return 1;
}
int TRT_STDCALL trt_GetKeyboardLayoutList(int nBuff, void** lpList) {
  if (nBuff == 0 || !lpList) return 1;
  lpList[0] = g_current_hkl;
  return 1;
}
void* TRT_STDCALL trt_ActivateKeyboardLayout(void* hkl, u32 Flags) {
  (void)Flags;
  void* prev = g_current_hkl;
  if (hkl) {
    g_current_hkl = hkl;
    u32 v = (u32)(uintptr_t)hkl;
    u32 langid = v & 0xFFFFu;
    u32 hi = (v >> 16) & 0xFFFFu;
    g_current_klid = ((hi & 0xF000u) == 0xF000u)
        ? (((hi & 0x0FFFu) << 16) | langid) : langid;
  }
  return prev;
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
// run390 (GTA Vice City Nextgen): SetSystemCursor replaces a system
// cursor shape (OCR_* id). Keep the replacement per id for real; the
// OCR_NORMAL replacement also becomes the current cursor shape.
static struct { u32 id; void* hcur; } g_system_cursors[16];
int TRT_STDCALL trt_SetSystemCursor(void* hCursor, u32 id) {
  if (id < 32512u || id > 32650u) return 0;
  for (auto& e : g_system_cursors) {
    if (e.id == id || e.id == 0) { e.id = id; e.hcur = hCursor; break; }
  }
  if (id == 32512u) {  // OCR_NORMAL
    g_current_cursor = hCursor;
    trt_input_set_cursor_shape(hCursor != nullptr);
  }
  return 1;
}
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
// CreateIcon (telemetry run384, egui-test: sole missing import
// user32.dll!CreateIcon, 5 bad launches): validate the geometry the way
// Windows does and allocate from the shared icon pool, so the handle is a
// real record GetIconInfo/DestroyIcon already understand. The AND/XOR bit
// planes are the caller's; the pool records size only (same as
// CreateIconFromResourceEx), it never dereferences guest bits here.
void* TRT_STDCALL trt_CreateIcon(void* inst, int width, int height,
                                 u8 planes, u8 bits_pixel,
                                 const u8* and_bits, const u8* xor_bits) {
  (void)inst; (void)and_bits; (void)xor_bits;
  if (width < 0 || height < 0 || width > 1024 || height > 1024 ||
      planes > 32 || bits_pixel > 32) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return nullptr;
  }
  void* icon = trt_user32_icon_alloc(width ? width : 32,
                                     height ? height : 32);
  if (!icon) trt_SetLastError(8);  // ERROR_NOT_ENOUGH_MEMORY
  return icon;
}
// CreateCursor (telemetry run395, rFactor): build a real cursor record in
// the shared icon/cursor pool (so SetCursor/GetCursorInfo/GetIconInfo
// understand the handle), storing the hotspot and the caller's AND/XOR
// bit-plane pointers. Null bit planes or bad geometry fail NULL +
// ERROR_INVALID_PARAMETER, like Windows.
void* TRT_STDCALL trt_CreateCursor(void* inst, int xHotSpot, int yHotSpot,
                                   int width, int height, const void* and_bits,
                                   const void* xor_bits) {
  (void)inst;
  if (!and_bits || !xor_bits || width <= 0 || height <= 0 ||
      width > 1024 || height > 1024 || xHotSpot < 0 || yHotSpot < 0 ||
      xHotSpot >= width || yHotSpot >= height) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return nullptr;
  }
  void* cur = trt_user32_cursor_alloc(width, height, xHotSpot, yHotSpot,
                                      and_bits, xor_bits);
  if (!cur) trt_SetLastError(8);  // ERROR_NOT_ENOUGH_MEMORY
  return cur;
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
// Real registration: the input layer remembers each window recipient and
// delivers WM_DEVICECHANGE (DBT_DEVICEARRIVAL / DBT_DEVICEREMOVECOMPLETE)
// when a controller slot connects or disconnects. SERVICE_HANDLE
// registrations have no window to post to but still return a token.
void* TRT_STDCALL trt_RegisterDeviceNotificationW(void* hRecipient,
                                                  void* NotificationFilter,
                                                  u32 Flags) {
  if (!hRecipient || Flags > 1) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return nullptr;
  }
  void* handle = trt_input_register_device_notification(
      hRecipient, NotificationFilter, Flags);
  if (!handle) {
    trt_SetLastError(1450);  // ERROR_INSUFFICIENT_BUFFER (registry full)
    return nullptr;
  }
  return handle;
}
void* TRT_STDCALL trt_RegisterDeviceNotificationA(void* hRecipient,
                                                  void* NotificationFilter,
                                                  u32 Flags) {
  return trt_RegisterDeviceNotificationW(hRecipient, NotificationFilter,
                                         Flags);
}
int TRT_STDCALL trt_UnregisterDeviceNotification(void* Handle) {
  if (!Handle) {
    trt_SetLastError(87);
    return 0;
  }
  if (!trt_input_unregister_device_notification(Handle)) {
    trt_SetLastError(87);
    return 0;
  }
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
namespace {
thread_local i64 t_msg_extra_info = 0;
thread_local i32 t_msg_time = 0;
}  // namespace
i64 TRT_STDCALL trt_GetMessageExtraInfo(void) { return t_msg_extra_info; }
i64 TRT_STDCALL trt_SetMessageExtraInfo(i64 lParam) {
  const i64 prev = t_msg_extra_info;
  t_msg_extra_info = lParam;
  return prev;
}
// Called by the pump (bridge_user32 fill_msg) via weak-free direct link.
extern "C" void trt_user32_note_message_time(i32 t) { t_msg_time = t; }
u32 TRT_STDCALL trt_GetMessagePos(void) {
  int x = 0, y = 0;
  trt_mouse_pos(&x, &y);
  return ((u32)(u16)y << 16) | (u32)(u16)x;
}
i32 TRT_STDCALL trt_GetMessageTime(void) { return t_msg_time; }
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
static std::mutex g_caret_mu;
static void* g_caret_hwnd = nullptr;
static i32 g_caret_x = 0, g_caret_y = 0, g_caret_w = 1, g_caret_h = 16;
static u32 g_caret_blink_ms = 530;
static bool g_caret_visible = false;
static u32 g_dblclick_ms = 500;

u32 TRT_STDCALL trt_GetCaretBlinkTime(void) { std::lock_guard<std::mutex> lk(g_caret_mu); return g_caret_blink_ms; }
int TRT_STDCALL trt_SetCaretBlinkTime(u32 uMSeconds) { std::lock_guard<std::mutex> lk(g_caret_mu); g_caret_blink_ms = uMSeconds; return 1; }
u32 TRT_STDCALL trt_GetDoubleClickTime(void) { std::lock_guard<std::mutex> lk(g_caret_mu); return g_dblclick_ms; }
int TRT_STDCALL trt_SetDoubleClickTime(u32 uInterval) { std::lock_guard<std::mutex> lk(g_caret_mu); g_dblclick_ms = uInterval ? uInterval : 500u; return 1; }
int TRT_STDCALL trt_CreateCaret(void* hWnd, void* hBitmap, int nWidth, int nHeight) {
  (void)hBitmap;
  std::lock_guard<std::mutex> lk(g_caret_mu);
  g_caret_hwnd = hWnd; g_caret_w = nWidth > 0 ? nWidth : 1; g_caret_h = nHeight > 0 ? nHeight : 16;
  g_caret_x = 0; g_caret_y = 0; g_caret_visible = false;
  return 1;
}
int TRT_STDCALL trt_DestroyCaret(void) { std::lock_guard<std::mutex> lk(g_caret_mu); g_caret_hwnd = nullptr; g_caret_visible = false; return 1; }
int TRT_STDCALL trt_ShowCaret(void* hWnd) { std::lock_guard<std::mutex> lk(g_caret_mu); if (!hWnd || hWnd == g_caret_hwnd) g_caret_visible = true; return 1; }
int TRT_STDCALL trt_HideCaret(void* hWnd) { std::lock_guard<std::mutex> lk(g_caret_mu); if (!hWnd || hWnd == g_caret_hwnd) g_caret_visible = false; return 1; }
int TRT_STDCALL trt_SetCaretPos(int X, int Y) { std::lock_guard<std::mutex> lk(g_caret_mu); g_caret_x = X; g_caret_y = Y; return 1; }
int TRT_STDCALL trt_GetCaretPos(void* lpPoint) {
  if (!lpPoint) { trt_SetLastError(87); return 0; }
  std::lock_guard<std::mutex> lk(g_caret_mu);
  ((i32*)lpPoint)[0] = g_caret_x; ((i32*)lpPoint)[1] = g_caret_y;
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
static std::atomic<intptr_t> g_process_dpi_ctx{-4};
static thread_local intptr_t t_thread_dpi_ctx = -4;
static thread_local i32 t_thread_dpi_hosting = 0;

int TRT_STDCALL trt_IsValidDpiAwarenessContext(void* value) {
  const intptr_t v = (intptr_t)value;
  return (v <= -1 && v >= -5) ? 1 : 0;
}
int TRT_STDCALL trt_SetProcessDpiAwarenessContext(void* value) {
  if (!trt_IsValidDpiAwarenessContext(value)) { trt_SetLastError(87); return 0; }
  g_process_dpi_ctx.store((intptr_t)value, std::memory_order_relaxed);
  return 1;
}
int TRT_STDCALL trt_AreDpiAwarenessContextsEqual(void* dpiContextA, void* dpiContextB) {
  return dpiContextA == dpiContextB ? 1 : 0;
}
void* TRT_STDCALL trt_SetThreadDpiAwarenessContext(void* value) {
  if (!trt_IsValidDpiAwarenessContext(value)) return nullptr;
  void* prev = (void*)t_thread_dpi_ctx;
  t_thread_dpi_ctx = (intptr_t)value;
  return prev;
}
int TRT_STDCALL trt_GetAwarenessFromDpiAwarenessContext(void* value) {
  const intptr_t v = (intptr_t)value;
  if (v == -2) return 1;
  if (v == -3 || v == -4) return 2;
  return 0;
}
void* TRT_STDCALL trt_GetThreadDpiAwarenessContext(void) { return (void*)t_thread_dpi_ctx; }
void* TRT_STDCALL trt_GetWindowDpiAwarenessContext(void* hwnd) {
  (void)hwnd;
  return (void*)g_process_dpi_ctx.load(std::memory_order_relaxed);
}
u32 TRT_STDCALL trt_GetDpiFromDpiAwarenessContext(void* value) {
  return trt_IsValidDpiAwarenessContext(value) ? 96u : 0u;
}
void* TRT_STDCALL trt_GetDpiAwarenessContextForProcess(void* hProcess) {
  (void)hProcess;
  return (void*)g_process_dpi_ctx.load(std::memory_order_relaxed);
}
u32 TRT_STDCALL trt_GetSystemDpiForProcess(void* hProcess) { (void)hProcess; return 96; }
i32 TRT_STDCALL trt_GetThreadDpiHostingBehavior(void) { return t_thread_dpi_hosting; }
i32 TRT_STDCALL trt_SetThreadDpiHostingBehavior(i32 value) {
  if (value != 0 && value != 1) { trt_SetLastError(87); return -1; }
  const i32 prev = t_thread_dpi_hosting;
  t_thread_dpi_hosting = value;
  return prev;
}
i32 TRT_STDCALL trt_GetWindowDpiHostingBehavior(void* hwnd) { (void)hwnd; return 0; }
int TRT_STDCALL trt_GetProcessDpiAwarenessInternal(void* hProcess, u32* value) {
  (void)hProcess;
  if (!value) { trt_SetLastError(87); return 0; }
  void* ctx = (void*)g_process_dpi_ctx.load(std::memory_order_relaxed);
  *value = (u32)trt_GetAwarenessFromDpiAwarenessContext(ctx);
  return 1;
}
int TRT_STDCALL trt_SetProcessDpiAwarenessInternal(u32 awareness) {
  if (awareness > 2) { trt_SetLastError(87); return 0; }
  const intptr_t ctx = (awareness == 0) ? -1 : (awareness == 1 ? -2 : -3);
  g_process_dpi_ctx.store(ctx, std::memory_order_relaxed);
  return 1;
}
int TRT_STDCALL trt_GetDpiForMonitorInternal(void* hMonitor, u32 dpiType, u32* dpiX, u32* dpiY) {
  (void)hMonitor; (void)dpiType;
  if (!dpiX || !dpiY) { trt_SetLastError(87); return 0; }
  *dpiX = 96; *dpiY = 96;
  return 1;
}
int TRT_STDCALL trt_IsChildWindowDpiMessageEnabled(void* hwnd) { (void)hwnd; return 0; }
int TRT_STDCALL trt_LogicalToPhysicalPoint(void* hwnd, void* lpPoint) {
  (void)hwnd; if (!lpPoint) { trt_SetLastError(87); return 0; } return 1;
}
int TRT_STDCALL trt_PhysicalToLogicalPoint(void* hwnd, void* lpPoint) {
  (void)hwnd; if (!lpPoint) { trt_SetLastError(87); return 0; } return 1;
}
int TRT_STDCALL trt_GetPhysicalCursorPos(void* lpPoint) {
  extern int TRT_STDCALL trt_GetCursorPos(void*);
  return trt_GetCursorPos(lpPoint);
}
int TRT_STDCALL trt_SetPhysicalCursorPos(int x, int y) {
  extern int TRT_STDCALL trt_SetCursorPos(int, int);
  return trt_SetCursorPos(x, y);
}
void* TRT_STDCALL trt_WindowFromPhysicalPoint(u64 pt) { return trt_WindowFromPoint(pt); }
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
namespace {
// COLOR_* indices 0..30. Defaults are a dark console theme; the point
// is that Get/Set round-trip per index instead of one constant for
// every index (games theme UI from COLOR_WINDOW/COLOR_BTNFACE).
std::mutex g_sys_color_mu;
u32 g_sys_colors[31] = {
  0x00202020u,  // 0 SCROLLBAR
  0x00282828u,  // 1 BACKGROUND/DESKTOP
  0x00404040u,  // 2 ACTIVECAPTION
  0x00282828u,  // 3 INACTIVECAPTION
  0x00303030u,  // 4 MENU
  0x001E1E1Eu,  // 5 WINDOW
  0x00000000u,  // 6 WINDOWFRAME
  0x00F0F0F0u,  // 7 MENUTEXT
  0x00F0F0F0u,  // 8 WINDOWTEXT
  0x00FFFFFFu,  // 9 CAPTIONTEXT
  0x00383838u,  // 10 ACTIVEBORDER
  0x00282828u,  // 11 INACTIVEBORDER
  0x00404040u,  // 12 APPWORKSPACE
  0x00D77800u,  // 13 HIGHLIGHT (COLORREF BGR)
  0x00FFFFFFu,  // 14 HIGHLIGHTTEXT
  0x00303030u,  // 15 BTNFACE
  0x00505050u,  // 16 BTNSHADOW
  0x00808080u,  // 17 GRAYTEXT
  0x00F0F0F0u,  // 18 BTNTEXT
  0x00A0A0A0u,  // 19 INACTIVECAPTIONTEXT
  0x00FFFFFFu,  // 20 BTNHIGHLIGHT
  0x00606060u,  // 21 3DDKSHADOW
  0x00484848u,  // 22 3DLIGHT
  0x00F0F0F0u,  // 23 INFOTEXT
  0x00E1FFFFu,  // 24 INFOBK
  0x00303030u,  // 25 HOTLIGHT
  0x00404040u,  // 26 GRADIENTACTIVECAPTION
  0x00282828u,  // 27 GRADIENTINACTIVECAPTION
  0x00D77800u,  // 28 MENUHILIGHT
  0x00303030u,  // 29 MENUBAR
  0x001E1E1Eu,  // 30 (reserved slot kept for index safety)
};
}  // namespace
u32 TRT_STDCALL trt_GetSysColor(int nIndex) {
  if (nIndex < 0 || nIndex > 30) {
    trt_SetLastError(87);
    return 0;
  }
  std::lock_guard<std::mutex> lk(g_sys_color_mu);
  return g_sys_colors[nIndex];
}
int TRT_STDCALL trt_SetSysColors(int cElements, const int* lpaElements,
                                 const u32* lpaRgbValues) {
  if (cElements < 0 || (cElements && (!lpaElements || !lpaRgbValues))) {
    trt_SetLastError(87);
    return 0;
  }
  {
    std::lock_guard<std::mutex> lk(g_sys_color_mu);
    for (int i = 0; i < cElements; ++i) {
      if (lpaElements[i] < 0 || lpaElements[i] > 30) {
        trt_SetLastError(87);
        return 0;
      }
    }
    for (int i = 0; i < cElements; ++i)
      g_sys_colors[lpaElements[i]] = lpaRgbValues[i] & 0x00FFFFFFu;
  }
  // WM_SYSCOLORCHANGE to every top-level window, as Windows does.
  for (const trt_window_info& w : win_snapshot())
    if (win_is_top_level(w))
      trt_PostMessageW((void*)(uintptr_t)w.handle, 0x0015, 0, 0);
  return 1;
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
static void log_dialog_template(const void* tmpl, const char* api,
                                size_t cap = 64u * 1024u) {
  const u8* base = (const u8*)tmpl;
  if (!base) {
    char line[160];
    snprintf(line, sizeof(line), "%s (null template)", api);
    LOG(line);
    return;
  }
  const u8* end = base + (cap < 64u * 1024u ? cap : 64u * 1024u);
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
           "%s template text above is the game's own message "
           "(record controls, not rasterised)",
           api);
  LOG(tail);
}


// ---- Dialog host slice (2026-12-22) ----
// Real DLGTEMPLATE / DLGTEMPLATEEX parsing, record controls with real
// state (text, check, focus, tab order), WM_INITDIALOG to the guest
// DLGPROC, a modal loop over the real message queue, and truthful
// IsDialogMessage keyboard handling (Tab/Enter/Escape/Space/arrows/
// mnemonics). Named limits, never faked: controls are records, not
// rasterised (no menu/font/icon rendering, no mouse hit-testing of
// controls); a template naming an unregistered control class fails
// creation naming the class, as Windows fails it. DialogBox* returns
// only what EndDialog / the default IDOK/IDCANCEL handling produced,
// -1 on creation failure or WM_QUIT -- never an invented IDOK.
extern "C" int TRT_STDCALL trt_DestroyWindow(void* hwnd);
extern "C" int TRT_STDCALL trt_ShowWindow(void* hwnd, int cmd);
extern "C" int TRT_STDCALL trt_EnableWindow(void* hwnd, int enable);
extern "C" void* TRT_STDCALL trt_SetFocus(void* hwnd);
extern "C" void* TRT_STDCALL trt_GetFocus(void);
extern "C" int TRT_STDCALL trt_TranslateMessage(const void* msg);
extern "C" void TRT_STDCALL trt_PostQuitMessage(i32 code);
extern "C" int TRT_STDCALL trt_IsBadReadPtr(const void* p, u64 len);
extern "C" i64 TRT_STDCALL trt_SetWindowTextW(void* hwnd, const u16* text);
extern "C" int TRT_STDCALL trt_IsDialogMessageW(void* dlg, void* msg);
extern "C" u64 trt_call_guest(void* fn, u64 a, u64 b, u64 c, u64 d);

extern "C++" { namespace {

constexpr u32 k_wm_close = 0x0010, k_wm_command = 0x0111;
constexpr u32 k_wm_initdialog = 0x0110, k_wm_settext = 0x000C;
constexpr u32 k_wm_gettext = 0x000D, k_wm_gettextlength = 0x000E;
constexpr u32 k_bm_getcheck = 0x00F0, k_bm_setcheck = 0x00F1;
constexpr u32 k_bm_click = 0x00F5, k_bm_getstate = 0x00F2;
constexpr u32 k_dlg_ws_tabstop = 0x00010000u;
constexpr u32 k_dlg_ws_group = 0x00020000u, k_dlg_ws_popup = 0x80000000u;
constexpr u32 k_ds_setfont = 0x40u;  // DS_SHELLFONT includes it
constexpr u32 k_ds_center = 0x0800u;

struct dlg_msg {
  u64 hwnd; u32 message; u32 pad; u64 wparam; i64 lparam;
  u32 time; i32 pt[2];
};
static_assert(sizeof(dlg_msg) == 48, "MSG layout drift");

struct dlg_field_value {
  std::vector<u16> text;  // NUL-terminated when non-empty
  bool ordinal = false;
  u16 ord = 0;
  bool ok = false;
};
dlg_field_value dlg_read_field(const u8* base, size_t cap, size_t* off) {
  dlg_field_value v;
  if (*off + 2 > cap) return v;
  const u16 first = rd16le(base + *off);
  if (first == 0) { *off += 2; v.ok = true; return v; }
  if (first == 0xFFFF) {
    if (*off + 4 > cap) return v;
    v.ordinal = true;
    v.ord = rd16le(base + *off + 2);
    *off += 4;
    v.ok = true;
    return v;
  }
  size_t p = *off;
  while (p + 2 <= cap) {
    const u16 c = rd16le(base + p);
    p += 2;
    v.text.push_back(c);
    if (!c) { *off = p; v.ok = true; return v; }
    if (v.text.size() > 4096) return v;  // runaway string: malformed
  }
  return v;
}
std::string dlg_ascii(const std::vector<u16>& s) {
  std::string out;
  for (u16 c : s) {
    if (!c) break;
    out.push_back(c < 0x20 ? ' ' : (c < 0x80 ? (char)c : '?'));
  }
  return out;
}

struct dlg_item_tmpl {
  u32 style = 0, exstyle = 0;
  i16 x = 0, y = 0, cx = 0, cy = 0;
  i32 id = -1;
  dlg_field_value cls, title;
};
struct dlg_tmpl {
  u32 style = 0, exstyle = 0;
  i16 x = 0, y = 0, cx = 0, cy = 0;
  dlg_field_value menu, cls, title;
  bool has_font = false;
  std::vector<dlg_item_tmpl> items;
};

// Bounded parse: every read stays inside [base, base+cap). Returns false
// with *why naming the malformation; the caller fails creation (-1/NULL)
// instead of guessing.
bool parse_dialog_template(const void* tmpl, size_t cap, dlg_tmpl* out,
                           const char** why) {
  const u8* base = (const u8*)tmpl;
  *why = "null or truncated template";
  if (!base || cap < 18) return false;
  size_t off = 0;
  u16 cdit = 0;
  const bool extended = rd16le(base) == 1 && rd16le(base + 2) == 0xFFFF;
  if (extended) {
    if (cap < 26) return false;
    out->exstyle = rd32le(base + 8);
    out->style = rd32le(base + 12);
    cdit = rd16le(base + 16);
    out->x = (i16)rd16le(base + 18); out->y = (i16)rd16le(base + 20);
    out->cx = (i16)rd16le(base + 22); out->cy = (i16)rd16le(base + 24);
    off = 26;
  } else {
    out->style = rd32le(base);
    out->exstyle = rd32le(base + 4);
    cdit = rd16le(base + 8);
    out->x = (i16)rd16le(base + 10); out->y = (i16)rd16le(base + 12);
    out->cx = (i16)rd16le(base + 14); out->cy = (i16)rd16le(base + 16);
    off = 18;
  }
  if (cdit > 512) { *why = "control count over 512"; return false; }
  if (out->cx < 0 || out->cy < 0) { *why = "negative dialog size"; return false; }
  out->menu = dlg_read_field(base, cap, &off);
  out->cls = dlg_read_field(base, cap, &off);
  out->title = dlg_read_field(base, cap, &off);
  if (!out->menu.ok || !out->cls.ok || !out->title.ok) {
    *why = "menu/class/caption field runs past the template";
    return false;
  }
  if (out->style & k_ds_setfont) {
    out->has_font = true;
    // pointsize (+ weight/italic/charset in EX), then typeface string.
    const size_t fixed = extended ? 6 : 2;
    if (off + fixed > cap) { *why = "font fields truncated"; return false; }
    off += fixed;
    dlg_field_value face = dlg_read_field(base, cap, &off);
    if (!face.ok) { *why = "typeface runs past the template"; return false; }
  }
  for (u16 i = 0; i < cdit; ++i) {
    off = (off + 3) & ~(size_t)3;  // items are DWORD-aligned
    dlg_item_tmpl item;
    if (extended) {
      if (off + 24 > cap) { *why = "control record truncated"; return false; }
      item.exstyle = rd32le(base + off + 4);
      item.style = rd32le(base + off + 8);
      item.x = (i16)rd16le(base + off + 12);
      item.y = (i16)rd16le(base + off + 14);
      item.cx = (i16)rd16le(base + off + 16);
      item.cy = (i16)rd16le(base + off + 18);
      item.id = (i32)rd32le(base + off + 20);
      off += 24;
    } else {
      if (off + 18 > cap) { *why = "control record truncated"; return false; }
      item.style = rd32le(base + off);
      item.exstyle = rd32le(base + off + 4);
      item.x = (i16)rd16le(base + off + 8);
      item.y = (i16)rd16le(base + off + 10);
      item.cx = (i16)rd16le(base + off + 12);
      item.cy = (i16)rd16le(base + off + 14);
      item.id = (i16)rd16le(base + off + 16);
      off += 18;
    }
    item.cls = dlg_read_field(base, cap, &off);
    item.title = dlg_read_field(base, cap, &off);
    if (!item.cls.ok || !item.title.ok) {
      *why = "control class/title runs past the template";
      return false;
    }
    if (off + 2 > cap) { *why = "control extra-data count truncated"; return false; }
    const u16 extra = rd16le(base + off);
    off += 2;
    if (off + extra > cap) { *why = "control extra data truncated"; return false; }
    off += extra;
    out->items.push_back(item);
  }
  return true;
}

// Predefined control class atoms (DLGITEMTEMPLATE class field).
const char* dlg_atom_class(u16 ord) {
  switch (ord) {
    case 0x0080: return "Button";
    case 0x0081: return "Edit";
    case 0x0082: return "Static";
    case 0x0083: return "ListBox";
    case 0x0084: return "ScrollBar";
    case 0x0085: return "ComboBox";
    default: return nullptr;
  }
}

struct dlg_control {
  u64 hwnd = 0;
  i32 id = -1;
  u32 style = 0;
  u16 cls_atom = 0;                 // 0x0080..0x0085 or 0 for named
  std::vector<u16> text;            // NUL-terminated
  u32 check = 0;                    // BST_*
};
struct dlg_state {
  u64 hwnd = 0, parent = 0;
  void* proc = nullptr;
  bool modal = false, ended = false;
  i64 result = 0;
  i32 default_id = 1;               // IDOK unless DEFPUSHBUTTON says else
  std::vector<dlg_control> controls;
};
std::mutex g_dlg_mu;
std::vector<dlg_state> g_dialogs;

bool dlg_copy(u64 hwnd, dlg_state* out) {
  std::lock_guard<std::mutex> lk(g_dlg_mu);
  for (const dlg_state& d : g_dialogs)
    if (d.hwnd == hwnd) { *out = d; return true; }
  return false;
}
bool dlg_find_control(u64 dlg, i32 id, dlg_control* out) {
  std::lock_guard<std::mutex> lk(g_dlg_mu);
  for (const dlg_state& d : g_dialogs) {
    if (d.hwnd != dlg) continue;
    for (const dlg_control& c : d.controls)
      if (c.id == id) { if (out) *out = c; return true; }
    return false;
  }
  return false;
}
bool dlg_control_by_hwnd(u64 hwnd, u64* dlg_out, dlg_control* out) {
  std::lock_guard<std::mutex> lk(g_dlg_mu);
  for (const dlg_state& d : g_dialogs)
    for (const dlg_control& c : d.controls)
      if (c.hwnd == hwnd) {
        if (dlg_out) *dlg_out = d.hwnd;
        if (out) *out = c;
        return true;
      }
  return false;
}
void dlg_erase(u64 hwnd) {
  std::lock_guard<std::mutex> lk(g_dlg_mu);
  for (size_t i = 0; i < g_dialogs.size(); ++i)
    if (g_dialogs[i].hwnd == hwnd) {
      g_dialogs.erase(g_dialogs.begin() + (ptrdiff_t)i);
      return;
    }
}

int dlg_end_dialog(void* dlg, i64 result);  // below
i64 dlg_def_proc(void* hwnd, u32 msg, u64 wp, i64 lp);

// Call the guest DLGPROC (or the default dialog proc when the guest
// passed NULL). Never called with g_dlg_mu held: the proc may call
// GetDlgItem / EndDialog / SetDlgItemText re-entrantly.
i64 dlg_call_proc(const dlg_state& d, u32 msg, u64 wp, i64 lp) {
  if (d.proc)
    return (i64)trt_call_guest(d.proc, d.hwnd, msg, wp, (u64)lp);
  return dlg_def_proc((void*)(uintptr_t)d.hwnd, msg, wp, lp);
}

// Default dialog processing for messages the guest proc returned FALSE
// for (the DefDlgProc contract): WM_CLOSE ends a modal dialog with
// IDCANCEL and destroys a modeless one; a WM_COMMAND for IDOK/IDCANCEL
// ends a modal dialog with that id. Nothing else is invented.
void dlg_after_message(u64 hwnd, u32 msg, u64 wp, i64 proc_rc) {
  if (proc_rc != 0) return;
  dlg_state d;
  if (!dlg_copy(hwnd, &d) || d.ended) return;
  if (msg == k_wm_close) {
    if (d.modal) dlg_end_dialog((void*)(uintptr_t)hwnd, 2 /*IDCANCEL*/);
    else trt_DestroyWindow((void*)(uintptr_t)hwnd);
  } else if (msg == k_wm_command && d.modal) {
    const i32 id = (i32)(wp & 0xFFFF);
    if (id == 1 || id == 2) dlg_end_dialog((void*)(uintptr_t)hwnd, id);
  }
}

i64 dlg_def_proc(void* hwnd, u32 msg, u64 wp, i64 lp) {
  if (msg == k_wm_initdialog) return 1;
  if (msg == k_wm_close || msg == k_wm_command) {
    dlg_after_message((u64)(uintptr_t)hwnd, msg, wp, 0);
    return 0;
  }
  return trt_DefWindowProcW(hwnd, msg, wp, lp);
}

int dlg_end_dialog(void* dlg, i64 result) {
  const u64 hv = (u64)(uintptr_t)dlg;
  bool modal = false;
  {
    std::lock_guard<std::mutex> lk(g_dlg_mu);
    bool found = false;
    for (dlg_state& d : g_dialogs) {
      if (d.hwnd != hv) continue;
      found = true;
      modal = d.modal;
      if (modal && !d.ended) { d.ended = true; d.result = result; }
      break;
    }
    if (!found) {
      trt_SetLastError(1400);  // ERROR_INVALID_WINDOW_HANDLE: not a dialog
      return 0;
    }
  }
  if (!modal) {
    // EndDialog on a modeless dialog is a guest bug (DestroyWindow is
    // the modeless end); do the destroy it plainly means, named.
    LOG("user32: EndDialog on a modeless dialog -> DestroyWindow "
        "(EndDialog is modal-only)");
    dlg_erase(hv);
    return trt_DestroyWindow(dlg);
  }
  // Wake the modal loop if EndDialog came from another thread/timer.
  trt_PostMessageW(dlg, 0 /*WM_NULL*/, 0, 0);
  return 1;
}

// Send WM_COMMAND to the dialog proc for a control activation, then run
// default processing if the proc returned FALSE.
void dlg_send_command(const dlg_state& d, i32 id, u32 notify, u64 ctl) {
  const u64 wp = (u64)(u32)id | ((u64)notify << 16);
  const i64 rc = dlg_call_proc(d, k_wm_command, wp, (i64)ctl);
  dlg_after_message(d.hwnd, k_wm_command, wp, rc);
}

// Button activation semantics for the record controls: auto check/radio
// buttons toggle their real check state before WM_COMMAND, push buttons
// just notify. Returns false when the control is not a button.
bool dlg_activate_control(const dlg_state& d, const dlg_control& c) {
  if (c.cls_atom != 0x0080) return false;
  const u32 type = c.style & 0x0Fu;
  if (type == 3 || type == 6) {  // BS_AUTOCHECKBOX / BS_AUTO3STATE
    std::lock_guard<std::mutex> lk(g_dlg_mu);
    for (dlg_state& s : g_dialogs)
      if (s.hwnd == d.hwnd)
        for (dlg_control& k : s.controls)
          if (k.hwnd == c.hwnd)
            k.check = (type == 6) ? (k.check + 1) % 3 : (k.check ? 0 : 1);
  } else if (type == 9) {  // BS_AUTORADIOBUTTON: check self, clear group
    std::lock_guard<std::mutex> lk(g_dlg_mu);
    for (dlg_state& s : g_dialogs) {
      if (s.hwnd != d.hwnd) continue;
      size_t self = 0;
      for (size_t i = 0; i < s.controls.size(); ++i)
        if (s.controls[i].hwnd == c.hwnd) self = i;
      size_t begin = 0, end = s.controls.size();
      for (size_t i = self + 1; i-- > 0;)
        if (s.controls[i].style & k_dlg_ws_group) { begin = i; break; }
      for (size_t i = self + 1; i < s.controls.size(); ++i)
        if (s.controls[i].style & k_dlg_ws_group) { end = i; break; }
      for (size_t i = begin; i < end; ++i)
        if ((s.controls[i].style & 0x0Fu) == 9)
          s.controls[i].check = (i == self) ? 1 : 0;
    }
  }
  dlg_send_command(d, c.id, 0 /*BN_CLICKED*/, c.hwnd);
  return true;
}

std::vector<u16> dlg_widen(const char* s) {
  std::vector<u16> out;
  if (s) for (; *s; ++s) out.push_back((u8)*s);
  out.push_back(0);
  return out;
}

// Create the dialog + controls, register state, deliver WM_INITDIALOG.
// Returns the hwnd, or nullptr with the failure logged by name.
void* dlg_create(void* inst, const void* tmpl, size_t cap, void* parent,
                 void* proc, i64 init, bool modal, const char* api) {
  dlg_tmpl t;
  const char* why = "";
  if (!parse_dialog_template(tmpl, cap, &t, &why)) {
    char line[256];
    snprintf(line, sizeof(line), "user32: %s -> %s (malformed DLGTEMPLATE: %s)",
             api, modal ? "-1" : "NULL", why);
    LOG(line);
    trt_SetLastError(87);
    return nullptr;
  }
  log_dialog_template(tmpl, api, cap);
  // Dialog window: template class or #32770, dialog units -> pixels at
  // the 8x16 base units GetDialogBaseUnits reports.
  static const u16 k_dlg_class[] = {'#', '3', '2', '7', '7', '0', 0};
  const u16* cls = k_dlg_class;
  std::vector<u16> cls_store;
  if (!t.cls.ordinal && !t.cls.text.empty()) {
    cls_store = t.cls.text;
    cls = cls_store.data();
  }
  std::vector<u16> title = t.title.text.empty()
      ? std::vector<u16>{0} : t.title.text;
  const int w = t.cx > 0 ? t.cx * 2 : 1;
  const int h = t.cy > 0 ? t.cy * 2 : 1;
  int x = t.x * 2, y = t.y * 2;
  if (t.style & k_ds_center) { x = (1920 - w) / 2; y = (1080 - h) / 2; }
  u32 style = t.style | k_dlg_ws_popup;
  if (modal) style |= k_ws_visible;
  void* hwnd = trt_CreateWindowExW(t.exstyle, cls, title.data(), style,
                                   x, y, w, h, parent, nullptr, inst,
                                   nullptr);
  if (!hwnd) {
    char line[256];
    snprintf(line, sizeof(line),
             "user32: %s -> %s (dialog class '%s' not registered)",
             api, modal ? "-1" : "NULL",
             t.cls.ordinal ? "#32770" : dlg_ascii(t.cls.text).c_str());
    LOG(line);
    return nullptr;
  }
  const u64 hv = (u64)(uintptr_t)hwnd;
  const i64 proc_v = (i64)(uintptr_t)proc;
  trt_user32_window_proc(hv, &proc_v);
  {
    std::lock_guard<std::mutex> lk(g_dlg_mu);
    dlg_state d;
    d.hwnd = hv;
    d.parent = (u64)(uintptr_t)parent;
    d.proc = proc;
    d.modal = modal;
    g_dialogs.push_back(d);
  }
  // Controls, in template (tab) order.
  for (const dlg_item_tmpl& item : t.items) {
    const char* atom_name = item.cls.ordinal ? dlg_atom_class(item.cls.ord)
                                             : nullptr;
    std::vector<u16> ccls;
    if (atom_name) ccls = dlg_widen(atom_name);
    else if (!item.cls.ordinal && !item.cls.text.empty()) ccls = item.cls.text;
    else {
      char line[192];
      snprintf(line, sizeof(line),
               "user32: %s -> %s (control #%d class atom 0x%04x unsupported)",
               api, modal ? "-1" : "NULL", item.id, item.cls.ord);
      LOG(line);
      dlg_erase(hv);
      trt_DestroyWindow(hwnd);
      trt_SetLastError(1407);  // ERROR_CLASS_DOES_NOT_EXIST
      return nullptr;
    }
    std::vector<u16> ctitle = item.title.ordinal || item.title.text.empty()
        ? std::vector<u16>{0} : item.title.text;
    void* ctl = trt_CreateWindowExW(
        item.exstyle, ccls.data(), ctitle.data(),
        item.style | k_ws_child, item.x * 2, item.y * 2,
        item.cx > 0 ? item.cx * 2 : 1, item.cy > 0 ? item.cy * 2 : 1,
        hwnd, (void*)(intptr_t)item.id, inst, nullptr);
    if (!ctl) {
      char line[256];
      snprintf(line, sizeof(line),
               "user32: %s -> %s (control #%d class '%s' not registered; "
               "no host for it)", api, modal ? "-1" : "NULL", item.id,
               dlg_ascii(ccls).c_str());
      LOG(line);
      dlg_erase(hv);
      trt_DestroyWindow(hwnd);
      return nullptr;
    }
    std::lock_guard<std::mutex> lk(g_dlg_mu);
    for (dlg_state& d : g_dialogs) {
      if (d.hwnd != hv) continue;
      dlg_control c;
      c.hwnd = (u64)(uintptr_t)ctl;
      c.id = item.id;
      c.style = item.style;
      c.cls_atom = item.cls.ordinal ? item.cls.ord : 0;
      c.text = ctitle;
      if (c.cls_atom == 0x0080 && (item.style & 0x0Fu) == 1)
        d.default_id = item.id;  // BS_DEFPUSHBUTTON
      d.controls.push_back(c);
    }
  }
  dlg_state d;
  dlg_copy(hv, &d);
  // First tabstop (visible+enabled) is the WM_INITDIALOG focus target.
  u64 focus = hv;
  for (const dlg_control& c : d.controls)
    if ((c.style & k_dlg_ws_tabstop) && (c.style & k_ws_visible) &&
        !(c.style & k_ws_disabled)) { focus = c.hwnd; break; }
  if (focus == hv)
    for (const dlg_control& c : d.controls)
      if ((c.style & k_ws_visible) && !(c.style & k_ws_disabled)) {
        focus = c.hwnd;
        break;
      }
  {
    char line[384];
    snprintf(line, sizeof(line),
             "user32: %s [%s] %s dialog hwnd=0x%llx controls=%zu "
             "(record controls with real state; no raster/menu/font "
             "rendering)", api, dlg_ascii(t.title.text).c_str(),
             modal ? "modal" : "modeless", (unsigned long long)hv,
             d.controls.size());
    LOG(line);
    if (!t.menu.ordinal && !t.menu.text.empty())
      LOG("user32: dialog template menu named but not attached "
          "(no menu host in dialog slice)");
    if (t.has_font)
      LOG("user32: dialog template font parsed, not rendered "
          "(base units stay 8x16)");
  }
  const i64 init_rc = dlg_call_proc(d, k_wm_initdialog, focus, init);
  dlg_state after;
  if (!dlg_copy(hv, &after)) return nullptr;  // proc destroyed it
  if (!modal && after.ended) return nullptr;
  if (init_rc != 0 && focus != hv)
    trt_SetFocus((void*)(uintptr_t)focus);
  if (modal || (t.style & k_ws_visible)) trt_ShowWindow(hwnd, 5 /*SW_SHOW*/);
  return hwnd;
}

// Resolve an RT_DIALOG resource template; on success *cap is the real
// resource size bounding the parse.
const void* dlg_resource_template(void* inst, const u16* name, size_t* cap) {
  void* found = trt_FindResourceW(inst, name, (const u16*)(uintptr_t)5);
  if (!found)
    found = trt_FindResourceExW(inst, (const u16*)(uintptr_t)5, name, 0);
  if (!found) return nullptr;
  const u32 size = trt_SizeofResource(inst, found);
  void* loaded = trt_LoadResource(inst, found);
  const void* locked = loaded ? trt_LockResource(loaded) : nullptr;
  if (!locked || !size) return nullptr;
  *cap = size;
  return locked;
}

// Readable prefix of an indirect template, capped at 64K, so a bogus
// guest pointer fails named instead of faulting the host.
size_t dlg_indirect_cap(const void* tmpl) {
  if (!tmpl) return 0;
  size_t cap = 0;
  while (cap < 64u * 1024u &&
         !trt_IsBadReadPtr((const u8*)tmpl + cap, 4096))
    cap += 4096;
  if (cap == 0 && !trt_IsBadReadPtr(tmpl, 18)) cap = 18;
  return cap;
}

void* dlg_box_indirect(void* inst, const void* tmpl, size_t cap,
                       void* parent, void* proc, i64 init, const char* api) {
  void* hwnd = dlg_create(inst, tmpl, cap, parent, proc, init, true, api);
  if (!hwnd) return (void*)(intptr_t)-1;
  const u64 hv = (u64)(uintptr_t)hwnd;
  dlg_state d;
  dlg_copy(hv, &d);
  if (d.ended) {  // EndDialog inside WM_INITDIALOG
    const i64 result = d.result;
    dlg_erase(hv);
    trt_DestroyWindow(hwnd);
    return (void*)(intptr_t)result;
  }
  // Modal: disable the owner for the loop, restore it after.
  int parent_was_disabled = 0;
  const bool disable_parent = parent && trt_IsWindow(parent);
  if (disable_parent) parent_was_disabled = trt_EnableWindow(parent, 0);
  i64 result = -1;
  bool quit = false;
  u64 quit_code = 0;
  for (;;) {
    dlg_msg m{};
    const int r = trt_GetMessageW(&m, nullptr, 0, 0);
    if (r == 0) { quit = true; quit_code = m.wparam; break; }
    if (r < 0) break;
    dlg_state cur;
    if (!dlg_copy(hv, &cur)) break;  // destroyed under us
    if (cur.ended) { result = cur.result; break; }
    if (!trt_IsDialogMessageW(hwnd, &m)) {
      trt_TranslateMessage(&m);
      trt_DispatchMessageW(&m);
    }
    if (dlg_copy(hv, &cur) && cur.ended) { result = cur.result; break; }
    if (!trt_IsWindow(hwnd)) break;
  }
  if (quit) {
    LOG("user32: DialogBox modal loop interrupted by WM_QUIT -> -1 "
        "(quit reposted, no result invented)");
    trt_PostQuitMessage((i32)quit_code);
    result = -1;
  }
  dlg_erase(hv);
  if (trt_IsWindow(hwnd)) trt_DestroyWindow(hwnd);
  if (disable_parent && !parent_was_disabled && trt_IsWindow(parent))
    trt_EnableWindow(parent, 1);
  return (void*)(intptr_t)result;
}

void* dlg_box_param(void* inst, const u16* name, void* parent, void* proc,
                    i64 init, const char* api) {
  size_t cap = 0;
  const void* tmpl = dlg_resource_template(inst, name, &cap);
  if (!tmpl) {
    char line[192];
    const uintptr_t v = (uintptr_t)name;
    snprintf(line, sizeof(line),
             "user32: %s -> -1 (RT_DIALOG template %s%u not found in module)",
             api, v <= 0xFFFF ? "#" : "", v <= 0xFFFF ? (unsigned)v : 0u);
    LOG(line);
    trt_SetLastError(1813);  // ERROR_RESOURCE_TYPE_NOT_FOUND
    return (void*)(intptr_t)-1;
  }
  return dlg_box_indirect(inst, tmpl, cap, parent, proc, init, api);
}

void* dlg_create_param(void* inst, const u16* name, void* parent, void* proc,
                       i64 init, const char* api) {
  size_t cap = 0;
  const void* tmpl = dlg_resource_template(inst, name, &cap);
  if (!tmpl) {
    char line[192];
    const uintptr_t v = (uintptr_t)name;
    snprintf(line, sizeof(line),
             "user32: %s -> NULL (RT_DIALOG template %s%u not found in module)",
             api, v <= 0xFFFF ? "#" : "", v <= 0xFFFF ? (unsigned)v : 0u);
    LOG(line);
    trt_SetLastError(1813);
    return nullptr;
  }
  return dlg_create(inst, tmpl, cap, parent, proc, init, false, api);
}

}  // namespace
}  // extern "C++"

// Internal surface for bridge_user32.cpp / x86 bridge (bridge_user32.h).
void* trt_dialog_get_item(void* dlg, int id) {
  dlg_control c;
  if (!dlg_find_control((u64)(uintptr_t)dlg, id, &c)) {
    trt_SetLastError(1421);  // ERROR_CONTROL_ID_NOT_FOUND
    return nullptr;
  }
  return (void*)(uintptr_t)c.hwnd;
}
int trt_dialog_is_dialog(void* hwnd) {
  dlg_state d;
  return dlg_copy((u64)(uintptr_t)hwnd, &d) ? 1 : 0;
}
int trt_dialog_end(void* dlg, i64 result) { return dlg_end_dialog(dlg, result); }
void* trt_dialog_box_param_a(void* inst, const char* tmpl, void* parent,
                             void* proc, i64 init) {
  const uintptr_t v = (uintptr_t)tmpl;
  if (v <= 0xFFFF)
    return dlg_box_param(inst, (const u16*)v, parent, proc, init,
                         "DialogBoxParamA");
  std::vector<u16> name;
  for (const char* s = tmpl; *s; ++s) name.push_back((u8)*s);
  name.push_back(0);
  return dlg_box_param(inst, name.data(), parent, proc, init,
                       "DialogBoxParamA");
}
void* trt_dialog_box_indirect_cap(void* inst, const void* tmpl, u64 cap,
                                  void* parent, void* proc, i64 init) {
  return dlg_box_indirect(inst, tmpl, (size_t)cap, parent, proc, init,
                          "DialogBoxIndirectParamA");
}
int trt_dialog_item_text(void* dlg, int id, u16* buf, int cap) {
  dlg_control c;
  if (!dlg_find_control((u64)(uintptr_t)dlg, id, &c)) return -1;
  int len = 0;
  while (len < (int)c.text.size() && c.text[len]) ++len;
  if (buf && cap > 0) {
    const int n = len < cap - 1 ? len : cap - 1;
    for (int i = 0; i < n; ++i) buf[i] = c.text[i];
    buf[n] = 0;
  }
  return len;
}
int trt_dialog_set_item_text(void* dlg, int id, const u16* text) {
  const u64 hv = (u64)(uintptr_t)dlg;
  u64 ctl = 0;
  {
    std::lock_guard<std::mutex> lk(g_dlg_mu);
    for (dlg_state& d : g_dialogs) {
      if (d.hwnd != hv) continue;
      for (dlg_control& c : d.controls) {
        if (c.id != id) continue;
        c.text.clear();
        if (text) for (int i = 0; text[i] && i < 8192; ++i) c.text.push_back(text[i]);
        c.text.push_back(0);
        ctl = c.hwnd;
      }
    }
  }
  if (!ctl) return 0;
  static const u16 k_empty[] = {0};
  trt_SetWindowTextW((void*)(uintptr_t)ctl, text ? text : k_empty);
  return 1;
}

// Control message subset shared by SendDlgItemMessage* and a direct
// SendMessage to a record control. *handled=0 leaves the message to the
// window proc / DefWindowProc.
i64 trt_dialog_control_message(void* hwnd, u32 msg, u64 wp, i64 lp,
                               int* handled) {
  *handled = 0;
  u64 dlg = 0;
  dlg_control c;
  if (!dlg_control_by_hwnd((u64)(uintptr_t)hwnd, &dlg, &c)) return 0;
  dlg_state d;
  if (!dlg_copy(dlg, &d)) return 0;
  switch (msg) {
    case k_bm_getcheck:
      if (c.cls_atom != 0x0080) return 0;
      *handled = 1;
      return c.check;
    case k_bm_getstate:
      if (c.cls_atom != 0x0080) return 0;
      *handled = 1;
      return c.check ? 1 : 0;
    case k_bm_setcheck: {
      if (c.cls_atom != 0x0080) return 0;
      *handled = 1;
      std::lock_guard<std::mutex> lk(g_dlg_mu);
      for (dlg_state& s : g_dialogs)
        if (s.hwnd == dlg)
          for (dlg_control& k : s.controls)
            if (k.hwnd == c.hwnd) k.check = wp > 2 ? 1 : (u32)wp;
      return 0;
    }
    case k_bm_click:
      *handled = 1;
      dlg_activate_control(d, c);
      return 0;
    case k_wm_settext: {
      *handled = 1;
      trt_dialog_set_item_text((void*)(uintptr_t)dlg, c.id,
                               (const u16*)(uintptr_t)lp);
      return 1;
    }
    case k_wm_gettext: {
      *handled = 1;
      if (!lp || (i64)wp <= 0) return 0;
      const int len = trt_dialog_item_text((void*)(uintptr_t)dlg, c.id,
                                           (u16*)(uintptr_t)lp, (int)wp);
      if (len < 0) return 0;
      return len < (int)wp ? len : (i64)wp - 1;
    }
    case k_wm_gettextlength: {
      *handled = 1;
      const int len = trt_dialog_item_text((void*)(uintptr_t)dlg, c.id,
                                           nullptr, 0);
      return len < 0 ? 0 : len;
    }
    default:
      return 0;
  }
}
void trt_dialog_after_message(void* hwnd, u32 msg, u64 wp, i64 proc_rc) {
  dlg_after_message((u64)(uintptr_t)hwnd, msg, wp, proc_rc);
}

i64 trt_dialog_send_item(void* dlg, int id, u32 msg, u64 wp, i64 lp,
                         int wide) {
  dlg_control c;
  if (!dlg_find_control((u64)(uintptr_t)dlg, id, &c)) {
    trt_SetLastError(1421);  // ERROR_CONTROL_ID_NOT_FOUND
    return 0;
  }
  void* ctl = (void*)(uintptr_t)c.hwnd;
  if (!wide && msg == k_wm_settext && lp) {
    std::vector<u16> text;
    for (const char* s = (const char*)(uintptr_t)lp; *s; ++s)
      text.push_back((u8)*s);
    text.push_back(0);
    int handled = 0;
    return trt_dialog_control_message(ctl, msg, wp,
                                      (i64)(uintptr_t)text.data(), &handled);
  }
  if (!wide && msg == k_wm_gettext && lp && (i64)wp > 0) {
    std::vector<u16> text((size_t)wp);
    int handled = 0;
    const i64 len = trt_dialog_control_message(
        ctl, msg, wp, (i64)(uintptr_t)text.data(), &handled);
    char* out = (char*)(uintptr_t)lp;
    for (i64 i = 0; i < len; ++i)
      out[i] = text[i] < 0x80 ? (char)text[i] : '?';
    out[len] = 0;
    return len;
  }
  int handled = 0;
  const i64 rc = trt_dialog_control_message(ctl, msg, wp, lp, &handled);
  if (handled) return rc;
  return trt_SendMessageW(ctl, msg, wp, lp);  // guest/custom control proc
}

int TRT_STDCALL trt_MessageBoxW(void* parent, const u16* text, const u16* cap,
                                u32 type) {
  gap_trace_record("MessageBoxW");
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
  gap_trace_record("MessageBoxA");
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
  gap_trace_record("MessageBoxIndirectW");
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
  gap_trace_record("MessageBoxIndirectA");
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

// Run 385 (TLOU pattern named DrawFrameControl/DrawStateW os-fallback in
// 56 records; GrayStringA named by rFactor/UploadedGame; DuplicateIcon by
// Wallpaper Engine): frame controls draw the real bevel + interior on the
// DC raster via DrawEdge; DrawState/GrayString draw text through DrawText
// (disabled state in gray), icons through the icon pool size.
int TRT_STDCALL trt_DrawEdge(void* dc, i32* rect, u32 edge, u32 flags);
int TRT_STDCALL trt_DrawFrameControl(void* dc, i32* rect, u32 type, u32 state) {
  if (!rect || !trt_user32_dc_is_valid(dc)) return 0;
  if (type > 5) { trt_SetLastError(87); return 0; }  // DFC_CAPTION..DFC_POPUPMENU
  i32 rc[4] = {rect[0], rect[1], rect[2], rect[3]};
  if (rc[0] >= rc[2] || rc[1] >= rc[3]) return 0;
  const bool pushed = (state & 0x0200u) != 0;   // DFCS_PUSHED
  const bool flat = (state & 0x4000u) != 0;     // DFCS_FLAT
  const bool mono = (state & 0x8000u) != 0;     // DFCS_MONO
  // Interior: button face (checked radio/check fills darker).
  u32 face = 0xC8D0D4u;
  if (state & 0x0400u) face = 0xFFFFFFu;        // DFCS_CHECKED interior
  if (mono) face = 0xFFFFFFu;
  trt_raster::fill(dc, rc[0], rc[1], rc[2], rc[3], face);
  if (flat) {
    trt_raster::frame(dc, rc[0], rc[1], rc[2], rc[3], 0x808080u, 1);
    return 1;
  }
  // BDR_RAISED (5) normally, BDR_SUNKEN (10) when pushed; BF_RECT|BF_SOFT.
  return trt_DrawEdge(dc, rc, pushed ? 10u : 5u, 0x000Fu);  // BF_RECT
}
extern "C" u32 TRT_GUEST_ABI trt_SetTextColor(void* hdc, u32 color);
extern "C" u32 TRT_GUEST_ABI trt_GetTextColor(void* hdc);
static int draw_state_text(void* dc, const void* text, int count, int x,
                           int y, int cx, int cy, u32 flags, bool wide) {
  i32 rc[4] = {x, y, x + (cx > 0 ? cx : 4096), y + (cy > 0 ? cy : 64)};
  const bool disabled = (flags & 0x0020u) != 0;  // DSS_DISABLED
  u32 prev = 0;
  if (disabled) prev = trt_SetTextColor(dc, 0x00808080u);
  const u32 fmt = ((flags & 0x000Fu) == 1u) ? 0x00000800u /*DT_NOPREFIX*/ : 0;
  int r;
  if (wide) {
    r = trt_DrawTextW(dc, (u16*)text, count, rc, fmt);
  } else {
    r = trt_DrawTextA(dc, (const char*)text, count, rc, fmt);
  }
  if (disabled) trt_SetTextColor(dc, prev);
  return r ? 1 : 0;
}
int TRT_STDCALL trt_DrawStateW(void* dc, void* brush, void* proc, u64 data,
                               u64 wdata, int x, int y, int cx, int cy,
                               u32 flags) {
  (void)brush; (void)proc;
  if (!dc || !trt_user32_dc_is_valid(dc)) return 0;
  const u32 kind = flags & 0x000Fu;
  if (kind == 1 || kind == 2) {  // DST_TEXT / DST_PREFIXTEXT
    if (!data) return 0;
    return draw_state_text(dc, (const void*)(uintptr_t)data,
                           wdata ? (int)wdata : -1, x, y, cx, cy, flags, true);
  }
  if (kind == 3) {  // DST_ICON
    int w = 32, h = 32;
    if (data && (uintptr_t)data != 0x00030001ull)
      trt_user32_icon_size((void*)(uintptr_t)data, &w, &h);
    trt_raster::frame(dc, x, y, x + (cx > 0 ? cx : w), y + (cy > 0 ? cy : h),
                      (flags & 0x20u) ? 0x808080u : 0x404040u, 1);
    return 1;
  }
  trt_SetLastError(50);  // DST_BITMAP/DST_COMPLEX not drawn here, named
  LOG("user32: DrawState kind not text/icon -> FALSE (named, not faked)");
  return 0;
}
int TRT_STDCALL trt_DrawStateA(void* dc, void* brush, void* proc, u64 data,
                               u64 wdata, int x, int y, int cx, int cy,
                               u32 flags) {
  (void)brush; (void)proc;
  if (!dc || !trt_user32_dc_is_valid(dc)) return 0;
  const u32 kind = flags & 0x000Fu;
  if (kind == 1 || kind == 2) {
    if (!data) return 0;
    return draw_state_text(dc, (const void*)(uintptr_t)data,
                           wdata ? (int)wdata : -1, x, y, cx, cy, flags, false);
  }
  return trt_DrawStateW(dc, brush, proc, data, wdata, x, y, cx, cy, flags);
}
int TRT_STDCALL trt_GrayStringW(void* dc, void* brush, void* proc, u64 data,
                                int count, int x, int y, int cx, int cy) {
  (void)brush;
  if (!dc || !trt_user32_dc_is_valid(dc)) return 0;
  if (proc) {  // callback form: guest draws itself; not invoked from host
    trt_SetLastError(50);
    LOG("user32: GrayString callback form -> FALSE (named, not faked)");
    return 0;
  }
  if (!data) return 0;
  return draw_state_text(dc, (const void*)(uintptr_t)data, count, x, y, cx,
                         cy, 0x0020u | 1u, true);
}
int TRT_STDCALL trt_GrayStringA(void* dc, void* brush, void* proc, u64 data,
                                int count, int x, int y, int cx, int cy) {
  (void)brush;
  if (!dc || !trt_user32_dc_is_valid(dc)) return 0;
  if (proc) {
    trt_SetLastError(50);
    LOG("user32: GrayString callback form -> FALSE (named, not faked)");
    return 0;
  }
  if (!data) return 0;
  return draw_state_text(dc, (const void*)(uintptr_t)data, count, x, y, cx,
                         cy, 0x0020u | 1u, false);
}
void* TRT_STDCALL trt_DuplicateIcon(void* inst, void* icon) {
  (void)inst;
  if (!icon) { trt_SetLastError(87); return nullptr; }
  int w = 32, h = 32;
  if ((uintptr_t)icon != 0x00030001ull &&
      !trt_user32_icon_size(icon, &w, &h)) {
    trt_SetLastError(1402);  // ERROR_INVALID_CURSOR_HANDLE
    return nullptr;
  }
  void* copy = trt_user32_icon_alloc(w, h);
  if (!copy) trt_SetLastError(8);
  return copy;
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
extern "C" int TRT_STDCALL trt_WideCharToMultiByte(u32,u32,const u16*,int,char*,int,const char*,void*);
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
    if (count) {
      // Wide count can be < byte count under a DBCS/UTF-8 active codepage.
      const int n = trt_MultiByteToWideChar(0,0,(const char*)text,count,tmp.data(),count);
      if (n <= 0) return 0;
      count = n;
    }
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
void* TRT_STDCALL trt_DialogBoxIndirectParamA(void* inst, const void* tmpl,
                                              void* parent, void* proc,
                                              i64 init) {
  // The indirect template is a DLGTEMPLATE (wide fields) for both A/W.
  return dlg_box_indirect(inst, tmpl, dlg_indirect_cap(tmpl), parent, proc,
                          init, "DialogBoxIndirectParamA");
}
int TRT_STDCALL trt_OemToCharA(const char* src,char* dest) {
  if (!src || !dest) { trt_SetLastError(87); return 0; }
  // OEM 437 -> active ANSI codepage through the real tables (was a
  // hardcoded 437->1252 byte map, wrong under a UTF-8/DBCS manifest ACP).
  const int wn = trt_MultiByteToWideChar(437,0,src,-1,nullptr,0);
  if (wn <= 0) return 0;
  std::vector<u16> w((size_t)wn);
  if (trt_MultiByteToWideChar(437,0,src,-1,w.data(),wn) != wn) return 0;
  const int mn = trt_WideCharToMultiByte(0,0,w.data(),-1,nullptr,0,nullptr,nullptr);
  if (mn <= 0) return 0;
  return trt_WideCharToMultiByte(0,0,w.data(),-1,dest,mn,nullptr,nullptr) == mn ? 1 : 0;
}
extern "C" int TRT_GUEST_ABI trt_GetTextExtentPoint32W(void*,const u16*,int,void*);
// Tabbed text drawing lives in bridge_gdi.cpp (raster text path); the
// exports belong to user32, so they register here as well as in gdi32.
extern "C" int TRT_GUEST_ABI trt_gdi_TabbedTextOutA(void*,int,int,const char*,int,int,const int*,int);
extern "C" int TRT_GUEST_ABI trt_gdi_TabbedTextOutW(void*,int,int,const u16*,int,int,const int*,int);
extern "C" u32 TRT_GUEST_ABI trt_gdi_GetTabbedTextExtentA(void*,const char*,int,int,const int*);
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
  return dlg_box_indirect(inst, tmpl, dlg_indirect_cap(tmpl), parent, proc,
                          init, "DialogBoxIndirectParamW");
}
void* TRT_STDCALL trt_DialogBoxParamW(void* inst, const u16* tmpl,
                                      void* parent, void* proc, i64 init) {
  return dlg_box_param(inst, tmpl, parent, proc, init, "DialogBoxParamW");
}
int TRT_STDCALL trt_SetDlgItemTextW(void* hDlg, int nIDDlgItem,
                                    const u16* lpString) {
  if (!trt_dialog_set_item_text(hDlg, nIDDlgItem, lpString)) {
    trt_SetLastError(1421);  // ERROR_CONTROL_ID_NOT_FOUND
    return 0;
  }
  return 1;
}
int TRT_STDCALL trt_SetDlgItemTextA(void* hDlg, int nIDDlgItem,
                                    const char* lpString) {
  std::vector<u16> wide;
  if (lpString)
    for (const char* s = lpString; *s; ++s) wide.push_back((u8)*s);
  wide.push_back(0);
  return trt_SetDlgItemTextW(hDlg, nIDDlgItem, wide.data());
}
u32 TRT_STDCALL trt_GetDlgItemTextW(void* hDlg, int nIDDlgItem, u16* lpString,
                                    int cchMax) {
  if (!lpString || cchMax <= 0) { trt_SetLastError(87); return 0; }
  const int len = trt_dialog_item_text(hDlg, nIDDlgItem, lpString, cchMax);
  if (len < 0) {
    lpString[0] = 0;
    trt_SetLastError(1421);
    return 0;
  }
  return (u32)(len < cchMax ? len : cchMax - 1);
}
u32 TRT_STDCALL trt_GetDlgItemTextA(void* hDlg, int nIDDlgItem, char* lpString,
                                    int cchMax) {
  if (!lpString || cchMax <= 0) { trt_SetLastError(87); return 0; }
  std::vector<u16> wide((size_t)cchMax);
  const u32 len = trt_GetDlgItemTextW(hDlg, nIDDlgItem, wide.data(), cchMax);
  for (u32 i = 0; i < len; ++i)
    lpString[i] = wide[i] < 0x80 ? (char)wide[i] : '?';
  lpString[len] = 0;
  return len;
}
// Button check state per (dialog, control id): no visual controls, but the
// state contract is real -- CheckDlgButton/CheckRadioButton write it and
// IsDlgButtonChecked reads it back (BST_UNCHECKED 0 / CHECKED 1 /
// INDETERMINATE 2).
namespace {
std::mutex g_check_mu;
std::unordered_map<u64, u32> g_checks;
u64 check_key(void* hDlg, int id) {
  return ((u64)(uintptr_t)hDlg << 20) ^ (u64)(u32)id;
}
}  // namespace
int TRT_STDCALL trt_CheckDlgButton(void* hDlg, int nIDButton, u32 uCheck) {
  if (!hDlg) { trt_SetLastError(87); return 0; }
  const u32 value = uCheck > 2 ? 1 : uCheck;
  dlg_control c;
  if (dlg_find_control((u64)(uintptr_t)hDlg, nIDButton, &c)) {
    int handled = 0;
    trt_dialog_control_message((void*)(uintptr_t)c.hwnd, 0x00F1 /*BM_SETCHECK*/,
                               value, 0, &handled);
  }
  std::lock_guard<std::mutex> lk(g_check_mu);
  g_checks[check_key(hDlg, nIDButton)] = value;
  return 1;
}
u32 TRT_STDCALL trt_IsDlgButtonChecked(void* hDlg, int nIDButton) {
  dlg_control c;
  if (dlg_find_control((u64)(uintptr_t)hDlg, nIDButton, &c)) return c.check;
  std::lock_guard<std::mutex> lk(g_check_mu);
  auto it = g_checks.find(check_key(hDlg, nIDButton));
  return it == g_checks.end() ? 0 : it->second;
}
int TRT_STDCALL trt_CheckRadioButton(void* hDlg, int idFirst, int idLast,
                                     int idCheck) {
  if (!hDlg || idFirst > idCheck || idCheck > idLast) {
    trt_SetLastError(87);
    return 0;
  }
  for (int id = idFirst; id <= idLast; ++id) {
    dlg_control c;
    if (dlg_find_control((u64)(uintptr_t)hDlg, id, &c)) {
      int handled = 0;
      trt_dialog_control_message((void*)(uintptr_t)c.hwnd,
                                 0x00F1 /*BM_SETCHECK*/,
                                 id == idCheck ? 1 : 0, 0, &handled);
    }
  }
  std::lock_guard<std::mutex> lk(g_check_mu);
  for (int id = idFirst; id <= idLast; ++id)
    g_checks[check_key(hDlg, id)] = (id == idCheck) ? 1 : 0;
  return 1;  // BOOL success (not the previous state)
}
// MapDialogRect: dialog units -> pixels, x*baseX/4, y*baseY/8.
int TRT_STDCALL trt_MapDialogRect(void* hDlg, i32* lpRect) {
  (void)hDlg;
  if (!lpRect) { trt_SetLastError(87); return 0; }
  const u32 bu = trt_GetDialogBaseUnits();
  const i32 cx = (i32)(bu & 0xFFFF), cy = (i32)(bu >> 16);
  lpRect[0] = lpRect[0] * cx / 4;
  lpRect[1] = lpRect[1] * cy / 8;
  lpRect[2] = lpRect[2] * cx / 4;
  lpRect[3] = lpRect[3] * cy / 8;
  return 1;
}
extern "C" int TRT_STDCALL trt_DestroyWindow(void* hwnd);
i64 TRT_STDCALL trt_DefDlgProcW(void* hDlg, u32 msg, u64 wp, i64 lp) {
  return dlg_def_proc(hDlg, msg, wp, lp);
}
i64 TRT_STDCALL trt_DefDlgProcA(void* hDlg, u32 msg, u64 wp, i64 lp) {
  return dlg_def_proc(hDlg, msg, wp, lp);
}
i64 TRT_STDCALL trt_SendDlgItemMessageW(void* hDlg, int nIDDlgItem, u32 Msg,
                                        u64 wParam, i64 lParam) {
  return trt_dialog_send_item(hDlg, nIDDlgItem, Msg, wParam, lParam, 1);
}
int TRT_STDCALL trt_IsDialogMessageW(void* hDlg, void* lpMsg) {
  // Truthful dialog keyboard handling over the record controls: TRUE
  // only when the message was consumed as Tab/Enter/Escape/Space/
  // arrow/mnemonic navigation or activation. Everything else (mouse,
  // chars, keys for an edit, messages for other windows) returns FALSE
  // so the guest loop translates/dispatches it itself.
  if (!lpMsg) { trt_SetLastError(87); return 0; }
  dlg_state d;
  if (!dlg_copy((u64)(uintptr_t)hDlg, &d)) {
    trt_SetLastError(1400);  // not a dialog this host created
    return 0;
  }
  const dlg_msg* m = (const dlg_msg*)lpMsg;
  if (m->message != 0x0100 /*WM_KEYDOWN*/ &&
      m->message != 0x0104 /*WM_SYSKEYDOWN*/)
    return 0;
  if (m->hwnd && m->hwnd != d.hwnd) {
    u64 owner = 0;
    dlg_control target;
    if (!dlg_control_by_hwnd(m->hwnd, &owner, &target) || owner != d.hwnd)
      return 0;
  }
  const u32 vk = (u32)m->wparam;
  const u64 focus = (u64)(uintptr_t)trt_GetFocus();
  auto tabstops = [&] {
    std::vector<dlg_control> out;
    for (const dlg_control& c : d.controls)
      if ((c.style & 0x00010000u) && (c.style & 0x10000000u) &&
          !(c.style & 0x08000000u))
        out.push_back(c);
    return out;
  };
  auto move_focus = [&](bool previous) -> int {
    const std::vector<dlg_control> stops = tabstops();
    if (stops.empty()) return 0;
    size_t idx = previous ? stops.size() - 1 : 0;
    for (size_t i = 0; i < stops.size(); ++i)
      if (stops[i].hwnd == focus) {
        idx = previous ? (i + stops.size() - 1) % stops.size()
                       : (i + 1) % stops.size();
        break;
      }
    trt_SetFocus((void*)(uintptr_t)stops[idx].hwnd);
    return 1;
  };
  dlg_control focused;
  const bool have_focused = dlg_control_by_hwnd(focus, nullptr, &focused) &&
      [&] { u64 o = 0; dlg_control t;
            return dlg_control_by_hwnd(focus, &o, &t) && o == d.hwnd; }();
  if (vk == 0x09)  // VK_TAB
    return move_focus((trt_GetKeyState(0x10) & 0x8000) != 0);
  if (vk == 0x0D) {  // VK_RETURN: default button, never invented
    if (have_focused && focused.cls_atom == 0x0081 &&
        (focused.style & 0x1000u))  // ES_WANTRETURN edit keeps Enter
      return 0;
    if (have_focused && focused.cls_atom == 0x0080)
      return dlg_activate_control(d, focused) ? 1 : 0;
    dlg_control def;
    if (dlg_find_control(d.hwnd, d.default_id, &def) &&
        def.cls_atom == 0x0080)
      return dlg_activate_control(d, def) ? 1 : 0;
    dlg_send_command(d, d.default_id, 0, def.hwnd);
    return 1;
  }
  if (vk == 0x1B) {  // VK_ESCAPE -> IDCANCEL command
    dlg_control cancel;
    dlg_find_control(d.hwnd, 2, &cancel);
    dlg_send_command(d, 2, 0, cancel.hwnd);
    return 1;
  }
  if (vk == 0x20) {  // VK_SPACE activates a focused button only
    if (have_focused && focused.cls_atom == 0x0080)
      return dlg_activate_control(d, focused) ? 1 : 0;
    return 0;
  }
  if (vk >= 0x25 && vk <= 0x28) {  // arrows move within the group
    if (!have_focused) return 0;
    const bool previous = (vk == 0x25 || vk == 0x26);
    if (!move_focus(previous)) return 0;
    dlg_control now;
    u64 owner = 0;
    if (dlg_control_by_hwnd((u64)(uintptr_t)trt_GetFocus(), &owner, &now) &&
        owner == d.hwnd && now.cls_atom == 0x0080 &&
        (now.style & 0x0Fu) == 9)
      dlg_activate_control(d, now);  // arrowing onto a radio checks it
    return 1;
  }
  // Mnemonic: Alt+<char> (WM_SYSKEYDOWN, or keydown with context bit)
  // matching an &X in a control caption.
  const bool alt = m->message == 0x0104 || (m->lparam & (1ll << 29));
  if (alt && ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9'))) {
    for (size_t i = 0; i < d.controls.size(); ++i) {
      const dlg_control& c = d.controls[i];
      for (size_t j = 0; j + 1 < c.text.size(); ++j) {
        if (c.text[j] != '&') continue;
        u16 ch = c.text[j + 1];
        if (ch >= 'a' && ch <= 'z') ch = (u16)(ch - 'a' + 'A');
        if (ch != vk) continue;
        if (c.cls_atom == 0x0080) return dlg_activate_control(d, c) ? 1 : 0;
        // Static mnemonic focuses the next tabstop after the label.
        for (size_t k = i + 1; k < d.controls.size(); ++k)
          if ((d.controls[k].style & 0x00010000u) &&
              (d.controls[k].style & 0x10000000u)) {
            trt_SetFocus((void*)(uintptr_t)d.controls[k].hwnd);
            return 1;
          }
        return 0;
      }
    }
  }
  return 0;
}
int TRT_STDCALL trt_IsDialogMessageA(void* hDlg, void* lpMsg) {
  return trt_IsDialogMessageW(hDlg, lpMsg);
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
// R17: WH_MSGFILTER/WH_SYSMSGFILTER hooks are stored and really
// invoked by CallMsgFilter; every other type failed named instead of
// returning a handle that never fires.
// Hooks depth (2026-12-22): WH_KEYBOARD (2), WH_GETMESSAGE (3),
// WH_CALLWNDPROC (4) and WH_MOUSE (7) now really fire in-process for
// hooks installed on a known in-process thread -- WH_GETMESSAGE /
// WH_KEYBOARD / WH_MOUSE at queue retrieval in GetMessage/PeekMessage
// (bridge_user32.cpp), WH_CALLWNDPROC before a sent message reaches
// its window proc. Named honest, never fake success:
//  - global hooks (dwThreadId==0) for those four types would have to
//    inject into other processes: parked, ERROR_NOT_SUPPORTED. (The
//    msgfilter pair keeps R17 behaviour: dwThreadId 0 means this
//    process's CallMsgFilter chain, which is all that exists here.)
//  - low-level WH_KEYBOARD_LL/WH_MOUSE_LL: no host low-level input
//    hook in the AppContainer, parked ERROR_NOT_SUPPORTED so a guest
//    that would disable its own input path in favour of LL falls back
//    instead of silently getting no input.
//  - every other hook type (CBT, shell, journal, debug, ...):
//    ERROR_NOT_SUPPORTED; WH_CALLWNDPROCRET included.
//  - a dwThreadId that is neither the calling thread nor any window
//    record's creating thread: ERROR_INVALID_THREAD_ID (1444).
// Chain: newest first; a hook that does not call CallNextHookEx stops
// the chain, as Windows. Hook procs run through trt_call_guest, the
// same host->guest boundary as window procs. Re-entering the same
// hook type on one thread (a hook that pumps/sends) does not refire
// that type, which bounds recursion the way the queue bounds it.
// Hot keys are a real registry: duplicate (hwnd,id) fails with
// ERROR_HOTKEY_ALREADY_REGISTERED; WM_HOTKEY delivery on a real key
// press is not wired (host input has no hotkey dispatch), so
// registration is bookkeeping only and says so in the log once.
namespace {
struct hook_rec { void* handle; int type; void* proc; u32 tid; };
std::mutex g_hook_mu;
std::vector<hook_rec> g_hooks;
std::atomic<uintptr_t> g_next_hook{0x000A1000ULL};
struct hotkey_rec { u64 hwnd; int id; u32 mods; u32 vk; };
std::vector<hotkey_rec> g_hotkeys;

bool hook_type_invoked(int t) {
  return t == -1 /*WH_MSGFILTER*/ || t == 6 /*WH_SYSMSGFILTER*/ ||
         t == 2 /*WH_KEYBOARD*/ || t == 3 /*WH_GETMESSAGE*/ ||
         t == 4 /*WH_CALLWNDPROC*/ || t == 7 /*WH_MOUSE*/;
}
bool hook_thread_known(u32 tid) {
  if (tid == trt_GetCurrentThreadId()) return true;
  for (const trt_window_info& w : win_snapshot())
    if (w.thread_id == tid) return true;
  return false;
}
bool hook_still_registered(void* handle) {
  std::lock_guard<std::mutex> lk(g_hook_mu);
  for (const hook_rec& h : g_hooks)
    if (h.handle == handle) return true;
  return false;
}
i64 hook_invoke(const hook_rec& r, int code, u64 wp, i64 lp) {
  return (i64)trt_call_guest(r.proc, (u64)(i64)code, wp, (u64)lp, 0);
}
// One in-flight chain per nesting level; CallNextHookEx advances the
// innermost frame. Snapshot procs are guest code, never freed, and a
// hook unhooked mid-chain is skipped by the still-registered check.
struct hook_chain_frame {
  std::vector<hook_rec> chain;  // newest first
  size_t pos = 0;
};
thread_local std::vector<hook_chain_frame> t_hook_frames;
thread_local unsigned t_hook_firing_mask = 0;  // bit (type + 1)

// Fire the newest matching hook; older hooks run only via its
// CallNextHookEx. Returns the chain result (0 when no hook matches).
// Matches type (or also_type, for the msgfilter pair) installed on
// scope_tid, plus tid 0 when match_tid0 (msgfilter only). No template:
// this TU lives inside extern "C".
i64 hook_fire(int type, int also_type, u32 scope_tid, bool match_tid0,
              int code, u64 wp, i64 lp) {
  const unsigned bit = 1u << (unsigned)(type + 1);
  if (t_hook_firing_mask & bit) return 0;  // same-type re-entry guard
  hook_chain_frame frame;
  {
    std::lock_guard<std::mutex> lk(g_hook_mu);
    for (size_t i = g_hooks.size(); i > 0; --i) {
      const hook_rec& h = g_hooks[i - 1];
      if ((h.type == type || h.type == also_type) &&
          (h.tid == scope_tid || (match_tid0 && h.tid == 0)))
        frame.chain.push_back(h);
    }
  }
  if (frame.chain.empty()) return 0;
  t_hook_firing_mask |= bit;
  t_hook_frames.push_back(std::move(frame));
  const hook_rec first = t_hook_frames.back().chain[0];
  const i64 rc = hook_invoke(first, code, wp, lp);
  t_hook_frames.pop_back();
  t_hook_firing_mask &= ~bit;
  return rc;
}
}  // namespace
int TRT_STDCALL trt_RegisterHotKey(void* hWnd, int id, u32 fsModifiers, u32 vk) {
  const u64 hv = (u64)(uintptr_t)hWnd;
  if (hv && !win_valid(hv)) { win_invalid(); return 0; }
  if (!vk || vk > 0xFF) { trt_SetLastError(87); return 0; }
  std::lock_guard<std::mutex> lk(g_hook_mu);
  for (const hotkey_rec& h : g_hotkeys) {
    if (h.hwnd == hv && h.id == id) {
      trt_SetLastError(1409);  // ERROR_HOTKEY_ALREADY_REGISTERED
      return 0;
    }
  }
  g_hotkeys.push_back({hv, id, fsModifiers, vk});
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: RegisterHotKey recorded; WM_HOTKEY dispatch not wired");
  return 1;
}
int TRT_STDCALL trt_UnregisterHotKey(void* hWnd, int id) {
  const u64 hv = (u64)(uintptr_t)hWnd;
  std::lock_guard<std::mutex> lk(g_hook_mu);
  for (size_t i = 0; i < g_hotkeys.size(); ++i) {
    if (g_hotkeys[i].hwnd == hv && g_hotkeys[i].id == id) {
      g_hotkeys.erase(g_hotkeys.begin() + (long)i);
      return 1;
    }
  }
  trt_SetLastError(87);
  return 0;
}
void* TRT_STDCALL trt_SetWindowsHookExW(int idHook, void* lpfn, void* hmod, u32 dwThreadId) {
  (void)hmod;
  if (!lpfn) { trt_SetLastError(87); return nullptr; }
  if (!hook_type_invoked(idHook)) {
    char line[192];
    if (idHook == 13 /*WH_KEYBOARD_LL*/ || idHook == 14 /*WH_MOUSE_LL*/)
      snprintf(line, sizeof(line),
               "user32: SetWindowsHookEx(type=%d) -> ERROR_NOT_SUPPORTED "
               "(low-level hooks parked: no host LL input hook; use a "
               "thread WH_KEYBOARD/WH_MOUSE hook)", idHook);
    else
      snprintf(line, sizeof(line),
               "user32: SetWindowsHookEx(type=%d) -> ERROR_NOT_SUPPORTED "
               "(hook type parked: not invoked in-process)", idHook);
    LOG(line);
    trt_SetLastError(50);  // ERROR_NOT_SUPPORTED
    return nullptr;
  }
  const bool msgfilter = idHook == -1 || idHook == 6;
  if (dwThreadId == 0 && !msgfilter) {
    char line[192];
    snprintf(line, sizeof(line),
             "user32: SetWindowsHookEx(type=%d, global) -> "
             "ERROR_NOT_SUPPORTED (global hooks parked: cross-process "
             "injection does not exist here; install on a thread)",
             idHook);
    LOG(line);
    trt_SetLastError(50);  // ERROR_NOT_SUPPORTED
    return nullptr;
  }
  if (dwThreadId != 0 && !hook_thread_known(dwThreadId)) {
    char line[160];
    snprintf(line, sizeof(line),
             "user32: SetWindowsHookEx(type=%d, tid=%u) -> "
             "ERROR_INVALID_THREAD_ID (not an in-process thread)",
             idHook, dwThreadId);
    LOG(line);
    trt_SetLastError(1444);  // ERROR_INVALID_THREAD_ID
    return nullptr;
  }
  void* handle = (void*)g_next_hook.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lk(g_hook_mu);
  g_hooks.push_back({handle, idHook, lpfn, dwThreadId});
  return handle;
}
void* TRT_STDCALL trt_SetWindowsHookExA(int idHook, void* lpfn, void* hmod, u32 dwThreadId) {
  return trt_SetWindowsHookExW(idHook, lpfn, hmod, dwThreadId);
}
int TRT_STDCALL trt_UnhookWindowsHookEx(void* hhk) {
  std::lock_guard<std::mutex> lk(g_hook_mu);
  for (size_t i = 0; i < g_hooks.size(); ++i) {
    if (g_hooks[i].handle == hhk) {
      g_hooks.erase(g_hooks.begin() + (long)i);
      return 1;
    }
  }
  trt_SetLastError(87);
  return 0;
}
i64 TRT_STDCALL trt_CallNextHookEx(void* hhk, int nCode, u64 wParam, i64 lParam) {
  // Inside a hook proc: advance the innermost in-flight chain to the
  // next older hook (hhk is ignored by Windows here too), skipping
  // hooks unhooked since the chain snapshot was taken.
  if (!t_hook_frames.empty()) {
    const size_t depth = t_hook_frames.size() - 1;
    size_t next = t_hook_frames[depth].pos + 1;
    while (next < t_hook_frames[depth].chain.size() &&
           !hook_still_registered(t_hook_frames[depth].chain[next].handle))
      ++next;
    if (next >= t_hook_frames[depth].chain.size()) return 0;
    t_hook_frames[depth].pos = next;
    const hook_rec rec = t_hook_frames[depth].chain[next];
    return hook_invoke(rec, nCode, wParam, lParam);
  }
  // Outside a hook proc: next older hook of the same type and thread
  // scope as hhk, as Windows does.
  hook_rec next{};
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(g_hook_mu);
    for (size_t i = 0; i < g_hooks.size() && !found; ++i) {
      if (g_hooks[i].handle != hhk) continue;
      for (size_t j = i; j-- > 0;) {
        if (g_hooks[j].type == g_hooks[i].type &&
            (g_hooks[j].tid == g_hooks[i].tid || g_hooks[j].tid == 0)) {
          next = g_hooks[j];
          found = true;
          break;
        }
      }
    }
  }
  if (!found) return 0;
  return hook_invoke(next, nCode, wParam, lParam);
}
namespace {
// Returns TRUE when a msgfilter hook consumed the message. Both
// msgfilter types share one chain, newest first, as R17 had them.
bool call_msg_filter_hooks(const void* msg, int code) {
  const u32 cur = trt_GetCurrentThreadId();
  const i64 rc = hook_fire(-1 /*WH_MSGFILTER*/, 6 /*WH_SYSMSGFILTER*/,
                           cur, true, code, 0, (i64)(uintptr_t)msg);
  return rc != 0;
}

struct hook_msg_layout {
  u64 hwnd; u32 message; u32 pad; u64 wParam; i64 lParam; u32 time;
  i32 pt[2];
};
bool hook_msg_is_key(u32 m) {
  return m == 0x0100 /*WM_KEYDOWN*/ || m == 0x0101 /*WM_KEYUP*/ ||
         m == 0x0104 /*WM_SYSKEYDOWN*/ || m == 0x0105 /*WM_SYSKEYUP*/;
}
bool hook_msg_is_mouse(u32 m) {
  return (m >= 0x0200 && m <= 0x020E) /*WM_MOUSEMOVE..WM_MOUSEHWHEEL*/ ||
         (m >= 0x00A0 && m <= 0x00AD) /*WM_NCMOUSEMOVE..*/;
}
}  // namespace

// Queue-retrieval hooks, called by GetMessage/PeekMessage after a
// message is filled. WH_GETMESSAGE fires first and may modify the
// MSG; then WH_KEYBOARD (wParam=vkey, lParam=keystroke flags) or
// WH_MOUSE (wParam=message, lParam=MOUSEHOOKSTRUCT*) for input
// messages. Returns 1 when a keyboard/mouse hook returned nonzero
// (suppress); the caller drops the message only if it was removed.
extern "C" int trt_user32_hooks_on_retrieve(void* msg_ptr, int removed) {
  if (!msg_ptr) return 0;
  hook_msg_layout* m = (hook_msg_layout*)msg_ptr;
  const u32 cur = trt_GetCurrentThreadId();
  hook_fire(3 /*WH_GETMESSAGE*/, 3, cur, false, 0 /*HC_ACTION*/,
            removed ? 1 /*PM_REMOVE*/ : 0 /*PM_NOREMOVE*/,
            (i64)(uintptr_t)msg_ptr);
  if (hook_msg_is_key(m->message)) {
    const i64 rc = hook_fire(2 /*WH_KEYBOARD*/, 2, cur, false,
                             0 /*HC_ACTION*/, m->wParam, m->lParam);
    return rc != 0 ? 1 : 0;
  }
  if (hook_msg_is_mouse(m->message)) {
    // MOUSEHOOKSTRUCT (Win64): pt, hwnd, wHitTestCode, dwExtraInfo.
    // The queue carries no NC hit test, so wHitTestCode is HTCLIENT.
    struct mouse_hook_struct {
      i32 pt[2]; u64 hwnd; u32 hit; u32 pad; u64 extra;
    };
    mouse_hook_struct s{};
    s.pt[0] = m->pt[0];
    s.pt[1] = m->pt[1];
    s.hwnd = m->hwnd;
    s.hit = 1;  // HTCLIENT
    s.extra = (u64)t_msg_extra_info;
    const i64 rc = hook_fire(7 /*WH_MOUSE*/, 7, cur, false,
                             0 /*HC_ACTION*/, m->message,
                             (i64)(uintptr_t)&s);
    return rc != 0 ? 1 : 0;
  }
  return 0;
}

// WH_CALLWNDPROC, called by dispatch() before a sent message reaches
// its window proc. Scope is the destination window's thread, as
// Windows; wParam is nonzero when the sender is that same thread.
// The hook return value is ignored, as Windows.
extern "C" void trt_user32_hooks_on_send(u64 hwnd, u32 msg, u64 wp,
                                         i64 lp, u32 window_tid) {
  const u32 scope = window_tid ? window_tid : trt_GetCurrentThreadId();
  // CWPSTRUCT (Win64): lParam, wParam, message, hwnd.
  struct cwp_struct {
    i64 lParam; u64 wParam; u32 message; u32 pad; u64 hwnd;
  };
  cwp_struct cwp{};
  cwp.lParam = lp;
  cwp.wParam = wp;
  cwp.message = msg;
  cwp.hwnd = hwnd;
  hook_fire(4 /*WH_CALLWNDPROC*/, 4, scope, false, 0 /*HC_ACTION*/,
            trt_GetCurrentThreadId() == scope ? 1 : 0,
            (i64)(uintptr_t)&cwp);
}
static std::atomic<u32> g_winevent_hook_count{0};
static std::atomic<uintptr_t> g_next_winevent_hook{0x000A0002ULL};
void* TRT_STDCALL trt_SetWinEventHook(u32 eventMin, u32 eventMax, void* hmodWinEventProc,
                                      void* pfnWinEventProc, u32 idProcess, u32 idThread, u32 dwFlags) {
  (void)eventMin; (void)eventMax; (void)hmodWinEventProc; (void)pfnWinEventProc;
  (void)idProcess; (void)idThread; (void)dwFlags;
  g_winevent_hook_count.fetch_add(1, std::memory_order_relaxed);
  return (void*)g_next_winevent_hook.fetch_add(1, std::memory_order_relaxed);
}
int TRT_STDCALL trt_UnhookWinEvent(void* hWinEventHook) {
  if (!hWinEventHook) return 0;
  u32 cur = g_winevent_hook_count.load(std::memory_order_relaxed);
  while (cur > 0 && !g_winevent_hook_count.compare_exchange_weak(cur, cur - 1)) {}
  return 1;
}
int TRT_STDCALL trt_IsWinEventHookInstalled(u32 event) {
  (void)event;
  return g_winevent_hook_count.load(std::memory_order_relaxed) > 0 ? 1 : 0;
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
// OpenInputDesktop: the console has no interactive session desktop, but the
// desktop machinery models each desktop as a slot record (0xDE57xxxx). Answer
// with a fresh desktop record named "Default": a non-NULL handle consistent
// with CreateDesktop and accepted by CloseDesktop, so callers that probe for
// the input desktop can proceed and release it. Returns NULL only when the
// 16-slot table is exhausted (ERROR_NOT_ENOUGH_MEMORY).
void* TRT_STDCALL trt_OpenInputDesktop(u32 /*dwFlags*/, int /*fInherit*/,
                                       u32 /*dwDesiredAccess*/) {
  void* h = desktop_alloc(false, "Default");
  if (!h) trt_SetLastError(8);  // ERROR_NOT_ENOUGH_MEMORY
  return h;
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
// R17: SendInput really injects through the same input state/messages
// host input feeds (key state, WM_KEYDOWN/UP, WM_MOUSE*, raw input,
// last-input tick). It used to return cInputs and inject nothing, so
// keybd_event/mouse_event/SendInput guests silently lost their input.
// INPUT layout: type u32, then MOUSEINPUT/KEYBDINPUT/HARDWAREINPUT.
// cbSize is 40 for a PE64 guest, 28 for PE32; field offsets differ
// only in dwExtraInfo width, which is read but only stored.
u32 TRT_STDCALL trt_SendInput(u32 cInputs, void* pInputs, int cbSize) {
  if (!pInputs || (cbSize != 40 && cbSize != 28)) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  const bool wide = cbSize == 40;
  const u8* base = (const u8*)pInputs;
  auto rd32 = [](const u8* p) {
    u32 v; memcpy(&v, p, 4); return v;
  };
  auto rd16 = [](const u8* p) {
    u16 v; memcpy(&v, p, 2); return v;
  };
  u32 inserted = 0;
  for (u32 i = 0; i < cInputs; ++i) {
    const u8* in = base + (size_t)i * (size_t)cbSize;
    const u32 type = rd32(in);
    const u8* u = in + (wide ? 8 : 4);  // union offset
    if (type == 1 /*INPUT_KEYBOARD*/) {
      const u16 vk = rd16(u), scan = rd16(u + 2);
      const u32 flags = rd32(u + 4);
      const u64 extra = wide ? (u64)rd32(u + 16) | ((u64)rd32(u + 20) << 32)
                             : rd32(u + 12);
      trt_SetMessageExtraInfo((i64)extra);
      const bool up = (flags & 0x0002 /*KEYEVENTF_KEYUP*/) != 0;
      if (flags & 0x0004 /*KEYEVENTF_UNICODE*/) {
        if (!up && scan) trt_input_char_event(scan);
      } else {
        u16 real_vk = vk;
        u16 real_scan = scan;
        if (flags & 0x0008 /*KEYEVENTF_SCANCODE*/) {
          real_vk = (u16)trt_MapVirtualKeyW(
              scan, (flags & 0x0001) ? 3 /*MAPVK_VSC_TO_VK_EX*/
                                     : 1 /*MAPVK_VSC_TO_VK*/);
          if (!real_vk) { trt_SetLastError(87); break; }
        }
        if (!real_vk || real_vk > 0xFF) { trt_SetLastError(87); break; }
        trt_input_key_event2(real_vk, !up, real_scan,
                             (flags & 0x0001 /*KEYEVENTF_EXTENDEDKEY*/) ? 1 : 0,
                             0);
      }
      ++inserted;
    } else if (type == 0 /*INPUT_MOUSE*/) {
      const i32 dx = (i32)rd32(u), dy = (i32)rd32(u + 4);
      const u32 data = rd32(u + 8), flags = rd32(u + 12);
      const u64 extra = wide ? (u64)rd32(u + 24) | ((u64)rd32(u + 28) << 32)
                             : rd32(u + 20);
      trt_SetMessageExtraInfo((i64)extra);
      if (flags & 0x0001 /*MOUSEEVENTF_MOVE*/) {
        if (flags & 0x8000 /*MOUSEEVENTF_ABSOLUTE*/) {
          int w = 1920, h = 1080;
          trt_display_size(&w, &h);
          const i32 ax = (i32)((i64)dx * (w > 0 ? w - 1 : 0) / 65535);
          const i32 ay = (i32)((i64)dy * (h > 0 ? h - 1 : 0) / 65535);
          trt_input_mouse_move(ax, ay);
        } else if (dx || dy) {
          trt_input_mouse_delta_raw(dx, dy);
        }
      }
      struct btn_flag { u32 flag; int btn; bool down; };
      static const btn_flag k_btns[] = {
          {0x0002, 0, true},  {0x0004, 0, false},   // LEFT
          {0x0008, 1, true},  {0x0010, 1, false},   // RIGHT
          {0x0020, 2, true},  {0x0040, 2, false},   // MIDDLE
      };
      for (const btn_flag& b : k_btns)
        if (flags & b.flag) trt_input_mouse_button(b.btn, b.down);
      if (flags & 0x0080 /*MOUSEEVENTF_XDOWN*/)
        trt_input_mouse_button(data == 2 ? 4 : 3, true);
      if (flags & 0x0100 /*MOUSEEVENTF_XUP*/)
        trt_input_mouse_button(data == 2 ? 4 : 3, false);
      if (flags & 0x0800 /*MOUSEEVENTF_WHEEL*/)
        trt_input_wheel((i32)data);
      if (flags & 0x1000 /*MOUSEEVENTF_HWHEEL*/)
        trt_input_wheel_h((i32)data);
      ++inserted;
    } else {
      // INPUT_HARDWARE has no device behind it here; stop and report
      // how many events were really inserted before it.
      char line[112];
      snprintf(line, sizeof(line),
               "user32: SendInput type=%u -> ERROR_NOT_SUPPORTED "
               "(inserted %u of %u)", type, inserted, cInputs);
      LOG(line);
      trt_SetLastError(50);  // ERROR_NOT_SUPPORTED
      break;
    }
  }
  return inserted;
}
void TRT_STDCALL trt_mouse_event(u32 dwFlags, u32 dx, u32 dy, u32 dwData,
                                u64 dwExtraInfo) {
  // Legacy spelling of one mouse INPUT (same flag values).
  struct { u32 type; u32 pad; i32 dx; i32 dy; u32 data; u32 flags;
           u32 time; u32 pad2; u64 extra; } input{};
  input.type = 0;
  input.dx = (i32)dx;
  input.dy = (i32)dy;
  input.data = dwData;
  input.flags = dwFlags;
  input.extra = dwExtraInfo;
  trt_SendInput(1, &input, (int)sizeof(input));
}

void TRT_STDCALL trt_keybd_event(u8 vk, u8 scan, u32 flags, u64 extra) {
  // INPUT {type=INPUT_KEYBOARD(1), ki{wVk,wScan,dwFlags,time,dwExtraInfo}}
  // 40-byte PE64 INPUT: union at +8, dwExtraInfo at +24.
  struct { u32 type; u32 pad; u16 vk; u16 scan; u32 flags; u32 time;
           u32 pad2; u64 extra; u32 pad3; u32 pad4; } input{};
  static_assert(sizeof(input) == 40, "INPUT layout");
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
  return dlg_create_param(hInst, tmpl, parent, dlgProc, initParam,
                          "CreateDialogParamW");
}
void* TRT_STDCALL trt_CreateDialogParamA(void* hInst, const char* tmpl,
                                         void* parent, void* dlgProc,
                                         i64 initParam) {
  const uintptr_t v = (uintptr_t)tmpl;
  if (v <= 0xFFFF)
    return dlg_create_param(hInst, (const u16*)v, parent, dlgProc, initParam,
                            "CreateDialogParamA");
  std::vector<u16> name;
  for (const char* s = tmpl; *s; ++s) name.push_back((u8)*s);
  name.push_back(0);
  return dlg_create_param(hInst, name.data(), parent, dlgProc, initParam,
                          "CreateDialogParamA");
}
void* TRT_STDCALL trt_CreateDialogIndirectParamW(void* hInst,
                                                 const void* tmpl,
                                                 void* parent, void* dlgProc,
                                                 i64 initParam) {
  return dlg_create(hInst, tmpl, dlg_indirect_cap(tmpl), parent, dlgProc,
                    initParam, false, "CreateDialogIndirectParamW");
}
void* TRT_STDCALL trt_CreateDialogIndirectParamA(void* hInst,
                                                 const void* tmpl,
                                                 void* parent, void* dlgProc,
                                                 i64 initParam) {
  return dlg_create(hInst, tmpl, dlg_indirect_cap(tmpl), parent, dlgProc,
                    initParam, false, "CreateDialogIndirectParamA");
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
  std::string reg_found;
  { std::lock_guard<std::mutex> lk(g_cb_mu);
    for (const auto& kv : g_cb_reg_names) if (kv.first == format) { reg_found = kv.second; break; } }
  const char* name = reg_found.empty() ? nullptr : reg_found.c_str();
  if (!name) {
    switch (format) {
      case 1: name = "CF_TEXT"; break;
      case 2: name = "CF_BITMAP"; break;
      case 7: name = "CF_OEMTEXT"; break;
      case 8: name = "CF_DIB"; break;
      case 13: name = "CF_UNICODETEXT"; break;
      case 15: name = "CF_HDROP"; break;
      default: name = "CustomClipboardFormat"; break;
    }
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

namespace {
std::mutex g_msg_filter_mu;
std::unordered_map<u64, std::unordered_map<u32, u32>> g_msg_filters;
}  // namespace
int TRT_GUEST_ABI trt_ChangeWindowMessageFilter(u32 msg, u32 dwFlag) {
  // Process-wide filter (hwnd key 0). MSGFLT_ADD=1, MSGFLT_REMOVE=2.
  if (dwFlag != 1 && dwFlag != 2) { trt_SetLastError(87); return 0; }
  std::lock_guard<std::mutex> lk(g_msg_filter_mu);
  if (dwFlag == 1) g_msg_filters[0][msg] = 1;
  else g_msg_filters[0].erase(msg);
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
  if (!hwnd || !pULWInfo) { trt_SetLastError(87); return 0; }
  return trt_UpdateLayeredWindow(hwnd, nullptr, nullptr, nullptr, nullptr,
                                 nullptr, 0, nullptr, 0);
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


u32 TRT_STDCALL trt_GetWindowModuleFileNameW(void* hwnd, u16* buf, u32 max_cch) {
  if (!hwnd || !trt_IsWindow(hwnd)) {
    trt_SetLastError(1400);  // ERROR_INVALID_WINDOW_HANDLE
    return 0;
  }
  if (!buf || max_cch == 0) return 0;
  void* hinst = (void*)(uintptr_t)trt_GetWindowLongPtrW((u64)(uintptr_t)hwnd, -6);  // GWLP_HINSTANCE
  return trt_GetModuleFileNameW(hinst, buf, max_cch);
}

u32 TRT_STDCALL trt_GetWindowModuleFileNameA(void* hwnd, char* buf, u32 max_cch) {
  if (!hwnd || !trt_IsWindow(hwnd)) {
    trt_SetLastError(1400);  // ERROR_INVALID_WINDOW_HANDLE
    return 0;
  }
  if (!buf || max_cch == 0) return 0;
  void* hinst = (void*)(uintptr_t)trt_GetWindowLongPtrW((u64)(uintptr_t)hwnd, -6);  // GWLP_HINSTANCE
  return trt_GetModuleFileNameA(hinst, buf, max_cch);
}

int TRT_STDCALL trt_GetCurrentInputMessageSource(void* out_src) {
  if (!out_src) {
    trt_SetLastError(87);  // ERROR_INVALID_PARAMETER
    return 0;
  }
  u32* fields = (u32*)out_src;
  fields[0] = 0;  // IMDT_UNAVAILABLE
  fields[1] = 0;  // IMO_UNAVAILABLE
  return 1;
}

i32 TRT_STDCALL trt_DisplayConfigSetDeviceInfo(const void* /*req*/) {
  return 50;  // ERROR_NOT_SUPPORTED (console display topology is fixed)
}


// ============================================================================
// Wine MSIX completion batch (Lane 4)
// ============================================================================
extern "C" {
extern u64 TRT_STDCALL trt_SetTimer(void* hwnd, u64 id, u32 ms, void* callback);
extern int TRT_STDCALL trt_KillTimer(void* hwnd, u64 id);
extern void* TRT_STDCALL trt_GetFocus(void);
extern void* TRT_STDCALL trt_GetCapture(void);
extern int TRT_STDCALL trt_GetClientRect(void* hwnd, void* lpRect);
extern i32 TRT_STDCALL trt_GetWindowLongA(void* hwnd, int idx);
}

static std::atomic<u32> g_autorot_pref{0};
int TRT_STDCALL trt_GetAutoRotationState(u32* pState) {
  if (!pState) { trt_SetLastError(87); return 0; }
  *pState = 0x10u | 0x20u;
  return 1;
}
int TRT_STDCALL trt_GetDisplayAutoRotationPreferences(u32* pOrientation) {
  if (!pOrientation) { trt_SetLastError(87); return 0; }
  *pOrientation = g_autorot_pref.load(std::memory_order_relaxed);
  return 1;
}
int TRT_STDCALL trt_SetDisplayAutoRotationPreferences(u32 orientation) {
  if (orientation > 0x0Fu) { trt_SetLastError(87); return 0; }
  g_autorot_pref.store(orientation, std::memory_order_relaxed);
  return 1;
}

int TRT_STDCALL trt_GetScrollRange(void* hwnd, int nBar, i32* lpMinPos, i32* lpMaxPos) {
  if (!lpMinPos || !lpMaxPos) { trt_SetLastError(87); return 0; }
  scroll_info p{28, 1, 0, 0, 0, 0, 0};
  if (!scroll_change(hwnd, nBar, &p, false, nullptr)) return 0;
  *lpMinPos = p.lo; *lpMaxPos = p.hi;
  return 1;
}
int TRT_STDCALL trt_EnableScrollBar(void* hwnd, u32 wSBflags, u32 wArrows) {
  (void)wSBflags; (void)wArrows;
  i32 r[4]; if (!trt_user32_window_rect(hwnd, r)) { trt_SetLastError(1400); return 0; }
  return 1;
}
int TRT_STDCALL trt_ShowScrollBar(void* hwnd, int wBar, int bShow) {
  (void)wBar; (void)bShow;
  i32 r[4]; if (!trt_user32_window_rect(hwnd, r)) { trt_SetLastError(1400); return 0; }
  return 1;
}
int TRT_STDCALL trt_GetScrollBarInfo(void* hwnd, i32 idObject, void* psbi) {
  if (!psbi || *(const u32*)psbi != 60u) { trt_SetLastError(87); return 0; }
  i32 r[4]; if (!trt_user32_window_rect(hwnd, r)) { trt_SetLastError(1400); return 0; }
  (void)idObject;
  u8* out = (u8*)psbi; memset(out + 4, 0, 56);
  i32* rc = (i32*)(out + 4);
  rc[0] = r[2] - 16; rc[1] = r[1]; rc[2] = r[2]; rc[3] = r[3];
  *(i32*)(out + 20) = 16; *(i32*)(out + 24) = 16; *(i32*)(out + 28) = 48;
  return 1;
}

static std::unordered_map<uintptr_t, u32> g_menu_default_item;
static std::unordered_map<uintptr_t, u32> g_menu_help_id;

int TRT_STDCALL trt_IsMenu(void* hMenu) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  return menus.count((uintptr_t)hMenu) ? 1 : 0;
}
int TRT_STDCALL trt_InsertMenuA(void* hMenu, u32 uPosition, u32 uFlags, u64 uIDNewItem, const char* lpNewItem) {
  return menu_write(hMenu, uPosition, uFlags, uIDNewItem, lpNewItem, true, false);
}
int TRT_STDCALL trt_CheckMenuRadioItem(void* hMenu, u32 first, u32 last, u32 check, u32 flags) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* list = lookup_menu(hMenu);
  if (!list) return 0;
  const bool by_pos = (flags & 0x400u) != 0;
  bool found = false;
  for (size_t i = 0; i < list->size(); ++i) {
    const u32 key = by_pos ? (u32)i : (u32)(*list)[i].id;
    if (key >= first && key <= last) {
      if (key == check) { (*list)[i].flags |= 0x0008u | 0x0200u; found = true; }
      else { (*list)[i].flags &= ~(0x0008u | 0x0200u); }
    }
  }
  if (!found) { trt_SetLastError(1456); return 0; }
  return 1;
}
int TRT_STDCALL trt_GetMenuStringA(void* hMenu, u32 uIDItem, char* lpString, int cchMax, u32 flags) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* item = menu_find(hMenu, uIDItem, flags);
  if (!item) return 0;
  const int len = (int)item->text.size();
  if (!lpString || cchMax <= 0) return len;
  const int copy = len < cchMax - 1 ? len : cchMax - 1;
  for (int i = 0; i < copy; ++i) lpString[i] = (char)(item->text[i] & 0x7Fu);
  lpString[copy] = 0;
  return copy;
}
int TRT_STDCALL trt_GetMenuInfo(void* hMenu, void* lpmi) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  if (!lookup_menu(hMenu)) return 0;
  if (!lpmi || *(const u32*)lpmi < 28u) { trt_SetLastError(87); return 0; }
  const u32 cb = *(const u32*)lpmi;
  const u32 fMask = ((const u32*)lpmi)[1];
  memset((u8*)lpmi + 8, 0, cb - 8);
  if (fMask & 0x00000002u) {
    auto it = g_menu_help_id.find((uintptr_t)hMenu);
    if (it != g_menu_help_id.end() && cb >= 24) ((u32*)lpmi)[4] = it->second;
  }
  return 1;
}
u32 TRT_STDCALL trt_GetMenuDefaultItem(void* hMenu, u32 fByPos, u32 gmdiFlags) {
  (void)gmdiFlags;
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* list = lookup_menu(hMenu);
  if (!list) return (u32)-1;
  auto it = g_menu_default_item.find((uintptr_t)hMenu);
  if (it == g_menu_default_item.end()) return (u32)-1;
  if (!fByPos) return it->second;
  for (size_t i = 0; i < list->size(); ++i) if ((u32)(*list)[i].id == it->second) return (u32)i;
  return (u32)-1;
}
int TRT_STDCALL trt_SetMenuDefaultItem(void* hMenu, u32 uItem, u32 fByPos) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* list = lookup_menu(hMenu);
  if (!list) return 0;
  if (uItem == (u32)-1) { g_menu_default_item.erase((uintptr_t)hMenu); return 1; }
  if (fByPos) {
    if (uItem >= list->size()) { trt_SetLastError(1456); return 0; }
    g_menu_default_item[(uintptr_t)hMenu] = (u32)(*list)[uItem].id;
    return 1;
  }
  g_menu_default_item[(uintptr_t)hMenu] = uItem;
  return 1;
}
u32 TRT_STDCALL trt_GetMenuContextHelpId(void* hMenu) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  if (!lookup_menu(hMenu)) return 0;
  auto it = g_menu_help_id.find((uintptr_t)hMenu);
  return it != g_menu_help_id.end() ? it->second : 0;
}
int TRT_STDCALL trt_SetMenuContextHelpId(void* hMenu, u32 dwContextHelpId) {
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  if (!lookup_menu(hMenu)) return 0;
  g_menu_help_id[(uintptr_t)hMenu] = dwContextHelpId;
  return 1;
}
i32 TRT_STDCALL trt_GetMenuCheckMarkDimensions(void) { return (15 << 16) | 15; }
int TRT_STDCALL trt_GetMenuBarInfo(void* hwnd, i32 idObject, i32 idItem, void* pmbi) {
  (void)idObject; (void)idItem;
  if (!pmbi || *(const u32*)pmbi < 32u) { trt_SetLastError(87); return 0; }
  i32 r[4]; if (!trt_user32_window_rect(hwnd, r)) { trt_SetLastError(1400); return 0; }
  const u32 cb = *(const u32*)pmbi;
  memset((u8*)pmbi + 4, 0, cb - 4);
  i32* rc = (i32*)((u8*)pmbi + 4);
  rc[0] = r[0]; rc[1] = r[1]; rc[2] = r[2]; rc[3] = r[1] + 20;
  return 1;
}
int TRT_STDCALL trt_HiliteMenuItem(void* hwnd, void* hMenu, u32 uIDHiliteItem, u32 uHilite) {
  (void)hwnd;
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  auto* item = menu_find(hMenu, uIDHiliteItem, uHilite);
  if (!item) return 0;
  if (uHilite & 0x0080u) item->flags |= 0x0080u; else item->flags &= ~0x0080u;
  return 1;
}
int TRT_STDCALL trt_EndMenu(void) { return 1; }
int TRT_STDCALL trt_MenuItemFromPoint(void* hwnd, void* hMenu, u64 pt) { (void)hwnd; (void)hMenu; (void)pt; return -1; }
int TRT_STDCALL trt_SetMenuItemBitmaps(void* hMenu, u32 uPosition, u32 uFlags, void* h1, void* h2) {
  (void)h1; (void)h2;
  std::lock_guard<std::recursive_mutex> lock(menu_mu);
  return menu_find(hMenu, uPosition, uFlags) ? 1 : 0;
}
int TRT_STDCALL trt_ChangeMenuA(void* hMenu, u32 cmd, const char* txt, u32 ins, u32 fl) {
  if (fl & 0x0100u) return trt_AppendMenuA(hMenu, fl & ~0x0100u, ins, txt);
  if (fl & 0x0200u) return trt_DeleteMenu(hMenu, cmd, fl & ~0x0200u);
  if (fl & 0x0080u) return trt_ModifyMenuA(hMenu, cmd, fl & ~0x0080u, ins, txt);
  return trt_InsertMenuA(hMenu, cmd, fl, ins, txt);
}
int TRT_STDCALL trt_ChangeMenuW(void* hMenu, u32 cmd, const u16* txt, u32 ins, u32 fl) {
  if (fl & 0x0100u) return trt_AppendMenuW(hMenu, fl & ~0x0100u, ins, txt);
  if (fl & 0x0200u) return trt_DeleteMenu(hMenu, cmd, fl & ~0x0200u);
  if (fl & 0x0080u) return trt_ModifyMenuW(hMenu, cmd, fl & ~0x0080u, ins, txt);
  return trt_InsertMenuW(hMenu, cmd, fl, ins, txt);
}
// LoadAccelerators (telemetry run384, severedchains 12 bad + OrgView in the
// Doukutsu pattern: sole missing_api USER32 LoadAcceleratorsA os-fallback).
// RT_ACCELERATOR entries are 8 bytes: BYTE fVirt, BYTE pad, WORD key,
// WORD cmd, WORD pad; the last entry has fVirt's high bit (0x80) set.
// Build the same accel_table CreateAcceleratorTable returns so
// TranslateAccelerator/CopyAcceleratorTable/DestroyAcceleratorTable work
// on the loaded table. A missing resource stays nullptr/1814.
void* TRT_STDCALL trt_LoadAcceleratorsW(void* hInst, const u16* name) {
  if (!name) { trt_SetLastError(87); return nullptr; }
  void* hsrc = trt_FindResourceW(hInst, name, (const u16*)(uintptr_t)9);
  if (!hsrc) { trt_SetLastError(1814); return nullptr; }
  const u32 bytes = trt_SizeofResource(hInst, hsrc);
  void* hglob = trt_LoadResource(hInst, hsrc);
  const u8* data = (const u8*)trt_LockResource(hglob);
  if (!data || bytes < 8) { trt_SetLastError(1813); return nullptr; }
  auto* table = new accel_table();
  table->magic = 0x31434341u;  // 'ACC1'
  const u32 avail = bytes / 8;
  for (u32 i = 0; i < avail && table->entries.size() < 4096; ++i) {
    const u8* e = data + i * 8;
    accel_entry entry;
    entry.fvirt = (u8)(e[0] & 0x7F);
    memcpy(&entry.key, e + 2, 2);
    memcpy(&entry.cmd, e + 4, 2);
    table->entries.push_back(entry);
    if (e[0] & 0x80) break;  // last-entry marker
  }
  if (table->entries.empty()) {
    delete table;
    trt_SetLastError(1813);
    return nullptr;
  }
  return table;
}
void* TRT_STDCALL trt_LoadAcceleratorsA(void* hInst, const char* name) {
  if (((uintptr_t)name >> 16) == 0)
    return trt_LoadAcceleratorsW(hInst, (const u16*)name);
  u16 w[256];
  u32 i = 0;
  while (name[i] && i < 255) { w[i] = (u8)name[i]; ++i; }
  w[i] = 0;
  return trt_LoadAcceleratorsW(hInst, w);
}
int TRT_STDCALL trt_TranslateAccelerator(void* hwnd, void* hAcc, void* lpMsg) { return trt_TranslateAcceleratorA(hwnd, hAcc, lpMsg); }
u64 TRT_STDCALL trt_SetCoalescableTimer(void* hwnd, u64 id, u32 ms, void* cb, u32 tol) { (void)tol; return trt_SetTimer(hwnd, id, ms, cb); }
u64 TRT_STDCALL trt_SetSystemTimer(void* hwnd, u64 id, u32 ms, void* cb) { return trt_SetTimer(hwnd, id, ms, cb); }
int TRT_STDCALL trt_KillSystemTimer(void* hwnd, u64 id) { return trt_KillTimer(hwnd, id); }
void* TRT_STDCALL trt_SetWindowsHookA(int t, void* fn) { return trt_SetWindowsHookExA(t, fn, nullptr, 0); }
void* TRT_STDCALL trt_SetWindowsHookW(int t, void* fn) { return trt_SetWindowsHookExW(t, fn, nullptr, 0); }
int TRT_STDCALL trt_UnhookWindowsHook(int nCode, void* fn) {
  std::lock_guard<std::mutex> lk(g_hook_mu);
  for (size_t i = g_hooks.size(); i-- > 0;) {
    if (g_hooks[i].type == nCode && g_hooks[i].proc == fn) {
      g_hooks.erase(g_hooks.begin() + (long)i);
      return 1;
    }
  }
  trt_SetLastError(87);
  return 0;
}


// ============================================================================
// R17 core slice: user32 window/message/input completeness.
// Missing-from-Wine-spec exports implemented over the real window
// records, message queue, prop store and input state above; surfaces
// with no host behind them (shell, help, workstation lock, input
// blocking) fail named instead of fake-succeeding.
// ============================================================================
namespace {
bool msg_is_dialog_key(u32 msg) {
  return msg == 0x0100 /*WM_KEYDOWN*/ || msg == 0x0101 /*WM_KEYUP*/ ||
         msg == 0x0102 /*WM_CHAR*/ || msg == 0x0104 /*WM_SYSKEYDOWN*/ ||
         msg == 0x0105 /*WM_SYSKEYUP*/ || msg == 0x0106 /*WM_SYSCHAR*/;
}
struct guest_msg_layout {
  u64 hwnd; u32 message; u32 pad; u64 wParam; i64 lParam; u32 time;
  i32 pt[2];
};
}  // namespace

int TRT_STDCALL trt_SendMessageCallbackW(void* hwnd, u32 msg, u64 wp, i64 lp,
                                         void* callback, u64 data) {
  if (!callback) { trt_SetLastError(87); return 0; }
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  // Every window lives on the guest thread, so delivery is the
  // same-thread case: wndproc runs now, then the callback with its
  // result, exactly as Windows orders them.
  const i64 result = trt_SendMessageW(hwnd, msg, wp, lp);
  using send_async_proc_t = void(TRT_GUEST_ABI*)(void*, u32, u64, i64);
  ((send_async_proc_t)callback)(hwnd, msg, data, result);
  return 1;
}
int TRT_STDCALL trt_SendMessageCallbackA(void* hwnd, u32 msg, u64 wp, i64 lp,
                                         void* callback, u64 data) {
  return trt_SendMessageCallbackW(hwnd, msg, wp, lp, callback, data);
}
int TRT_STDCALL trt_CallMsgFilterW(const void* lpMsg, int nCode) {
  if (!lpMsg) { trt_SetLastError(87); return 0; }
  return call_msg_filter_hooks(lpMsg, nCode) ? 1 : 0;
}
int TRT_STDCALL trt_CallMsgFilterA(const void* lpMsg, int nCode) {
  return trt_CallMsgFilterW(lpMsg, nCode);
}
namespace {
i64 broadcast_system_message(u32 flags, u32* recipients, u32 msg, u64 wp,
                             i64 lp) {
  // BSM_APPLICATIONS=0x8 is the only recipient class that exists in a
  // single guest process; desktop/all-components bits are accepted
  // and mean the same top-level set here.
  if (recipients && (*recipients & ~0x1Fu)) {
    trt_SetLastError(87);
    return -1;
  }
  const bool post = (flags & 0x0010 /*BSF_POSTMESSAGE*/) != 0;
  i64 delivered = 0;
  for (const trt_window_info& w : win_snapshot()) {
    if (!win_is_top_level(w)) continue;
    void* hwnd = (void*)(uintptr_t)w.handle;
    if (post) {
      if (trt_PostMessageW(hwnd, msg, wp, lp)) ++delivered;
    } else {
      trt_SendMessageW(hwnd, msg, wp, lp);
      ++delivered;
      if (flags & 0x0002 /*BSF_IGNORECURRENTTASK*/) break;
    }
  }
  if (recipients) *recipients = 0x8 /*BSM_APPLICATIONS*/;
  return delivered;
}
}  // namespace
i64 TRT_STDCALL trt_BroadcastSystemMessageW(u32 flags, u32* recipients,
                                            u32 msg, u64 wp, i64 lp) {
  return broadcast_system_message(flags, recipients, msg, wp, lp);
}
i64 TRT_STDCALL trt_BroadcastSystemMessageA(u32 flags, u32* recipients,
                                            u32 msg, u64 wp, i64 lp) {
  return broadcast_system_message(flags, recipients, msg, wp, lp);
}
i64 TRT_STDCALL trt_BroadcastSystemMessageExW(u32 flags, u32* recipients,
                                              u32 msg, u64 wp, i64 lp,
                                              void* info) {
  (void)info;  // BSMINFO out-params are not modelled; delivery is real
  return broadcast_system_message(flags, recipients, msg, wp, lp);
}
i64 TRT_STDCALL trt_BroadcastSystemMessageExA(u32 flags, u32* recipients,
                                              u32 msg, u64 wp, i64 lp,
                                              void* info) {
  (void)info;
  return broadcast_system_message(flags, recipients, msg, wp, lp);
}
int TRT_STDCALL trt_ChangeWindowMessageFilterEx(void* hwnd, u32 msg,
                                                u32 action, void* filter) {
  // MSGFLT_ALLOW=1, MSGFLT_DISALLOW=2, MSGFLT_RESET=0. The store is
  // real and round-trips; there is no cross-process UIPI boundary on
  // console for it to gate, which the log says once.
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  if (action > 2) { trt_SetLastError(87); return 0; }
  if (filter) {
    struct changefilter { u32 cbSize; u32 extStatus; };
    changefilter* f = (changefilter*)filter;
    if (f->cbSize < sizeof(changefilter)) { trt_SetLastError(87); return 0; }
    f->extStatus = 0;  // MSGFLTINFO_NONE
  }
  std::lock_guard<std::mutex> lk(g_msg_filter_mu);
  if (action == 0) g_msg_filters[hv].erase(msg);
  else g_msg_filters[hv][msg] = action;
  return 1;
}
i16 TRT_STDCALL trt_VkKeyScanExW(u16 ch, void* hkl) {
  (void)hkl;  // one layout exists (en-US 0x04090409)
  return trt_VkKeyScanW(ch);
}
i16 TRT_STDCALL trt_VkKeyScanExA(char ch, void* hkl) {
  (void)hkl;
  return trt_VkKeyScanA(ch);
}
u32 TRT_STDCALL trt_GetKeyboardType(int nTypeFlag) {
  // The console keyboard model is a 101/102-key enhanced board.
  switch (nTypeFlag) {
    case 0: return 4;    // keyboard type: enhanced 101/102
    case 1: return 0;    // subtype
    case 2: return 12;   // function keys
    default: trt_SetLastError(87); return 0;
  }
}
u32 TRT_STDCALL trt_GetKBCodePage(void) { return 437; }  // OEM US
int TRT_STDCALL trt_GetLastInputInfo(void* plii) {
  struct lastinputinfo { u32 cbSize; u32 dwTime; };
  lastinputinfo* p = (lastinputinfo*)plii;
  if (!p || p->cbSize != sizeof(lastinputinfo)) {
    trt_SetLastError(87);
    return 0;
  }
  p->dwTime = trt_input_last_tick();
  return 1;
}
// ---- Char/OEM conversion (single-byte OEM 437 / ANSI 1252 model) ----
namespace {
// CP437 high half -> Unicode, for OemToChar; CharToOem inverts it and
// falls back to '?' for unrepresentable characters, as Windows does.
const u16 k_cp437_high[128] = {
  0x00C7,0x00FC,0x00E9,0x00E2,0x00E4,0x00E0,0x00E5,0x00E7,
  0x00EA,0x00EB,0x00E8,0x00EF,0x00EE,0x00EC,0x00C4,0x00C5,
  0x00C9,0x00E6,0x00C6,0x00F4,0x00F6,0x00F2,0x00FB,0x00F9,
  0x00FF,0x00D6,0x00DC,0x00A2,0x00A3,0x00A5,0x20A7,0x0192,
  0x00E1,0x00ED,0x00F3,0x00FA,0x00F1,0x00D1,0x00AA,0x00BA,
  0x00BF,0x2310,0x00AC,0x00BD,0x00BC,0x00A1,0x00AB,0x00BB,
  0x2591,0x2592,0x2593,0x2502,0x2524,0x2561,0x2562,0x2556,
  0x2555,0x2563,0x2551,0x2557,0x255D,0x255C,0x255B,0x2510,
  0x2514,0x2534,0x252C,0x251C,0x2500,0x253C,0x255E,0x255F,
  0x255A,0x2554,0x2569,0x2566,0x2560,0x2550,0x256C,0x2567,
  0x2568,0x2564,0x2565,0x2559,0x2558,0x2552,0x2553,0x256B,
  0x256A,0x2518,0x250C,0x2588,0x2584,0x258C,0x2590,0x2580,
  0x03B1,0x00DF,0x0393,0x03C0,0x03A3,0x03C3,0x00B5,0x03C4,
  0x03A6,0x0398,0x03A9,0x03B4,0x221E,0x03C6,0x03B5,0x2229,
  0x2261,0x00B1,0x2265,0x2264,0x2320,0x2321,0x00F7,0x2248,
  0x00B0,0x2219,0x00B7,0x221A,0x207F,0x00B2,0x25A0,0x00A0,
};
u16 oem_to_unicode(u8 c) { return c < 0x80 ? c : k_cp437_high[c - 0x80]; }
u8 unicode_to_oem(u16 c) {
  if (c < 0x80) return (u8)c;
  for (int i = 0; i < 128; ++i)
    if (k_cp437_high[i] == c) return (u8)(0x80 + i);
  return '?';
}
bool is_alpha_u16(u16 c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
         (c >= 0xC0 && c <= 0xFF && c != 0xD7 && c != 0xF7);
}
}  // namespace
int TRT_STDCALL trt_IsCharAlphaA(char ch) {
  return is_alpha_u16((u8)ch) ? 1 : 0;
}
int TRT_STDCALL trt_IsCharAlphaNumericA(char ch) {
  return (is_alpha_u16((u8)ch) || (ch >= '0' && ch <= '9')) ? 1 : 0;
}
int TRT_STDCALL trt_IsCharLowerA(char ch) {
  const u8 c = (u8)ch;
  return ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7)) ? 1 : 0;
}
int TRT_STDCALL trt_IsCharLowerW(u16 ch) {
  return ((ch >= 'a' && ch <= 'z') ||
          (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7)) ? 1 : 0;
}
int TRT_STDCALL trt_IsCharUpperA(char ch) {
  const u8 c = (u8)ch;
  return ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7)) ? 1 : 0;
}
int TRT_STDCALL trt_IsCharUpperW(u16 ch) {
  return ((ch >= 'A' && ch <= 'Z') ||
          (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7)) ? 1 : 0;
}
char* TRT_STDCALL trt_CharNextExA(u16 /*codepage*/, const char* lpsz,
                                  u32 /*flags*/) {
  if (!lpsz) return nullptr;
  return (char*)(lpsz + (*lpsz ? 1 : 0));
}
u16* TRT_STDCALL trt_CharNextExW(u16 /*codepage*/, const u16* lpsz,
                                 u32 /*flags*/) {
  if (!lpsz) return nullptr;
  return (u16*)(lpsz + (*lpsz ? 1 : 0));
}
char* TRT_STDCALL trt_CharPrevExA(u16 /*codepage*/, const char* start,
                                  const char* current, u32 /*flags*/) {
  if (!start || !current) return nullptr;
  return (char*)(current > start ? current - 1 : start);
}
u16* TRT_STDCALL trt_CharPrevExW(u16 /*codepage*/, const u16* start,
                                 const u16* current, u32 /*flags*/) {
  if (!start || !current) return nullptr;
  return (u16*)(current > start ? current - 1 : start);
}
int TRT_STDCALL trt_CharToOemBuffA(const char* src, char* dst, u32 len) {
  if (!src || !dst) { trt_SetLastError(87); return 0; }
  for (u32 i = 0; i < len; ++i) dst[i] = (char)unicode_to_oem((u8)src[i]);
  return 1;
}
int TRT_STDCALL trt_CharToOemBuffW(const u16* src, char* dst, u32 len) {
  if (!src || !dst) { trt_SetLastError(87); return 0; }
  for (u32 i = 0; i < len; ++i) dst[i] = (char)unicode_to_oem(src[i]);
  return 1;
}
int TRT_STDCALL trt_CharToOemA(const char* src, char* dst) {
  if (!src || !dst) { trt_SetLastError(87); return 0; }
  u32 len = 0;
  while (src[len]) ++len;
  trt_CharToOemBuffA(src, dst, len);
  dst[len] = 0;
  return 1;
}
int TRT_STDCALL trt_CharToOemW(const u16* src, char* dst) {
  if (!src || !dst) { trt_SetLastError(87); return 0; }
  u32 len = 0;
  while (src[len]) ++len;
  trt_CharToOemBuffW(src, dst, len);
  dst[len] = 0;
  return 1;
}
int TRT_STDCALL trt_OemToCharBuffA(const char* src, char* dst, u32 len) {
  if (!src || !dst) { trt_SetLastError(87); return 0; }
  for (u32 i = 0; i < len; ++i) {
    const u16 u = oem_to_unicode((u8)src[i]);
    dst[i] = u < 0x100 ? (char)u : '?';
  }
  return 1;
}
int TRT_STDCALL trt_OemToCharBuffW(const char* src, u16* dst, u32 len) {
  if (!src || !dst) { trt_SetLastError(87); return 0; }
  for (u32 i = 0; i < len; ++i) dst[i] = oem_to_unicode((u8)src[i]);
  return 1;
}
int TRT_STDCALL trt_OemToCharW(const char* src, u16* dst) {
  if (!src || !dst) { trt_SetLastError(87); return 0; }
  u32 len = 0;
  while (src[len]) ++len;
  trt_OemToCharBuffW(src, dst, len);
  dst[len] = 0;
  return 1;
}
// ---- Window properties enumeration over the real prop store ----
namespace {
struct prop_snapshot { char name[64]; void* data; };
static std::vector<prop_snapshot> props_for(u64 hwnd) {
  std::vector<prop_snapshot> out;
  for (int i = 0; i < 64; ++i) {
    if (g_props[i].used && g_props[i].hwnd == hwnd) {
      out.push_back({{0}, g_props[i].data});
      memcpy(out.back().name, g_props[i].name, 64);
    }
  }
  return out;
}
}  // namespace
int TRT_STDCALL trt_EnumPropsExW(void* hwnd, void* proc, i64 lParam) {
  if (!proc) { trt_SetLastError(87); return -1; }
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return -1; }
  using prop_enum_ex_t = int(TRT_GUEST_ABI*)(void*, const u16*, void*, i64);
  for (const prop_snapshot& p : props_for(hv)) {
    u16 wide[64];
    int i = 0;
    if (p.name[0] == '#') {
      // Atom prop: pass MAKEINTRESOURCE form, as Windows does.
      const u32 atom = (u32)strtoul(p.name + 1, nullptr, 10);
      const int rc = ((prop_enum_ex_t)proc)(
          hwnd, (const u16*)(uintptr_t)atom, p.data, lParam);
      if (!rc) return 0;
      continue;
    }
    for (; p.name[i] && i < 63; ++i) wide[i] = (u8)p.name[i];
    wide[i] = 0;
    if (!((prop_enum_ex_t)proc)(hwnd, wide, p.data, lParam)) return 0;
  }
  return 1;
}
int TRT_STDCALL trt_EnumPropsExA(void* hwnd, void* proc, i64 lParam) {
  if (!proc) { trt_SetLastError(87); return -1; }
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return -1; }
  using prop_enum_ex_a_t = int(TRT_GUEST_ABI*)(void*, const char*, void*, i64);
  for (const prop_snapshot& p : props_for(hv)) {
    if (p.name[0] == '#') {
      const u32 atom = (u32)strtoul(p.name + 1, nullptr, 10);
      if (!((prop_enum_ex_a_t)proc)(hwnd, (const char*)(uintptr_t)atom,
                                    p.data, lParam))
        return 0;
      continue;
    }
    if (!((prop_enum_ex_a_t)proc)(hwnd, p.name, p.data, lParam)) return 0;
  }
  return 1;
}
int TRT_STDCALL trt_EnumPropsW(void* hwnd, void* proc) {
  if (!proc) { trt_SetLastError(87); return -1; }
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return -1; }
  using prop_enum_t = int(TRT_GUEST_ABI*)(void*, const u16*, void*);
  for (const prop_snapshot& p : props_for(hv)) {
    u16 wide[64];
    int i = 0;
    if (p.name[0] == '#') {
      const u32 atom = (u32)strtoul(p.name + 1, nullptr, 10);
      if (!((prop_enum_t)proc)(hwnd, (const u16*)(uintptr_t)atom, p.data))
        return 0;
      continue;
    }
    for (; p.name[i] && i < 63; ++i) wide[i] = (u8)p.name[i];
    wide[i] = 0;
    if (!((prop_enum_t)proc)(hwnd, wide, p.data)) return 0;
  }
  return 1;
}
int TRT_STDCALL trt_EnumPropsA(void* hwnd, void* proc) {
  if (!proc) { trt_SetLastError(87); return -1; }
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return -1; }
  using prop_enum_a_t = int(TRT_GUEST_ABI*)(void*, const char*, void*);
  for (const prop_snapshot& p : props_for(hv)) {
    if (p.name[0] == '#') {
      const u32 atom = (u32)strtoul(p.name + 1, nullptr, 10);
      if (!((prop_enum_a_t)proc)(hwnd, (const char*)(uintptr_t)atom, p.data))
        return 0;
      continue;
    }
    if (!((prop_enum_a_t)proc)(hwnd, p.name, p.data)) return 0;
  }
  return 1;
}
// ---- Context help id / legacy words: real per-window stores ----
namespace {
std::mutex g_help_id_mu;
std::unordered_map<u64, u32> g_help_ids;
std::unordered_map<u64, u16> g_window_words;  // key hwnd<<32 | (u32)idx
std::unordered_map<u64, u16> g_class_words;
}  // namespace
u32 TRT_STDCALL trt_GetWindowContextHelpId(void* hwnd) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  std::lock_guard<std::mutex> lk(g_help_id_mu);
  const auto it = g_help_ids.find(hv);
  return it == g_help_ids.end() ? 0 : it->second;
}
int TRT_STDCALL trt_SetWindowContextHelpId(void* hwnd, u32 helpId) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  std::lock_guard<std::mutex> lk(g_help_id_mu);
  g_help_ids[hv] = helpId;
  return 1;
}
u16 TRT_STDCALL trt_GetWindowWord(void* hwnd, int idx) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  if (idx < 0) return (u16)trt_GetWindowLongW(hv, idx);
  std::lock_guard<std::mutex> lk(g_help_id_mu);
  const auto it = g_window_words.find((hv << 32) | (u32)idx);
  return it == g_window_words.end() ? 0 : it->second;
}
u16 TRT_STDCALL trt_SetWindowWord(void* hwnd, int idx, u16 value) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  if (idx < 0) {
    const i32 old = trt_GetWindowLongW(hv, idx);
    trt_SetWindowLongW(hv, idx, (old & ~0xFFFF) | value);
    return (u16)old;
  }
  std::lock_guard<std::mutex> lk(g_help_id_mu);
  u16& slot = g_window_words[(hv << 32) | (u32)idx];
  const u16 old = slot;
  slot = value;
  return old;
}
u16 TRT_STDCALL trt_GetClassWord(void* hwnd, int idx) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  std::lock_guard<std::mutex> lk(g_help_id_mu);
  const auto it = g_class_words.find((hv << 32) | (u32)idx);
  return it == g_class_words.end() ? 0 : it->second;
}
u16 TRT_STDCALL trt_SetClassWord(void* hwnd, int idx, u16 value) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  std::lock_guard<std::mutex> lk(g_help_id_mu);
  u16& slot = g_class_words[(hv << 32) | (u32)idx];
  const u16 old = slot;
  slot = value;
  return old;
}
// ---- Window show/arrange operations over real records ----
int TRT_STDCALL trt_CloseWindow(void* hwnd) {
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  return trt_ShowWindow(hwnd, 6 /*SW_MINIMIZE*/);
}
int TRT_STDCALL trt_OpenIcon(void* hwnd) {
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  return trt_ShowWindow(hwnd, 9 /*SW_RESTORE*/);
}
int TRT_STDCALL trt_ShowOwnedPopups(void* hwnd, int fShow) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  for (const trt_window_info& w : win_snapshot()) {
    if (w.parent != hv || win_is_top_level(w) == false) continue;
    if (!(win_style(w.handle) & k_ws_visible) && !fShow) continue;
    trt_ShowWindow((void*)(uintptr_t)w.handle,
                   fShow ? 8 /*SW_SHOWNA*/ : 0 /*SW_HIDE*/);
  }
  return 1;
}
int TRT_STDCALL trt_AnimateWindow(void* hwnd, u32 dwTime, u32 dwFlags) {
  (void)dwTime;
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  if (dwFlags & ~0x000EFFFFu) { trt_SetLastError(87); return 0; }
  // No compositor animation; the end state is applied for real and
  // the skipped animation is named, never claimed.
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: AnimateWindow -> end state applied, animation skipped");
  if (dwFlags & 0x00010000u /*AW_HIDE*/)
    return trt_ShowWindow(hwnd, 0 /*SW_HIDE*/), 1;
  trt_ShowWindow(hwnd, 5 /*SW_SHOW*/);
  return 1;
}
namespace {
static std::vector<trt_window_info> arrange_set(void* parent, const void* kids,
                                         u32 cKids) {
  std::vector<trt_window_info> out;
  if (kids && cKids) {
    const u64* handles = (const u64*)kids;
    for (u32 i = 0; i < cKids; ++i) {
      trt_window_info info;
      if (win_info(handles[i], &info)) out.push_back(info);
    }
    return out;
  }
  const u64 ph = (u64)(uintptr_t)parent;
  for (const trt_window_info& w : win_snapshot()) {
    if (ph && ph != k_desktop_hwnd) {
      if (w.parent == ph) out.push_back(w);
    } else if (win_is_top_level(w)) {
      out.push_back(w);
    }
  }
  return out;
}
}  // namespace
u16 TRT_STDCALL trt_CascadeWindows(void* hwndParent, u32 wHow,
                                   const void* lpRect, u32 cKids,
                                   const void* ahKids) {
  (void)wHow;
  const auto wins = arrange_set(hwndParent, ahKids, cKids);
  if (wins.empty()) return 0;
  rect_i32 area{0, 0, 1920, 1080};
  if (lpRect) area = *(const rect_i32*)lpRect;
  else if (hwndParent && (u64)(uintptr_t)hwndParent != k_desktop_hwnd) {
    trt_window_info pi;
    if (win_info((u64)(uintptr_t)hwndParent, &pi))
      area = {pi.x, pi.y, pi.x + pi.cx, pi.y + pi.cy};
  }
  const i32 step = 24;
  const i32 w = (area.r - area.l) * 3 / 4, h = (area.b - area.t) * 3 / 4;
  for (size_t i = 0; i < wins.size(); ++i) {
    if (win_style(wins[i].handle) & k_ws_minimize) continue;
    const i32 off = step * (i32)(i % 8);
    trt_SetWindowPos((void*)(uintptr_t)wins[i].handle, nullptr,
                     area.l + off, area.t + off, w, h,
                     0x0010 /*SWP_NOACTIVATE*/);
    trt_user32_window_raise(wins[i].handle);
  }
  return (u16)wins.size();
}
u16 TRT_STDCALL trt_TileWindows(void* hwndParent, u32 wHow,
                                const void* lpRect, u32 cKids,
                                const void* ahKids) {
  const auto wins = arrange_set(hwndParent, ahKids, cKids);
  if (wins.empty()) return 0;
  rect_i32 area{0, 0, 1920, 1080};
  if (lpRect) area = *(const rect_i32*)lpRect;
  else if (hwndParent && (u64)(uintptr_t)hwndParent != k_desktop_hwnd) {
    trt_window_info pi;
    if (win_info((u64)(uintptr_t)hwndParent, &pi))
      area = {pi.x, pi.y, pi.x + pi.cx, pi.y + pi.cy};
  }
  const bool vertical = (wHow & 0x0001 /*MDITILE_VERTICAL*/) != 0;
  const i32 n = (i32)wins.size();
  const i32 aw = area.r - area.l, ah = area.b - area.t;
  for (i32 i = 0; i < n; ++i) {
    if (win_style(wins[(size_t)i].handle) & k_ws_minimize) continue;
    if (vertical)
      trt_SetWindowPos((void*)(uintptr_t)wins[(size_t)i].handle, nullptr,
                       area.l + aw * i / n, area.t, aw / n, ah,
                       0x0010 /*SWP_NOACTIVATE*/);
    else
      trt_SetWindowPos((void*)(uintptr_t)wins[(size_t)i].handle, nullptr,
                       area.l, area.t + ah * i / n, aw, ah / n,
                       0x0010 /*SWP_NOACTIVATE*/);
  }
  return (u16)wins.size();
}
u32 TRT_STDCALL trt_ArrangeIconicWindows(void* hwnd) {
  // Minimized windows have no desktop icons to arrange here; the
  // documented return is the height of one icon row, 0 when there
  // are no icons. That is the truthful answer, named in the log.
  if (hwnd && !win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: ArrangeIconicWindows -> 0 (no desktop icons on console)");
  return 0;
}
// ---- Thread/window info queries ----
int TRT_STDCALL trt_IsHungAppWindow(void* hwnd) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  if (!win_valid(hv)) { win_invalid(); return 0; }
  // WndProcs run synchronously on the guest thread; a window that
  // exists is by construction not hung behind another thread.
  return 0;
}
namespace {
std::mutex g_gui_thread_mu;
std::vector<u32> g_gui_threads;
}  // namespace
int TRT_STDCALL trt_IsGUIThread(int bConvert) {
  const u32 tid = trt_GetCurrentThreadId();
  std::lock_guard<std::mutex> lk(g_gui_thread_mu);
  for (u32 t : g_gui_threads)
    if (t == tid) return 1;
  if (!bConvert) return 0;
  g_gui_threads.push_back(tid);
  return 1;
}
int TRT_STDCALL trt_GetGUIThreadInfo(u32 idThread, void* pgui) {
  // GUITHREADINFO: cbSize, flags, 6 HWNDs, rcCaret. PE64=72, PE32=48.
  if (!pgui) { trt_SetLastError(87); return 0; }
  const u32 cb = *(const u32*)pgui;
  if (cb != 72 && cb != 48) { trt_SetLastError(87); return 0; }
  (void)idThread;  // one guest GUI thread owns every window
  extern void* TRT_STDCALL trt_GetFocus(void);
  extern void* TRT_STDCALL trt_GetCapture(void);
  u8* b = (u8*)pgui;
  const size_t pw = cb == 72 ? 8 : 4;
  auto put_ptr = [&](int slot, void* v) {
    if (pw == 8) memcpy(b + 8 + slot * 8, &v, 8);
    else { u32 v32 = (u32)(uintptr_t)v; memcpy(b + 8 + slot * 4, &v32, 4); }
  };
  u32 flags = 0;
  rect_i32 rc_caret;
  void* caret_hwnd = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_caret_mu);
    caret_hwnd = g_caret_hwnd;
    rc_caret = {g_caret_x, g_caret_y, g_caret_x + g_caret_w,
                g_caret_y + g_caret_h};
    if (g_caret_visible) flags |= 0x00000001u;  // GUI_CARETBLINKING
  }
  memcpy(b + 4, &flags, 4);
  put_ptr(0, trt_GetActiveWindow());
  put_ptr(1, trt_GetFocus());
  put_ptr(2, trt_GetCapture());
  put_ptr(3, nullptr);  // hwndMenuOwner
  put_ptr(4, nullptr);  // hwndMoveSize
  put_ptr(5, caret_hwnd);
  memcpy(b + 8 + 6 * pw, &rc_caret, sizeof(rc_caret));
  return 1;
}
int TRT_STDCALL trt_GetComboBoxInfo(void* hwndCombo, void* pcbi) {
  (void)pcbi;
  // No combo-box control state exists (builtin class windows are
  // plain records); named failure instead of invented item rects.
  if (!win_valid((u64)(uintptr_t)hwndCombo)) { win_invalid(); return 0; }
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: GetComboBoxInfo -> ERROR_NOT_SUPPORTED (no combo control)");
  trt_SetLastError(50);
  return 0;
}
int TRT_STDCALL trt_GetListBoxInfo(void* hwnd) {
  if (!win_valid((u64)(uintptr_t)hwnd)) { win_invalid(); return 0; }
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: GetListBoxInfo -> ERROR_NOT_SUPPORTED (no listbox control)");
  trt_SetLastError(50);
  return 0;
}
int TRT_STDCALL trt_GetTitleBarInfo(void* hwnd, void* pti) {
  struct titlebarinfo {
    u32 cbSize; rect_i32 rcTitleBar; u32 rgstate[6];
  };
  titlebarinfo* p = (titlebarinfo*)pti;
  if (!p || p->cbSize != sizeof(titlebarinfo)) {
    trt_SetLastError(87);
    return 0;
  }
  trt_window_info info;
  if (!win_info((u64)(uintptr_t)hwnd, &info)) { win_invalid(); return 0; }
  const u32 style = win_style(info.handle);
  const bool has_caption = (style & 0x00C00000u /*WS_CAPTION*/) == 0x00C00000u;
  p->rcTitleBar = {info.x, info.y, info.x + info.cx,
                   info.y + (has_caption ? 32 : 0)};
  for (int i = 0; i < 6; ++i) p->rgstate[i] = 0;
  if (!has_caption) p->rgstate[0] = 0x00008000u;  // STATE_SYSTEM_INVISIBLE
  if (style & k_ws_disabled) p->rgstate[0] |= 0x00000001u;  // UNAVAILABLE
  return 1;
}
void* TRT_STDCALL trt_GetNextDlgGroupItem(void* hDlg, void* hCtl,
                                          int bPrevious) {
  dlg_state d;
  if (!dlg_copy((u64)(uintptr_t)hDlg, &d)) {
    if (!win_valid((u64)(uintptr_t)hDlg)) { win_invalid(); return nullptr; }
    return hDlg;
  }
  if (d.controls.empty()) return hDlg;
  size_t begin = 0, end = d.controls.size();
  const u64 ctl = (u64)(uintptr_t)hCtl;
  size_t self = d.controls.size();
  for (size_t i = 0; i < d.controls.size(); ++i)
    if (d.controls[i].hwnd == ctl) self = i;
  if (self < d.controls.size()) {
    for (size_t i = self + 1; i-- > 0;)
      if (d.controls[i].style & 0x00020000u) { begin = i; break; }
    for (size_t i = self + 1; i < d.controls.size(); ++i)
      if (d.controls[i].style & 0x00020000u) { end = i; break; }
  }
  auto usable = [&](const dlg_control& c) {
    return (c.style & 0x10000000u) && !(c.style & 0x08000000u);
  };
  const size_t span = end - begin;
  for (size_t step = 1; step <= span; ++step) {
    const size_t idx = self < d.controls.size()
        ? begin + (bPrevious ? (self - begin + span - step) % span
                             : (self - begin + step) % span)
        : (bPrevious ? end - step : begin + step - 1);
    if (usable(d.controls[idx]))
      return (void*)(uintptr_t)d.controls[idx].hwnd;
  }
  return hDlg;
}
void* TRT_STDCALL trt_GetNextDlgTabItem(void* hDlg, void* hCtl,
                                        int bPrevious) {
  dlg_state d;
  if (!dlg_copy((u64)(uintptr_t)hDlg, &d)) {
    if (!win_valid((u64)(uintptr_t)hDlg)) { win_invalid(); return nullptr; }
    return hDlg;
  }
  std::vector<dlg_control> stops;
  for (const dlg_control& c : d.controls)
    if ((c.style & 0x00010000u) && (c.style & 0x10000000u) &&
        !(c.style & 0x08000000u))
      stops.push_back(c);
  if (stops.empty()) return hDlg;
  const u64 ctl = (u64)(uintptr_t)hCtl;
  for (size_t i = 0; i < stops.size(); ++i)
    if (stops[i].hwnd == ctl) {
      const size_t idx = bPrevious
          ? (i + stops.size() - 1) % stops.size()
          : (i + 1) % stops.size();
      return (void*)(uintptr_t)stops[idx].hwnd;
    }
  return (void*)(uintptr_t)(bPrevious ? stops.back().hwnd
                                      : stops.front().hwnd);
}
u32 TRT_STDCALL trt_RealGetWindowClassW(void* hwnd, u16* buf, u32 max_cnt) {
  return (u32)trt_GetClassNameW(hwnd, buf, (int)max_cnt);
}
u32 TRT_STDCALL trt_RealGetWindowClassA(void* hwnd, char* buf, u32 max_cnt) {
  return (u32)trt_GetClassNameA(hwnd, buf, (int)max_cnt);
}
// ---- Honest named failures: no host behind these on console ----
int TRT_STDCALL trt_BlockInput(int fBlockIt) {
  (void)fBlockIt;
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: BlockInput -> ERROR_NOT_SUPPORTED (host input cannot be blocked)");
  trt_SetLastError(50);
  return 0;
}
int TRT_STDCALL trt_WinHelpW(void* hwnd, const u16* helpFile, u32 command,
                             u64 data) {
  (void)hwnd; (void)helpFile; (void)command; (void)data;
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: WinHelp -> ERROR_NOT_SUPPORTED (no help host)");
  trt_SetLastError(50);
  return 0;
}
int TRT_STDCALL trt_WinHelpA(void* hwnd, const char* helpFile, u32 command,
                             u64 data) {
  (void)hwnd; (void)helpFile; (void)command; (void)data;
  return trt_WinHelpW(nullptr, nullptr, 0, 0);
}
int TRT_STDCALL trt_LockWorkStation(void) {
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: LockWorkStation -> ERROR_NOT_SUPPORTED (no workstation session)");
  trt_SetLastError(50);
  return 0;
}
int TRT_STDCALL trt_RegisterShellHookWindow(void* hwnd) {
  (void)hwnd;
  static std::atomic<int> logged{0};
  if (logged.exchange(1) == 0)
    LOG("user32: RegisterShellHookWindow -> FALSE (no shell)");
  trt_SetLastError(50);
  return 0;
}
int TRT_STDCALL trt_DeregisterShellHookWindow(void* hwnd) {
  (void)hwnd;
  trt_SetLastError(50);
  return 0;
}
void* TRT_STDCALL trt_GetProgmanWindow(void) { return nullptr; }
void* TRT_STDCALL trt_GetTaskmanWindow(void) { return nullptr; }
int TRT_STDCALL trt_MessageBoxTimeoutW(void* parent, const u16* text,
                                       const u16* cap, u32 type,
                                       u16 lang, u32 timeout_ms) {
  (void)lang; (void)timeout_ms;
  // Same no-modal-UI model as MessageBoxW (logged, ID_OK); the
  // timeout never elapses because no box is shown to time out.
  extern int TRT_STDCALL trt_MessageBoxW(void*, const u16*, const u16*, u32);
  return trt_MessageBoxW(parent, text, cap, type);
}
int TRT_STDCALL trt_MessageBoxTimeoutA(void* parent, const char* text,
                                       const char* cap, u32 type,
                                       u16 lang, u32 timeout_ms) {
  (void)lang; (void)timeout_ms;
  extern int TRT_STDCALL trt_MessageBoxA(void*, const char*, const char*, u32);
  return trt_MessageBoxA(parent, text, cap, type);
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
  {"ToAsciiEx", (void*)&trt_ToAsciiEx},
  {"VkKeyScanW", (void*)&trt_VkKeyScanW},
  {"VkKeyScanA", (void*)&trt_VkKeyScanA},
  {"GetKeyNameTextW", (void*)&trt_GetKeyNameTextW},
  {"GetKeyNameTextA", (void*)&trt_GetKeyNameTextA},
  {"LoadKeyboardLayoutW", (void*)&trt_LoadKeyboardLayoutW},
  {"LoadKeyboardLayoutA", (void*)&trt_LoadKeyboardLayoutA},
  {"UnloadKeyboardLayout", (void*)&trt_UnloadKeyboardLayout},
  {"GetKeyboardLayoutNameW", (void*)&trt_GetKeyboardLayoutNameW},
  {"GetKeyboardLayoutNameA", (void*)&trt_GetKeyboardLayoutNameA},
  {"GetKeyboardLayoutList", (void*)&trt_GetKeyboardLayoutList},
  {"ActivateKeyboardLayout", (void*)&trt_ActivateKeyboardLayout},
  {"SetCursor", (void*)&trt_SetCursor},
  {"SetSystemCursor", (void*)&trt_SetSystemCursor},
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
  {"CreateIcon", (void*)&trt_CreateIcon},
  {"CreateCursor", (void*)&trt_CreateCursor},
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
  {"DrawFrameControl", (void*)&trt_DrawFrameControl},
  {"DrawStateW", (void*)&trt_DrawStateW},
  {"DrawStateA", (void*)&trt_DrawStateA},
  {"GrayStringW", (void*)&trt_GrayStringW},
  {"GrayStringA", (void*)&trt_GrayStringA},
  {"DuplicateIcon", (void*)&trt_DuplicateIcon},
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
  {"TabbedTextOutA", (void*)&trt_gdi_TabbedTextOutA},
  {"TabbedTextOutW", (void*)&trt_gdi_TabbedTextOutW},
  {"GetTabbedTextExtentA", (void*)&trt_gdi_GetTabbedTextExtentA},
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
  {"CheckRadioButton", (void*)&trt_CheckRadioButton},
  {"MapDialogRect", (void*)&trt_MapDialogRect},
  {"DefDlgProcA", (void*)&trt_DefDlgProcA},
  {"DefDlgProcW", (void*)&trt_DefDlgProcW},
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
  {"OpenInputDesktop", (void*)&trt_OpenInputDesktop},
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
  {"GetWindowModuleFileNameW", (void*)&trt_GetWindowModuleFileNameW},
  {"GetWindowModuleFileNameA", (void*)&trt_GetWindowModuleFileNameA},
  {"GetCurrentInputMessageSource", (void*)&trt_GetCurrentInputMessageSource},
  {"DisplayConfigSetDeviceInfo", (void*)&trt_DisplayConfigSetDeviceInfo},
  // Wine MSIX completion batch (Lane 4)
  {"SetDisplayConfig", (void*)&trt_SetDisplayConfig},
  {"GetClipboardOwner", (void*)&trt_GetClipboardOwner},
  {"GetOpenClipboardWindow", (void*)&trt_GetOpenClipboardWindow},
  {"GetClipboardViewer", (void*)&trt_GetClipboardViewer},
  {"GetPriorityClipboardFormat", (void*)&trt_GetPriorityClipboardFormat},
  {"GetUpdatedClipboardFormats", (void*)&trt_GetUpdatedClipboardFormats},
  {"SetDoubleClickTime", (void*)&trt_SetDoubleClickTime},
  {"GetLayeredWindowAttributes", (void*)&trt_GetLayeredWindowAttributes},
  {"GetDpiFromDpiAwarenessContext", (void*)&trt_GetDpiFromDpiAwarenessContext},
  {"GetDpiAwarenessContextForProcess", (void*)&trt_GetDpiAwarenessContextForProcess},
  {"GetSystemDpiForProcess", (void*)&trt_GetSystemDpiForProcess},
  {"GetThreadDpiHostingBehavior", (void*)&trt_GetThreadDpiHostingBehavior},
  {"SetThreadDpiHostingBehavior", (void*)&trt_SetThreadDpiHostingBehavior},
  {"GetWindowDpiHostingBehavior", (void*)&trt_GetWindowDpiHostingBehavior},
  {"GetProcessDpiAwarenessInternal", (void*)&trt_GetProcessDpiAwarenessInternal},
  {"SetProcessDpiAwarenessInternal", (void*)&trt_SetProcessDpiAwarenessInternal},
  {"GetDpiForMonitorInternal", (void*)&trt_GetDpiForMonitorInternal},
  {"IsChildWindowDpiMessageEnabled", (void*)&trt_IsChildWindowDpiMessageEnabled},
  {"LogicalToPhysicalPoint", (void*)&trt_LogicalToPhysicalPoint},
  {"PhysicalToLogicalPoint", (void*)&trt_PhysicalToLogicalPoint},
  {"GetPhysicalCursorPos", (void*)&trt_GetPhysicalCursorPos},
  {"SetPhysicalCursorPos", (void*)&trt_SetPhysicalCursorPos},
  {"WindowFromPhysicalPoint", (void*)&trt_WindowFromPhysicalPoint},
  {"IsWinEventHookInstalled", (void*)&trt_IsWinEventHookInstalled},
  {"GetAutoRotationState", (void*)&trt_GetAutoRotationState},
  {"GetDisplayAutoRotationPreferences", (void*)&trt_GetDisplayAutoRotationPreferences},
  {"SetDisplayAutoRotationPreferences", (void*)&trt_SetDisplayAutoRotationPreferences},
  {"GetScrollRange", (void*)&trt_GetScrollRange},
  {"EnableScrollBar", (void*)&trt_EnableScrollBar},
  {"ShowScrollBar", (void*)&trt_ShowScrollBar},
  {"GetScrollBarInfo", (void*)&trt_GetScrollBarInfo},
  {"IsMenu", (void*)&trt_IsMenu},
  {"InsertMenuA", (void*)&trt_InsertMenuA},
  {"CheckMenuRadioItem", (void*)&trt_CheckMenuRadioItem},
  {"GetMenuStringA", (void*)&trt_GetMenuStringA},
  {"GetMenuInfo", (void*)&trt_GetMenuInfo},
  {"GetMenuDefaultItem", (void*)&trt_GetMenuDefaultItem},
  {"SetMenuDefaultItem", (void*)&trt_SetMenuDefaultItem},
  {"GetMenuContextHelpId", (void*)&trt_GetMenuContextHelpId},
  {"SetMenuContextHelpId", (void*)&trt_SetMenuContextHelpId},
  {"GetMenuCheckMarkDimensions", (void*)&trt_GetMenuCheckMarkDimensions},
  {"GetMenuBarInfo", (void*)&trt_GetMenuBarInfo},
  {"HiliteMenuItem", (void*)&trt_HiliteMenuItem},
  {"EndMenu", (void*)&trt_EndMenu},
  {"MenuItemFromPoint", (void*)&trt_MenuItemFromPoint},
  {"SetMenuItemBitmaps", (void*)&trt_SetMenuItemBitmaps},
  {"ChangeMenuA", (void*)&trt_ChangeMenuA},
  {"ChangeMenuW", (void*)&trt_ChangeMenuW},
  {"LoadAcceleratorsA", (void*)&trt_LoadAcceleratorsA},
  {"LoadAcceleratorsW", (void*)&trt_LoadAcceleratorsW},
  {"TranslateAccelerator", (void*)&trt_TranslateAccelerator},
  {"SetCoalescableTimer", (void*)&trt_SetCoalescableTimer},
  {"SetSystemTimer", (void*)&trt_SetSystemTimer},
  {"KillSystemTimer", (void*)&trt_KillSystemTimer},
  {"SetWindowsHookA", (void*)&trt_SetWindowsHookA},
  {"SetWindowsHookW", (void*)&trt_SetWindowsHookW},
  {"UnhookWindowsHook", (void*)&trt_UnhookWindowsHook},
  // R17 core slice
  {"RealChildWindowFromPoint", (void*)&trt_RealChildWindowFromPoint},
  {"GetWindowRgnBox", (void*)&trt_GetWindowRgnBox},
  {"SetSysColors", (void*)&trt_SetSysColors},
  {"mouse_event", (void*)&trt_mouse_event},
  {"SendMessageCallbackA", (void*)&trt_SendMessageCallbackA},
  {"SendMessageCallbackW", (void*)&trt_SendMessageCallbackW},
  {"CallMsgFilterA", (void*)&trt_CallMsgFilterA},
  {"CallMsgFilterW", (void*)&trt_CallMsgFilterW},
  {"BroadcastSystemMessageA", (void*)&trt_BroadcastSystemMessageA},
  {"BroadcastSystemMessageW", (void*)&trt_BroadcastSystemMessageW},
  {"BroadcastSystemMessageExA", (void*)&trt_BroadcastSystemMessageExA},
  {"BroadcastSystemMessageExW", (void*)&trt_BroadcastSystemMessageExW},
  {"ChangeWindowMessageFilterEx", (void*)&trt_ChangeWindowMessageFilterEx},
  {"VkKeyScanExA", (void*)&trt_VkKeyScanExA},
  {"VkKeyScanExW", (void*)&trt_VkKeyScanExW},
  {"GetKeyboardType", (void*)&trt_GetKeyboardType},
  {"GetKBCodePage", (void*)&trt_GetKBCodePage},
  {"GetLastInputInfo", (void*)&trt_GetLastInputInfo},
  {"CharNextExA", (void*)&trt_CharNextExA},
  {"CharNextExW", (void*)&trt_CharNextExW},
  {"CharPrevExA", (void*)&trt_CharPrevExA},
  {"CharPrevExW", (void*)&trt_CharPrevExW},
  {"IsCharAlphaA", (void*)&trt_IsCharAlphaA},
  {"IsCharAlphaNumericA", (void*)&trt_IsCharAlphaNumericA},
  {"IsCharLowerA", (void*)&trt_IsCharLowerA},
  {"IsCharLowerW", (void*)&trt_IsCharLowerW},
  {"IsCharUpperA", (void*)&trt_IsCharUpperA},
  {"IsCharUpperW", (void*)&trt_IsCharUpperW},
  {"CharToOemA", (void*)&trt_CharToOemA},
  {"CharToOemW", (void*)&trt_CharToOemW},
  {"CharToOemBuffA", (void*)&trt_CharToOemBuffA},
  {"CharToOemBuffW", (void*)&trt_CharToOemBuffW},
  {"OemToCharW", (void*)&trt_OemToCharW},
  {"OemToCharBuffA", (void*)&trt_OemToCharBuffA},
  {"OemToCharBuffW", (void*)&trt_OemToCharBuffW},
  {"EnumPropsA", (void*)&trt_EnumPropsA},
  {"EnumPropsW", (void*)&trt_EnumPropsW},
  {"EnumPropsExA", (void*)&trt_EnumPropsExA},
  {"EnumPropsExW", (void*)&trt_EnumPropsExW},
  {"GetWindowContextHelpId", (void*)&trt_GetWindowContextHelpId},
  {"SetWindowContextHelpId", (void*)&trt_SetWindowContextHelpId},
  {"GetWindowWord", (void*)&trt_GetWindowWord},
  {"SetWindowWord", (void*)&trt_SetWindowWord},
  {"GetClassWord", (void*)&trt_GetClassWord},
  {"SetClassWord", (void*)&trt_SetClassWord},
  {"CloseWindow", (void*)&trt_CloseWindow},
  {"OpenIcon", (void*)&trt_OpenIcon},
  {"ShowOwnedPopups", (void*)&trt_ShowOwnedPopups},
  {"AnimateWindow", (void*)&trt_AnimateWindow},
  {"CascadeWindows", (void*)&trt_CascadeWindows},
  {"TileWindows", (void*)&trt_TileWindows},
  {"ArrangeIconicWindows", (void*)&trt_ArrangeIconicWindows},
  {"IsHungAppWindow", (void*)&trt_IsHungAppWindow},
  {"IsGUIThread", (void*)&trt_IsGUIThread},
  {"GetGUIThreadInfo", (void*)&trt_GetGUIThreadInfo},
  {"GetComboBoxInfo", (void*)&trt_GetComboBoxInfo},
  {"GetListBoxInfo", (void*)&trt_GetListBoxInfo},
  {"GetTitleBarInfo", (void*)&trt_GetTitleBarInfo},
  {"GetNextDlgGroupItem", (void*)&trt_GetNextDlgGroupItem},
  {"GetNextDlgTabItem", (void*)&trt_GetNextDlgTabItem},
  {"RealGetWindowClassA", (void*)&trt_RealGetWindowClassA},
  {"RealGetWindowClassW", (void*)&trt_RealGetWindowClassW},
  {"BlockInput", (void*)&trt_BlockInput},
  {"WinHelpA", (void*)&trt_WinHelpA},
  {"WinHelpW", (void*)&trt_WinHelpW},
  {"LockWorkStation", (void*)&trt_LockWorkStation},
  {"RegisterShellHookWindow", (void*)&trt_RegisterShellHookWindow},
  {"DeregisterShellHookWindow", (void*)&trt_DeregisterShellHookWindow},
  {"GetProgmanWindow", (void*)&trt_GetProgmanWindow},
  {"GetTaskmanWindow", (void*)&trt_GetTaskmanWindow},
  {"MessageBoxTimeoutA", (void*)&trt_MessageBoxTimeoutA},
  {"MessageBoxTimeoutW", (void*)&trt_MessageBoxTimeoutW},
};

void trt_u32_gap_register(void) {
  extern void trt_module_register(const char* name, trt_route route,
                                  const trt_named_fn* fns, int count);
  trt_module_register("user32.dll", TRT_ROUTE_BUILTIN, k_u32_gap_fns,
                      (int)(sizeof(k_u32_gap_fns) / sizeof(k_u32_gap_fns[0])));
}

}  // extern "C"
