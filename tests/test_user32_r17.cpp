// tests/test_user32_r17.cpp
// R17 core slice: user32 window/message/input truthfulness.
// Window hierarchy/state answers come from the real window records,
// SendInput/mouse_event/keybd_event really inject, missing Wine-spec
// exports are implemented or fail named -- never fake window success.
#include "../src/trt/trt.h"
#include "../src/trt/pe.h"

#include <stdio.h>
#include <string.h>
#include <stdint.h>

extern "C" {
int trt_bridge_register_kernel32(void);
int trt_bridge_register_user32(void);
int trt_bridge_register_gdi(void);
}

extern "C" {
void trt_core_set_backend(const trt_backend* be);
const trt_backend* trt_core_backend(void);
void* TRT_STDCALL trt_DialogBoxIndirectParamW(void*, const void*, void*, void*,
                                              i64);
}

extern "C" {
u16 TRT_STDCALL trt_RegisterClassExW(const void*);
void* TRT_STDCALL trt_CreateWindowExW(u32, const u16*, const u16*, u32,
                                      i32, i32, i32, i32, void*, void*, void*,
                                      const void*);
int TRT_STDCALL trt_DestroyWindow(void*);
int TRT_STDCALL trt_IsWindow(void*);
int TRT_STDCALL trt_ShowWindow(void*, int);
u32 TRT_STDCALL trt_GetLastError(void);
void TRT_STDCALL trt_SetLastError(u32);
int TRT_STDCALL trt_PeekMessageW(void*, void*, u32, u32, u32);
i64 TRT_STDCALL trt_SendMessageW(void*, u32, u64, i64);
void* TRT_STDCALL trt_GetParent(void*);
void* TRT_STDCALL trt_SetParent(void*, void*);
void* TRT_STDCALL trt_GetAncestor(void*, u32);
int TRT_STDCALL trt_IsChild(void*, void*);
int TRT_STDCALL trt_EnumWindows(void*, i64);
int TRT_STDCALL trt_EnumChildWindows(void*, void*, i64);
int TRT_STDCALL trt_EnumThreadWindows(u32, void*, i64);
u32 TRT_STDCALL trt_GetWindowThreadProcessId(void*, u32*);
void* TRT_STDCALL trt_GetWindow(void*, u32);
void* TRT_STDCALL trt_GetTopWindow(void*);
int TRT_STDCALL trt_BringWindowToTop(void*);
void* TRT_STDCALL trt_SetActiveWindow(void*);
void* TRT_STDCALL trt_GetActiveWindow(void);
void* TRT_STDCALL trt_GetDesktopWindow(void);
void* TRT_STDCALL trt_GetShellWindow(void);
int TRT_STDCALL trt_IsIconic(void*);
int TRT_STDCALL trt_IsZoomed(void*);
int TRT_STDCALL trt_IsWindowEnabled(void*);
int TRT_STDCALL trt_EnableWindow(void*, int);
void* TRT_STDCALL trt_WindowFromPoint(u64);
void* TRT_STDCALL trt_ChildWindowFromPoint(void*, u64);
void* TRT_STDCALL trt_ChildWindowFromPointEx(void*, u64, u32);
void* TRT_STDCALL trt_RealChildWindowFromPoint(void*, u64);
int TRT_STDCALL trt_GetWindowPlacement(void*, void*);
int TRT_STDCALL trt_SetWindowPlacement(void*, const void*);
int TRT_STDCALL trt_ClientToScreen(void*, void*);
int TRT_STDCALL trt_ScreenToClient(void*, void*);
int TRT_STDCALL trt_MapWindowPoints(void*, void*, void*, u32);
int TRT_STDCALL trt_UpdateLayeredWindow(void*, void*, void*, void*, void*,
                                        void*, u32, void*, u32);
int TRT_STDCALL trt_SetWindowRgn(void*, void*, int);
int TRT_STDCALL trt_GetWindowRgn(void*, void*);
int TRT_STDCALL trt_GetWindowRgnBox(void*, void*);
void* TRT_STDCALL trt_CreateRectRgn(i32, i32, i32, i32);
int TRT_STDCALL trt_GetClassNameW(void*, u16*, int);
u32 TRT_STDCALL trt_SendInput(u32, void*, int);
void TRT_STDCALL trt_keybd_event(u8, u8, u32, u64);
void TRT_STDCALL trt_mouse_event(u32, u32, u32, u32, u64);
i16 TRT_STDCALL trt_GetAsyncKeyState(int);
int TRT_STDCALL trt_GetCursorPos(void*);
int TRT_STDCALL trt_SetCursorPos(int, int);
int TRT_STDCALL trt_GetLastInputInfo(void*);
int TRT_STDCALL trt_IsDialogMessageW(void*, void*);
int TRT_STDCALL trt_SendMessageCallbackW(void*, u32, u64, i64, void*, u64);
int TRT_STDCALL trt_CallMsgFilterW(const void*, int);
void* TRT_STDCALL trt_SetWindowsHookExW(int, void*, void*, u32);
int TRT_STDCALL trt_UnhookWindowsHookEx(void*);
i64 TRT_STDCALL trt_CallNextHookEx(void*, int, u64, i64);
int TRT_STDCALL trt_PostMessageW(void*, u32, u64, i64);
i64 TRT_STDCALL trt_DispatchMessageW(const void*);
i64 TRT_STDCALL trt_BroadcastSystemMessageW(u32, u32*, u32, u64, i64);
int TRT_STDCALL trt_ChangeWindowMessageFilterEx(void*, u32, u32, void*);
i16 TRT_STDCALL trt_VkKeyScanExW(u16, void*);
u32 TRT_STDCALL trt_GetKeyboardType(int);
u32 TRT_STDCALL trt_GetKBCodePage(void);
int TRT_STDCALL trt_IsCharAlphaA(char);
int TRT_STDCALL trt_IsCharLowerW(u16);
int TRT_STDCALL trt_IsCharUpperA(char);
int TRT_STDCALL trt_CharToOemA(const char*, char*);
int TRT_STDCALL trt_OemToCharW(const char*, u16*);
char* TRT_STDCALL trt_CharNextExA(u16, const char*, u32);
int TRT_STDCALL trt_SetPropA(u64, const char*, void*);
int TRT_STDCALL trt_EnumPropsExA(void*, void*, i64);
u32 TRT_STDCALL trt_GetWindowContextHelpId(void*);
int TRT_STDCALL trt_SetWindowContextHelpId(void*, u32);
u16 TRT_STDCALL trt_GetWindowWord(void*, int);
u16 TRT_STDCALL trt_SetWindowWord(void*, int, u16);
int TRT_STDCALL trt_CloseWindow(void*);
int TRT_STDCALL trt_OpenIcon(void*);
int TRT_STDCALL trt_AnimateWindow(void*, u32, u32);
u16 TRT_STDCALL trt_CascadeWindows(void*, u32, const void*, u32, const void*);
u16 TRT_STDCALL trt_TileWindows(void*, u32, const void*, u32, const void*);
int TRT_STDCALL trt_IsHungAppWindow(void*);
int TRT_STDCALL trt_IsGUIThread(int);
int TRT_STDCALL trt_GetGUIThreadInfo(u32, void*);
int TRT_STDCALL trt_GetComboBoxInfo(void*, void*);
int TRT_STDCALL trt_GetTitleBarInfo(void*, void*);
u32 TRT_STDCALL trt_GetSysColor(int);
int TRT_STDCALL trt_SetSysColors(int, const int*, const u32*);
int TRT_STDCALL trt_BlockInput(int);
int TRT_STDCALL trt_LockWorkStation(void);
void* TRT_STDCALL trt_GetProgmanWindow(void);
i64 TRT_STDCALL trt_GetMessageExtraInfo(void);
i64 TRT_STDCALL trt_SetMessageExtraInfo(i64);
int TRT_STDCALL trt_RegisterHotKey(void*, int, u32, u32);
int TRT_STDCALL trt_UnregisterHotKey(void*, int);
}

namespace {
int failures = 0;
int checks = 0;
#define CHECK(cond, msg)                                             \
  do {                                                               \
    ++checks;                                                        \
    if (cond) printf("  PASS %s\n", msg);                            \
    else { printf("  FAIL %s\n", msg); ++failures; }                 \
  } while (0)

struct guest_msg {
  u64 hwnd; u32 message; u32 _pad; u64 wParam; i64 lParam; u32 time;
  i32 pt[2];
};

int g_destroy_count = 0;
int g_custom_count = 0;
i64 TRT_STDCALL test_proc(u64 window, u32 message, u64 wp, i64 lp) {
  (void)window; (void)wp; (void)lp;
  if (message == 0x0081) return 1;          // WM_NCCREATE
  if (message == 0x0002) ++g_destroy_count; // WM_DESTROY
  if (message == 0x8001) { ++g_custom_count; return 42; }
  return 0;
}

// Log capture for the fail-visible checks (caption/atom in the log).
char g_cap[256][512];
int g_cap_n = 0;
void cap_log(const char* line) {
  if (g_cap_n < 256) snprintf(g_cap[g_cap_n++], sizeof(g_cap[0]), "%s", line);
}
bool cap_has(const char* needle) {
  for (int i = 0; i < g_cap_n; ++i)
    if (strstr(g_cap[i], needle)) return true;
  return false;
}

// Message-order recorder for a registered window class.
int g_seq[128];
int g_seq_n = 0;
i64 TRT_STDCALL seq_proc(u64 window, u32 message, u64 wp, i64 lp) {
  (void)window; (void)wp; (void)lp;
  if (g_seq_n < 128) g_seq[g_seq_n++] = (int)message;
  if (message == 0x0081) return 1;  // WM_NCCREATE
  return 0;
}

const u16* W(const char16_t* s) { return (const u16*)s; }

void* make_window(const char16_t* cls, u32 style, i32 x, i32 y, i32 w, i32 h,
                  void* parent) {
  return trt_CreateWindowExW(0, W(cls), W(u"r17"), style, x, y, w, h, parent,
                             nullptr, nullptr, nullptr);
}

int g_enum_count = 0;
void* g_enum_seen[16];
int TRT_GUEST_ABI enum_proc(void* hwnd, i64 lParam) {
  (void)lParam;
  if (g_enum_count < 16) g_enum_seen[g_enum_count] = hwnd;
  ++g_enum_count;
  return 1;
}
bool enum_saw(void* hwnd) {
  for (int i = 0; i < g_enum_count && i < 16; ++i)
    if (g_enum_seen[i] == hwnd) return true;
  return false;
}

i64 g_callback_result = -1;
u64 g_callback_data = 0;
void TRT_GUEST_ABI send_callback(void* hwnd, u32 msg, u64 data, i64 result) {
  (void)hwnd; (void)msg;
  g_callback_data = data;
  g_callback_result = result;
}

int g_hook_calls = 0;
i64 TRT_GUEST_ABI msg_filter_hook(int code, u64 wp, i64 lp) {
  (void)code; (void)wp; (void)lp;
  ++g_hook_calls;
  return 1;  // consume
}

// Hooks depth: WH_KEYBOARD/WH_MOUSE/WH_GETMESSAGE at retrieval,
// WH_CALLWNDPROC before sent delivery.
int g_kbd_calls = 0;
int g_kbd_code = -1;
u64 g_kbd_wp = 0;
i64 g_kbd_lp = 0;
int g_kbd_suppress = 0;
i64 TRT_GUEST_ABI kbd_hook(int code, u64 wp, i64 lp) {
  ++g_kbd_calls;
  g_kbd_code = code;
  g_kbd_wp = wp;
  g_kbd_lp = lp;
  return g_kbd_suppress;
}
int g_chain_order[8];
int g_chain_n = 0;
i64 TRT_GUEST_ABI kbd_hook_older(int code, u64 wp, i64 lp) {
  (void)code; (void)wp; (void)lp;
  if (g_chain_n < 8) g_chain_order[g_chain_n++] = 1;
  return 0;
}
i64 TRT_GUEST_ABI kbd_hook_newer(int code, u64 wp, i64 lp) {
  if (g_chain_n < 8) g_chain_order[g_chain_n++] = 2;
  return trt_CallNextHookEx(nullptr, code, wp, lp);
}
int g_getmsg_calls = 0;
u64 g_getmsg_wp = 99;
i64 TRT_GUEST_ABI getmsg_hook(int code, u64 wp, i64 lp) {
  (void)code;
  ++g_getmsg_calls;
  g_getmsg_wp = wp;
  guest_msg* m = (guest_msg*)(uintptr_t)lp;
  if (m && m->message == 0x8003) m->wParam = 0xBEEF;  // modify in place
  return 0;
}
int g_mouse_calls = 0;
u64 g_mouse_wp = 0;
u64 g_mouse_hwnd = 0;
u32 g_mouse_hit = 0;
i64 TRT_GUEST_ABI mouse_hook(int code, u64 wp, i64 lp) {
  (void)code;
  ++g_mouse_calls;
  g_mouse_wp = wp;
  struct mouse_hook_struct { i32 pt[2]; u64 hwnd; u32 hit; u32 pad; u64 extra; };
  const mouse_hook_struct* s = (const mouse_hook_struct*)(uintptr_t)lp;
  if (s) { g_mouse_hwnd = s->hwnd; g_mouse_hit = s->hit; }
  return 0;
}
int g_cwp_calls = 0;
u32 g_cwp_msg = 0;
u64 g_cwp_hwnd = 0;
u64 g_cwp_wp = 0;
int g_cwp_custom_before = -1;
i64 TRT_GUEST_ABI cwp_hook(int code, u64 wp, i64 lp) {
  (void)code; (void)wp;
  ++g_cwp_calls;
  struct cwp_struct { i64 lParam; u64 wParam; u32 message; u32 pad; u64 hwnd; };
  const cwp_struct* c = (const cwp_struct*)(uintptr_t)lp;
  if (c) { g_cwp_msg = c->message; g_cwp_hwnd = c->hwnd; g_cwp_wp = c->wParam; }
  g_cwp_custom_before = g_custom_count;
  return 0;
}

int g_prop_count = 0;
int TRT_GUEST_ABI prop_proc(void* hwnd, const char* name, void* data,
                            i64 lParam) {
  (void)hwnd; (void)lParam;
  if (name && (uintptr_t)name > 0xFFFF && strcmp(name, "r17prop") == 0 &&
      data == (void*)(uintptr_t)0x1234)
    ++g_prop_count;
  return 1;
}

void drain() {
  guest_msg m{};
  for (int i = 0; i < 256; ++i)
    if (!trt_PeekMessageW(&m, nullptr, 0, 0, 1)) break;
}
}  // namespace

int main() {
  setvbuf(stdout, NULL, _IONBF, 0);
  printf("tiramisu user32 R17 core slice test\n");
  trt_bridge_boot(nullptr);
  trt_bridge_register_kernel32();
  trt_bridge_register_user32();
  trt_bridge_register_gdi();
  {
    const trt_backend* old_be = trt_core_backend();
    trt_backend cap_be = old_be ? *old_be : trt_backend{};
    cap_be.log = &cap_log;
    trt_core_set_backend(&cap_be);
  }

  struct wcxw {
    u32 cbSize; u32 style; void* proc; i32 cls_x; i32 win_x;
    void* inst; void* icon; void* cursor; void* brush;
    const u16* menu; const u16* name; void* icon_sm;
  };
  wcxw wc{};
  wc.cbSize = sizeof(wc);
  wc.proc = (void*)&test_proc;
  wc.name = W(u"R17Class");
  CHECK(trt_RegisterClassExW(&wc) != 0, "RegisterClassExW R17Class");

  constexpr u32 kOverlapped = 0x00CF0000u;
  constexpr u32 kVisible = 0x10000000u;
  constexpr u32 kChild = 0x40000000u;
  void* parent = make_window(u"R17Class", kOverlapped | kVisible,
                             100, 50, 400, 300, nullptr);
  void* child = make_window(u"R17Class", kChild | kVisible,
                            110, 60, 100, 80, parent);
  void* other = make_window(u"R17Class", kOverlapped | kVisible,
                            600, 50, 200, 200, nullptr);
  CHECK(parent && child && other, "windows created");
  drain();

  // IsWindow / hierarchy truth
  CHECK(trt_IsWindow(parent) == 1, "IsWindow real window");
  CHECK(trt_IsWindow((void*)(uintptr_t)0xDEADBEEF) == 0,
        "IsWindow rejects invented handle");
  CHECK(trt_IsWindow(nullptr) == 0, "IsWindow NULL");
  CHECK(trt_IsWindow(trt_GetDesktopWindow()) == 1, "IsWindow desktop");
  CHECK(trt_GetShellWindow() == nullptr, "GetShellWindow NULL (no shell)");
  CHECK(trt_GetProgmanWindow() == nullptr, "GetProgmanWindow NULL");
  CHECK(trt_GetParent(child) == parent, "GetParent child");
  CHECK(trt_GetParent(parent) == nullptr, "GetParent top-level NULL");
  CHECK(trt_IsChild(parent, child) == 1, "IsChild true");
  CHECK(trt_IsChild(other, child) == 0, "IsChild false");
  CHECK(trt_GetAncestor(child, 1) == parent, "GetAncestor GA_PARENT");
  CHECK(trt_GetAncestor(child, 2) == parent, "GetAncestor GA_ROOT");
  CHECK(trt_GetAncestor(parent, 2) == parent, "GetAncestor root is self");
  u16 cls[64] = {};
  CHECK(trt_GetClassNameW(parent, cls, 64) == 8 && cls[0] == 'R',
        "GetClassNameW real class name");
  CHECK(trt_GetClassNameW((void*)(uintptr_t)0x1234, cls, 64) == 0,
        "GetClassNameW invalid handle fails");

  // Enumeration
  g_enum_count = 0;
  CHECK(trt_EnumWindows((void*)&enum_proc, 0) == 1 &&
            enum_saw(parent) && enum_saw(other) && !enum_saw(child),
        "EnumWindows top-level only");
  g_enum_count = 0;
  CHECK(trt_EnumChildWindows(parent, (void*)&enum_proc, 0) == 1 &&
            enum_saw(child) && !enum_saw(other),
        "EnumChildWindows descendants");
  u32 pid = 0;
  const u32 tid = trt_GetWindowThreadProcessId(parent, &pid);
  CHECK(tid != 0 && pid != 0, "GetWindowThreadProcessId real ids");
  g_enum_count = 0;
  CHECK(trt_EnumThreadWindows(tid, (void*)&enum_proc, 0) == 1 &&
            enum_saw(parent),
        "EnumThreadWindows by creator thread");
  g_enum_count = 0;
  trt_EnumThreadWindows(tid + 9999, (void*)&enum_proc, 0);
  CHECK(g_enum_count == 0, "EnumThreadWindows unknown thread empty");

  // Z order / active
  CHECK(trt_BringWindowToTop(parent) == 1, "BringWindowToTop");
  CHECK(trt_GetTopWindow(nullptr) == parent, "GetTopWindow after raise");
  CHECK(trt_GetWindow(parent, 3 /*GW_HWNDPREV*/) == other,
        "GetWindow GW_HWNDPREV sibling");
  CHECK(trt_GetWindow(parent, 5 /*GW_CHILD*/) == child,
        "GetWindow GW_CHILD");
  void* prev_active = trt_SetActiveWindow(other);
  CHECK(prev_active != nullptr && trt_GetActiveWindow() == other,
        "SetActiveWindow returns previous, sets active");
  CHECK(trt_SetActiveWindow((void*)(uintptr_t)0x9999) == nullptr,
        "SetActiveWindow invalid fails");

  // Hit testing (child rect 110,60 100x80 inside parent 100,50 400x300)
  auto pack_pt = [](i32 x, i32 y) {
    return (u64)((u32)(u16)x | ((u32)(u16)y << 16));
  };
  CHECK(trt_ChildWindowFromPoint(parent, pack_pt(120, 70)) == child,
        "ChildWindowFromPoint hits child");
  CHECK(trt_ChildWindowFromPoint(parent, pack_pt(450, 300)) == parent,
        "ChildWindowFromPoint inside parent returns parent");
  CHECK(trt_ChildWindowFromPoint(parent, pack_pt(900, 900)) == nullptr,
        "ChildWindowFromPoint outside returns NULL");
  CHECK(trt_RealChildWindowFromPoint(parent, pack_pt(120, 70)) == child,
        "RealChildWindowFromPoint hits child");
  CHECK(trt_WindowFromPoint(pack_pt(650, 100)) == other,
        "WindowFromPoint hits top-level");
  CHECK(trt_WindowFromPoint(pack_pt(5000, 5000)) == nullptr,
        "WindowFromPoint off-screen NULL");

  // Geometry conversion
  i32 pt[2] = {10, 10};
  CHECK(trt_ClientToScreen(parent, pt) == 1 && pt[0] == 110 && pt[1] == 60,
        "ClientToScreen adds window origin");
  CHECK(trt_ScreenToClient(parent, pt) == 1 && pt[0] == 10 && pt[1] == 10,
        "ScreenToClient subtracts origin");
  i32 pts[2] = {0, 0};
  trt_MapWindowPoints(parent, other, pts, 1);
  CHECK(pts[0] == 100 - 600 && pts[1] == 0, "MapWindowPoints offset");

  // Placement / show state
  struct placement {
    u32 length; u32 flags; u32 showCmd; i32 ptMin[2]; i32 ptMax[2];
    i32 rcNormal[4];
  };
  placement pl{};
  pl.length = sizeof(pl);
  CHECK(trt_GetWindowPlacement(parent, &pl) == 1 && pl.showCmd == 1 &&
            pl.rcNormal[0] == 100 && pl.rcNormal[2] == 500,
        "GetWindowPlacement real rect/showCmd");
  CHECK(trt_CloseWindow(parent) != -1 && trt_IsIconic(parent) == 1,
        "CloseWindow minimizes, IsIconic true");
  pl.length = sizeof(pl);
  trt_GetWindowPlacement(parent, &pl);
  CHECK(pl.showCmd == 2, "placement showCmd minimized");
  CHECK(trt_OpenIcon(parent) != -1 && trt_IsIconic(parent) == 0,
        "OpenIcon restores");
  trt_ShowWindow(parent, 3 /*SW_MAXIMIZE*/);
  CHECK(trt_IsZoomed(parent) == 1, "IsZoomed after SW_MAXIMIZE");
  trt_ShowWindow(parent, 9 /*SW_RESTORE*/);
  CHECK(trt_IsZoomed(parent) == 0, "IsZoomed cleared on restore");
  CHECK(trt_IsWindowEnabled(parent) == 1, "IsWindowEnabled default");
  CHECK(trt_EnableWindow(parent, 0) == 0 &&
            trt_IsWindowEnabled(parent) == 0,
        "EnableWindow disables for real");
  CHECK(trt_EnableWindow(parent, 1) == 1 &&
            trt_IsWindowEnabled(parent) == 1,
        "EnableWindow returns previously-disabled");
  drain();

  // SetParent reparent + cycle refusal
  CHECK(trt_SetParent(child, other) == parent &&
            trt_GetParent(child) == other,
        "SetParent reparents, returns previous");
  trt_SetLastError(0);
  CHECK(trt_SetParent(other, child) == nullptr,
        "SetParent cycle refused");
  trt_SetParent(child, parent);

  // Window region
  void* rgn = trt_CreateRectRgn(0, 0, 50, 40);
  CHECK(rgn != nullptr, "CreateRectRgn");
  CHECK(trt_SetWindowRgn(parent, rgn, 0) == 1, "SetWindowRgn stores");
  i32 box[4] = {};
  CHECK(trt_GetWindowRgnBox(parent, box) == 2 && box[2] == 50 && box[3] == 40,
        "GetWindowRgnBox real region box");
  void* rgn_copy = trt_CreateRectRgn(0, 0, 1, 1);
  CHECK(trt_GetWindowRgn(parent, rgn_copy) == 2,
        "GetWindowRgn copies region");
  CHECK(trt_SetWindowRgn(parent, nullptr, 0) == 1, "SetWindowRgn clear");
  CHECK(trt_UpdateLayeredWindow(parent, nullptr, nullptr, nullptr, nullptr,
                                nullptr, 0, nullptr, 0) == 0 &&
            trt_GetLastError() == 50,
        "UpdateLayeredWindow named ERROR_NOT_SUPPORTED");

  // Message completeness
  guest_msg dm{};
  dm.hwnd = (u64)(uintptr_t)parent;
  dm.message = 0x0100;
  CHECK(trt_IsDialogMessageW(parent, &dm) == 0,
        "IsDialogMessage FALSE for a non-dialog window");
  g_custom_count = 0;
  CHECK(trt_SendMessageCallbackW(parent, 0x8001, 0, 0,
                                 (void*)&send_callback, 777) == 1 &&
            g_custom_count == 1 && g_callback_result == 42 &&
            g_callback_data == 777,
        "SendMessageCallback delivers + callbacks with result");
  void* hook = trt_SetWindowsHookExW(-1 /*WH_MSGFILTER*/,
                                      (void*)&msg_filter_hook, nullptr, 0);
  CHECK(hook != nullptr, "SetWindowsHookEx WH_MSGFILTER stored");
  g_hook_calls = 0;
  CHECK(trt_CallMsgFilterW(&dm, 0) == 1 && g_hook_calls == 1,
        "CallMsgFilter invokes hook");
  CHECK(trt_UnhookWindowsHookEx(hook) == 1, "UnhookWindowsHookEx");
  CHECK(trt_SetWindowsHookExW(13 /*WH_KEYBOARD_LL*/,
                              (void*)&msg_filter_hook, nullptr, 0) == nullptr &&
            trt_GetLastError() == 50,
        "WH_KEYBOARD_LL honest ERROR_NOT_SUPPORTED");
  // Hooks depth: named honest for global / low-level / other types /
  // unknown threads; real in-process dispatch for the four types.
  drain();
  CHECK(trt_SetWindowsHookExW(14 /*WH_MOUSE_LL*/, (void*)&mouse_hook,
                              nullptr, tid) == nullptr &&
            trt_GetLastError() == 50,
        "WH_MOUSE_LL honest ERROR_NOT_SUPPORTED");
  CHECK(trt_SetWindowsHookExW(5 /*WH_CBT*/, (void*)&kbd_hook, nullptr,
                              tid) == nullptr && trt_GetLastError() == 50,
        "WH_CBT honest ERROR_NOT_SUPPORTED");
  CHECK(trt_SetWindowsHookExW(2 /*WH_KEYBOARD*/, (void*)&kbd_hook, nullptr,
                              0) == nullptr && trt_GetLastError() == 50,
        "global WH_KEYBOARD honest ERROR_NOT_SUPPORTED");
  CHECK(trt_SetWindowsHookExW(2 /*WH_KEYBOARD*/, (void*)&kbd_hook, nullptr,
                              tid + 9999) == nullptr &&
            trt_GetLastError() == 1444,
        "WH_KEYBOARD unknown thread ERROR_INVALID_THREAD_ID");
  CHECK(trt_SetWindowsHookExW(2 /*WH_KEYBOARD*/, nullptr, nullptr,
                              tid) == nullptr && trt_GetLastError() == 87,
        "WH_KEYBOARD null proc fails");
  {
    guest_msg hm{};
    // WH_KEYBOARD fires at retrieval with vkey + keystroke lParam.
    void* kbd = trt_SetWindowsHookExW(2, (void*)&kbd_hook, nullptr, tid);
    CHECK(kbd != nullptr, "WH_KEYBOARD thread hook installed");
    g_kbd_calls = 0; g_kbd_suppress = 0;
    trt_PostMessageW(parent, 0x0100 /*WM_KEYDOWN*/, 0x41, 0x1E0001);
    CHECK(trt_PeekMessageW(&hm, nullptr, 0, 0, 1) == 1 &&
              hm.message == 0x0100 && g_kbd_calls == 1 &&
              g_kbd_code == 0 && g_kbd_wp == 0x41 && g_kbd_lp == 0x1E0001,
          "WH_KEYBOARD fires at retrieval HC_ACTION vkey/lParam");
    // Suppression: nonzero return drops the removed key message.
    g_kbd_suppress = 1;
    trt_PostMessageW(parent, 0x0100, 0x42, 0);
    trt_PostMessageW(parent, 0x8003, 7, 0);
    CHECK(trt_PeekMessageW(&hm, nullptr, 0, 0, 1) == 1 &&
              hm.message == 0x8003,
          "WH_KEYBOARD nonzero suppresses key message");
    g_kbd_suppress = 0;
    // Chain: newest first, CallNextHookEx reaches the older hook.
    void* older = trt_SetWindowsHookExW(2, (void*)&kbd_hook_older, nullptr, tid);
    void* newer = trt_SetWindowsHookExW(2, (void*)&kbd_hook_newer, nullptr, tid);
    CHECK(older && newer && older != newer && newer != kbd,
          "hook handles distinct");
    g_chain_n = 0;
    trt_PostMessageW(parent, 0x0101 /*WM_KEYUP*/, 0x41, 0);
    trt_PeekMessageW(&hm, nullptr, 0, 0, 1);
    CHECK(g_chain_n == 2 && g_chain_order[0] == 2 && g_chain_order[1] == 1,
          "hook chain newest first via CallNextHookEx");
    CHECK(trt_UnhookWindowsHookEx(newer) == 1 &&
              trt_UnhookWindowsHookEx(newer) == 0,
          "UnhookWindowsHookEx real, double-unhook fails");
    CHECK(trt_UnhookWindowsHookEx((void*)(uintptr_t)0xDEAD) == 0,
          "UnhookWindowsHookEx bogus handle fails");
    trt_UnhookWindowsHookEx(older);
    // Unhooked hook no longer fires.
    CHECK(trt_UnhookWindowsHookEx(kbd) == 1, "unhook keyboard hook");
    g_kbd_calls = 0;
    trt_PostMessageW(parent, 0x0100, 0x43, 0);
    trt_PeekMessageW(&hm, nullptr, 0, 0, 1);
    CHECK(g_kbd_calls == 0, "unhooked WH_KEYBOARD stops firing");
    // WH_GETMESSAGE: PM_REMOVE wParam, may modify the MSG.
    void* gm = trt_SetWindowsHookExW(3 /*WH_GETMESSAGE*/,
                                     (void*)&getmsg_hook, nullptr, tid);
    CHECK(gm != nullptr, "WH_GETMESSAGE thread hook installed");
    g_getmsg_calls = 0;
    trt_PostMessageW(parent, 0x8003, 7, 0);
    CHECK(trt_PeekMessageW(&hm, nullptr, 0, 0, 1) == 1 &&
              hm.message == 0x8003 && hm.wParam == 0xBEEF &&
              g_getmsg_calls == 1 && g_getmsg_wp == 1,
          "WH_GETMESSAGE fires PM_REMOVE and modifies MSG");
    trt_UnhookWindowsHookEx(gm);
    // WH_MOUSE: MOUSEHOOKSTRUCT with target hwnd + HTCLIENT.
    void* mh = trt_SetWindowsHookExW(7 /*WH_MOUSE*/, (void*)&mouse_hook,
                                     nullptr, tid);
    CHECK(mh != nullptr, "WH_MOUSE thread hook installed");
    g_mouse_calls = 0;
    trt_PostMessageW(parent, 0x0201 /*WM_LBUTTONDOWN*/, 1,
                     (i64)((20u << 16) | 10u));
    CHECK(trt_PeekMessageW(&hm, nullptr, 0, 0, 1) == 1 &&
              hm.message == 0x0201 && g_mouse_calls == 1 &&
              g_mouse_wp == 0x0201 &&
              g_mouse_hwnd == (u64)(uintptr_t)parent && g_mouse_hit == 1,
          "WH_MOUSE fires with MOUSEHOOKSTRUCT");
    trt_UnhookWindowsHookEx(mh);
    // WH_CALLWNDPROC: before sent delivery, not for dispatched posts.
    void* cw = trt_SetWindowsHookExW(4 /*WH_CALLWNDPROC*/,
                                     (void*)&cwp_hook, nullptr, tid);
    CHECK(cw != nullptr, "WH_CALLWNDPROC thread hook installed");
    g_cwp_calls = 0;
    const int custom_before = g_custom_count;
    CHECK(trt_SendMessageW(parent, 0x8001, 0x1234, 0) == 42 &&
              g_cwp_calls == 1 && g_cwp_msg == 0x8001 &&
              g_cwp_hwnd == (u64)(uintptr_t)parent && g_cwp_wp == 0x1234 &&
              g_cwp_custom_before == custom_before &&
              g_custom_count == custom_before + 1,
          "WH_CALLWNDPROC fires before sent wndproc with CWPSTRUCT");
    guest_msg dm2{};
    dm2.hwnd = (u64)(uintptr_t)parent;
    dm2.message = 0x8001;
    trt_DispatchMessageW(&dm2);
    CHECK(g_cwp_calls == 1,
          "WH_CALLWNDPROC does not fire for dispatched posted message");
    trt_UnhookWindowsHookEx(cw);
    drain();
  }
  g_custom_count = 0;
  u32 recipients = 0x8;
  const i64 delivered =
      trt_BroadcastSystemMessageW(0x0010 /*BSF_POSTMESSAGE*/, &recipients,
                                  0x8001, 0, 0);
  printf("  broadcast delivered=%lld\n", (long long)delivered);
  CHECK(delivered >= 2, "BroadcastSystemMessage posts to top-levels");
  {
    guest_msg bm{};
    for (int i = 0; i < 256 && trt_PeekMessageW(&bm, nullptr, 0, 0, 1); ++i)
      trt_SendMessageW((void*)(uintptr_t)bm.hwnd, bm.message, bm.wParam,
                       bm.lParam);
  }
  CHECK(g_custom_count >= 2, "broadcast messages dispatched");
  CHECK(trt_ChangeWindowMessageFilterEx(parent, 0x8001, 1, nullptr) == 1 &&
            trt_ChangeWindowMessageFilterEx(parent, 0x8001, 9, nullptr) == 0,
        "ChangeWindowMessageFilterEx validates action");

  // Input injection really lands
  struct input_rec {
    u32 type; u32 pad; u16 vk; u16 scan; u32 flags; u32 time; u64 extra;
  };
  input_rec key_down{};
  key_down.type = 1;
  key_down.vk = 0x41;  // 'A'
  CHECK(trt_SendInput(1, &key_down, 40) == 1, "SendInput key down inserted");
  CHECK((trt_GetAsyncKeyState(0x41) & (i16)0x8000) != 0,
        "SendInput key state visible");
  guest_msg m{};
  bool saw_keydown = false;
  for (int i = 0; i < 256 && trt_PeekMessageW(&m, nullptr, 0, 0, 1); ++i)
    if (m.message == 0x0100 && m.wParam == 0x41) saw_keydown = true;
  CHECK(saw_keydown, "SendInput posts WM_KEYDOWN");
  input_rec key_up = key_down;
  key_up.flags = 0x0002;  // KEYEVENTF_KEYUP
  trt_SendInput(1, &key_up, 40);
  CHECK((trt_GetAsyncKeyState(0x41) & (i16)0x8000) == 0,
        "SendInput key up clears state");
  drain();
  trt_keybd_event(0x42, 0, 0, 0);
  CHECK((trt_GetAsyncKeyState(0x42) & (i16)0x8000) != 0,
        "keybd_event injects");
  trt_keybd_event(0x42, 0, 0x0002, 0);
  drain();
  trt_SetCursorPos(200, 200);
  drain();
  trt_mouse_event(0x0001 /*MOVE*/, 30, 10, 0, 0);
  i32 cursor[2] = {};
  trt_GetCursorPos(cursor);
  CHECK(cursor[0] == 230 && cursor[1] == 210, "mouse_event moves cursor");
  trt_mouse_event(0x0002 /*LEFTDOWN*/, 0, 0, 0, 0);
  CHECK((trt_GetAsyncKeyState(0x01) & (i16)0x8000) != 0,
        "mouse_event button down");
  trt_mouse_event(0x0004 /*LEFTUP*/, 0, 0, 0, 0);
  drain();
  struct last_input { u32 cbSize; u32 dwTime; };
  last_input li{sizeof(li), 0};
  CHECK(trt_GetLastInputInfo(&li) == 1 && li.dwTime != 0,
        "GetLastInputInfo real tick");
  input_rec bad{};
  bad.type = 2;  // INPUT_HARDWARE
  CHECK(trt_SendInput(1, &bad, 40) == 0 && trt_GetLastError() == 50,
        "SendInput HARDWARE named failure");
  CHECK(trt_SendInput(1, &key_down, 17) == 0,
        "SendInput bad cbSize rejected");
  drain();

  // Keyboard/char helpers
  CHECK(trt_VkKeyScanExW('a', nullptr) == 0x41, "VkKeyScanExW maps a");
  CHECK(trt_GetKeyboardType(0) == 4 && trt_GetKeyboardType(2) == 12,
        "GetKeyboardType enhanced board");
  CHECK(trt_GetKBCodePage() == 437, "GetKBCodePage OEM US");
  CHECK(trt_IsCharAlphaA('x') == 1 && trt_IsCharAlphaA('5') == 0,
        "IsCharAlphaA");
  CHECK(trt_IsCharLowerW('q') == 1 && trt_IsCharUpperA('Q') == 1,
        "IsCharLower/Upper");
  char oem[8] = {};
  CHECK(trt_CharToOemA("Az", oem) == 1 && oem[0] == 'A' && oem[1] == 'z',
        "CharToOemA ASCII identity");
  u16 wide[8] = {};
  const char oem_src[2] = {(char)0x82, 0};  // CP437 e-acute
  CHECK(trt_OemToCharW(oem_src, wide) == 1 && wide[0] == 0xE9,
        "OemToCharW CP437 conversion");
  const char* next = trt_CharNextExA(0, "ab", 0);
  CHECK(next && next[0] == 'b', "CharNextExA advances");

  // Props / help id / words
  CHECK(trt_SetPropA((u64)(uintptr_t)parent, "r17prop",
                     (void*)(uintptr_t)0x1234) == 1,
        "SetPropA");
  g_prop_count = 0;
  CHECK(trt_EnumPropsExA(parent, (void*)&prop_proc, 0) == 1 &&
            g_prop_count == 1,
        "EnumPropsExA enumerates real props");
  CHECK(trt_SetWindowContextHelpId(parent, 4242) == 1 &&
            trt_GetWindowContextHelpId(parent) == 4242,
        "context help id round-trips");
  CHECK(trt_SetWindowWord(parent, 0, 0xBEEF) == 0 &&
            trt_GetWindowWord(parent, 0) == 0xBEEF,
        "window word round-trips");

  // Arrange / info / syscolors / honest fails
  u16 cascaded = trt_CascadeWindows(nullptr, 0, nullptr, 0, nullptr);
  CHECK(cascaded >= 2, "CascadeWindows arranges top-levels");
  u16 tiled = trt_TileWindows(nullptr, 0, nullptr, 0, nullptr);
  CHECK(tiled >= 2, "TileWindows arranges top-levels");
  CHECK(trt_AnimateWindow(parent, 100, 0x00080000 /*AW_ACTIVATE*/) == 1,
        "AnimateWindow applies end state");
  CHECK(trt_IsHungAppWindow(parent) == 0, "IsHungAppWindow false");
  CHECK(trt_IsGUIThread(1) == 1 && trt_IsGUIThread(0) == 1,
        "IsGUIThread convert + query");
  u8 gui[72] = {};
  *(u32*)gui = 72;
  CHECK(trt_GetGUIThreadInfo(0, gui) == 1, "GetGUIThreadInfo fills");
  CHECK(trt_GetComboBoxInfo(parent, gui) == 0 &&
            trt_GetLastError() == 50,
        "GetComboBoxInfo named failure");
  u8 tbi[44] = {};
  *(u32*)tbi = 44;
  CHECK(trt_GetTitleBarInfo(parent, tbi) == 1, "GetTitleBarInfo fills");
  const u32 before = trt_GetSysColor(5 /*COLOR_WINDOW*/);
  const int elem = 5;
  const u32 value = 0x00112233u;
  CHECK(trt_SetSysColors(1, &elem, &value) == 1 &&
            trt_GetSysColor(5) == value && before != value,
        "SetSysColors/GetSysColor round-trip");
  drain();
  CHECK(trt_BlockInput(1) == 0 && trt_GetLastError() == 50,
        "BlockInput named failure");
  CHECK(trt_LockWorkStation() == 0, "LockWorkStation named failure");
  trt_SetMessageExtraInfo(0x55);
  CHECK(trt_GetMessageExtraInfo() == 0x55, "message extra info store");
  CHECK(trt_RegisterHotKey(parent, 1, 0, 0x41) == 1 &&
            trt_RegisterHotKey(parent, 1, 0, 0x41) == 0 &&
            trt_UnregisterHotKey(parent, 1) == 1,
        "hotkey registry duplicate/unregister");

  // DestroyWindow synchronous + children + invalid after
  g_destroy_count = 0;
  CHECK(trt_DestroyWindow(parent) == 1, "DestroyWindow parent");
  CHECK(g_destroy_count == 2, "WM_DESTROY sent to parent and child");
  CHECK(trt_IsWindow(parent) == 0 && trt_IsWindow(child) == 0,
        "destroyed windows invalid immediately");
  CHECK(trt_DestroyWindow(parent) == 0 &&
            trt_GetLastError() == 1400,
        "double DestroyWindow fails named");
  CHECK(trt_ShowWindow(parent, 5) == 0, "ShowWindow destroyed fails");
  trt_DestroyWindow(other);
  drain();

  // ---- Fail-visible window burst + dialogs (no message silently dropped) ----
  {
    g_seq_n = 0;
    struct wcxw seq_wc{};
    seq_wc.cbSize = sizeof(seq_wc);
    seq_wc.proc = (void*)&seq_proc;
    seq_wc.name = W(u"R17SeqClass");
    CHECK(trt_RegisterClassExW(&seq_wc) != 0, "RegisterClassExW R17SeqClass");
    void* seq = trt_CreateWindowExW(
        0, W(u"R17SeqClass"), W(u"seq"), 0x00CF0000u | 0x10000000u,
        10, 20, 320, 240, nullptr, nullptr, nullptr, nullptr);
    CHECK(seq != nullptr, "CreateWindowExW registered class");
    if (seq) {
      for (int i = 0; i < 64; ++i) {
        guest_msg m{};
        if (!trt_PeekMessageW(&m, nullptr, 0, 0, 1)) break;
        trt_DispatchMessageW(&m);
      }
      int create_i = -1, size_i = -1;
      bool saw_dpi = false, saw_lang = false, saw_activate = false,
           saw_setfocus = false;
      for (int i = 0; i < g_seq_n; ++i) {
        if (g_seq[i] == 0x0001 && create_i < 0) create_i = i;
        if (g_seq[i] == 0x0005 && size_i < 0) size_i = i;
        if (g_seq[i] == 0x02E0) saw_dpi = true;
        if (g_seq[i] == 0x0051) saw_lang = true;
        if (g_seq[i] == 0x0006) saw_activate = true;
        if (g_seq[i] == 0x0007) saw_setfocus = true;
      }
      CHECK(create_i >= 0 && size_i > create_i,
            "WM_CREATE arrives before WM_SIZE");
      CHECK(saw_activate, "WM_ACTIVATE delivered to created window");
      CHECK(saw_setfocus, "WM_SETFOCUS delivered to created window");
      trt_DestroyWindow(seq);
    }

    // GetOpenFileName: user-cancel with named caption and atom (#id).
    typedef int(TRT_GUEST_ABI * fn_bool1)(void*);
    auto open_fn = (fn_bool1)trt_resolve_module(
        nullptr, "comdlg32.dll", "GetOpenFileNameW", 0);
    alignas(8) u8 ofn[160] = {};
    *(u32*)ofn = 152;  // sizeof(OPENFILENAMEW) on x64
    *(void**)(ofn + 24) = (void*)(uintptr_t)42;  // MAKEINTRESOURCE(42)
    *(const u16**)(ofn + 88) = W(u"Fatal Launcher: no renderer");
    CHECK(open_fn && open_fn(ofn) == 0,
          "GetOpenFileNameW returns FALSE (user-cancel)");
    CHECK(cap_has("GetOpenFileNameW -> user-cancel"),
          "cancel line names GetOpenFileNameW");
    CHECK(cap_has("title='Fatal Launcher: no renderer'"),
          "cancel line carries the caller's caption");
    CHECK(cap_has("filter='#42'"), "MAKEINTRESOURCE filter logged as #42");

    // DialogBoxIndirectParamW: template caption logged before the missing
    // class fails creation with -1 (never a hang, never a fake IDOK).
    u8 tmpl[256] = {};
    size_t off = 0;
    auto put16 = [&](u16 v) {
      tmpl[off++] = (u8)(v & 0xFF);
      tmpl[off++] = (u8)(v >> 8);
    };
    auto put32 = [&](u32 v) { put16((u16)(v & 0xFFFF)); put16((u16)(v >> 16)); };
    auto putstr = [&](const char* s) {
      if (!s) { put16(0); return; }
      for (; *s; ++s) put16((u16)(unsigned char)*s);
      put16(0);
    };
    put32(0x80000000u);  // WS_POPUP
    put32(0);            // exstyle
    put16(0);            // cdit
    put16(0); put16(0); put16(200); put16(100);
    putstr(nullptr);     // menu
    putstr("R17MissingDialogClass");
    putstr("Fatal Launcher: no renderer");
    const void* dlg = trt_DialogBoxIndirectParamW(nullptr, tmpl, nullptr,
                                                  nullptr, 0);
    CHECK((i64)(intptr_t)dlg == -1,
          "DialogBoxIndirectParamW missing class -> -1 (non-blocking)");
    CHECK(cap_has("DialogBoxIndirectParamW [Fatal Launcher: no renderer]"),
          "dialog failure logs the template caption");
    CHECK(cap_has("dialog class 'R17MissingDialogClass' not registered"),
          "dialog failure names the missing class");
    CHECK(cap_has("CreateWindowExW cls='R17MissingDialogClass' -> NULL "
                  "ERROR_CLASS_DOES_NOT_EXIST"),
          "CreateWindowExW names the class that could not be created");

    // MessageBoxExW is a named entry point too (caption + text in the log).
    typedef int(TRT_GUEST_ABI * fn_msgbox_ex)(void*, const u16*, const u16*,
                                              u32, u16);
    auto mbx = (fn_msgbox_ex)trt_resolve_module(
        nullptr, "user32.dll", "MessageBoxExW", 0);
    CHECK(mbx && mbx(nullptr, W(u"Missing data.unity3d"),
                     W(u"Fatal Launcher"), 0x10u, 0) == 1,
          "MessageBoxExW returns ID_OK (no hang)");
    CHECK(cap_has("MessageBoxExW [Fatal Launcher] Missing data.unity3d"),
          "MessageBoxExW logs caption and text");
  }

  printf("  %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
