// tiramisu/src/trt/bridge_comctl.cpp
// COMCTL32 bridge. See bridge_comctl.h.
//
// Fail-visible rule: InitCommonControlsEx accepts ONLY known ICC_* class
// bits and names any unknown bits in the log while still returning TRUE
// (Windows accepts the reserved bits too; the named log is our work list).
// OrTMM's import is ordinal-only (#380), which resolves to the same
// function through the "#380" registration.
#include "bridge_comctl.h"
#include "bridge_user32.h"
#include "thunk.h"

#include <stdlib.h>
#include "trt.h"

#include <stdio.h>
#include <string.h>

// unique name, file scope, OUTSIDE extern "C" (the log collision rule)
namespace comctllog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) comctllog::line(s_)

namespace {

// ICC_* class bits (wincc.h): the classes a game can ask for
constexpr u32 ICC_LISTVIEW_CLASSES = 0x00000001;
constexpr u32 ICC_TREEVIEW_CLASSES = 0x00000002;
constexpr u32 ICC_BAR_CLASSES = 0x00000004;
constexpr u32 ICC_TAB_CLASSES = 0x00000008;
constexpr u32 ICC_UPDOWN_CLASS = 0x00000010;
constexpr u32 ICC_PROGRESS_CLASS = 0x00000020;
constexpr u32 ICC_HOTCLASS = 0x00000040;
constexpr u32 ICC_DATE_CLASSES = 0x00000100;
constexpr u32 ICC_USEREX_CLASSES = 0x00000200;
constexpr u32 ICC_COOL_CLASSES = 0x00000400;
constexpr u32 ICC_INTERNET_CLASSES = 0x00000800;
constexpr u32 ICC_PAGESCROLLER_CLASS = 0x00001000;
constexpr u32 ICC_NATIVEFNTCTL_CLASS = 0x00002000;
constexpr u32 ICC_STANDARD_CLASSES = 0x00004000;
constexpr u32 ICC_LINK_CLASS = 0x00008000;

// INITCOMMONCONTROLSEX layout (x64): dwSize u32, dwGlobalICC u32
struct iccx {
  u32 dwSize;
  u32 dwICC;
};

void log_flags(u32 dwICC) {
  char line[320];
  line[0] = 0;
  struct bit { u32 v; const char* n; };
  const bit bits[] = {
      {ICC_LISTVIEW_CLASSES, "Listview"},   {ICC_TREEVIEW_CLASSES, "Treeview"},
      {ICC_BAR_CLASSES, "Bar"},             {ICC_TAB_CLASSES, "Tab"},
      {ICC_UPDOWN_CLASS, "UpDown"},         {ICC_PROGRESS_CLASS, "Progress"},
      {ICC_HOTCLASS, "Hot"},                {ICC_DATE_CLASSES, "Date"},
      {ICC_USEREX_CLASSES, "UserEx"},       {ICC_COOL_CLASSES, "Cool"},
      {ICC_INTERNET_CLASSES, "Internet"},   {ICC_PAGESCROLLER_CLASS, "PageScroller"},
      {ICC_NATIVEFNTCTL_CLASS, "NativeFont"}, {ICC_STANDARD_CLASSES, "Standard"},
      {ICC_LINK_CLASS, "Link"},
  };
  u32 known = 0;
  bool first = true;
  for (const bit& b : bits) {
    if (dwICC & b.v) {
      known |= b.v;
      char one[48];
      snprintf(one, sizeof(one), "%s%s", first ? "" : "+", b.n);
      strncat(line, one, sizeof(line) - strlen(line) - 1);
      first = false;
    }
  }
  if (dwICC & ~known) {
    char one[48];
    snprintf(one, sizeof(one), "%sunknown(0x%x)", first ? "" : "+",
             dwICC & ~known);
    strncat(line, one, sizeof(line) - strlen(line) - 1);
    first = false;
  }
  char out[384];
  snprintf(out, sizeof(out), "comctl32: InitCommonControlsEx dwICC=0x%x (%s)",
           dwICC, line[0] ? line : "none");
  log_line(out);
}

} // namespace

extern "C" {

void TRT_GUEST_ABI trt_InitCommonControls(void) {
  log_line("comctl32: InitCommonControls (all classes accepted)");
}

int TRT_GUEST_ABI trt_InitCommonControlsEx(const iccx* classes) {
  if (!classes) {
    // Windows returns FALSE on a NULL pointer; the log keeps it honest
    log_line("comctl32: InitCommonControlsEx(NULL) -> FALSE");
    return 0;
  }
  log_flags(classes->dwICC);
  return 1;  // TRUE: accepted (console has no common controls to draw)
}

// ---- Subclass family (SetWindowSubclass/RemoveWindowSubclass/DefSubclassProc)
// Real Win32 keeps a per-window subclass chain and a "current proc" cursor
// during dispatch. The console window layer has no comctl32 message loop
// integration, so the chain is RECORDED (named, per window) and
// DefSubclassProc forwards to the window's base wndproc (DefWindowProcW).
// Subclass hooks are theme/editor tweaks; boot depth does not depend on
// them firing. Every install is logged so a game that truly needs the hook
// shows up as a named work item, not a silent no-op.
// bridge_user32.cpp owns the base window procedure
i64 TRT_GUEST_ABI trt_DefWindowProcW(void* hwnd, u32 msg, u64 wparam,
                                     u64 lparam);

struct sub_class {
  void* hwnd;
  void* proc;
  u64 id;
  u64 refdata;
  int used;
};
static sub_class g_subclasses[128];
static int g_subclass_count = 0;

int TRT_GUEST_ABI trt_SetWindowSubclass(void* hwnd, void* proc, u64 id,
                                        u64 refdata) {
  if (!hwnd || !proc) return 0;
  if (g_subclass_count < (int)(sizeof(g_subclasses) / sizeof(g_subclasses[0]))) {
    sub_class& s = g_subclasses[g_subclass_count++];
    s.hwnd = hwnd;
    s.proc = proc;
    s.id = id;
    s.refdata = refdata;
    s.used = 1;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "comctl32: SetWindowSubclass hwnd=%p proc=%p id=%llu -> recorded "
           "(chain not dispatched; DefSubclassProc -> base wndproc)",
           hwnd, proc, (unsigned long long)id);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_RemoveWindowSubclass(void* hwnd, void* proc, u64 id) {
  for (int i = 0; i < g_subclass_count; ++i) {
    if (g_subclasses[i].used && g_subclasses[i].hwnd == hwnd &&
        g_subclasses[i].proc == proc && g_subclasses[i].id == id) {
      g_subclasses[i].used = 0;
      return 1;
    }
  }
  return 0;
}

i64 TRT_GUEST_ABI trt_DefSubclassProc(void* hwnd, u32 msg, u64 wparam,
                                      u64 lparam) {
  // Forward to the base window procedure (see the chain note above).
  return trt_DefWindowProcW(hwnd, msg, wparam, lparam);
}

static int task_dialog_pick_button(u32 common_btns) {
  if (common_btns & 0x01u) return 1;  // IDOK
  if (common_btns & 0x02u) return 6;  // IDYES
  if (common_btns & 0x10u) return 4;  // IDRETRY
  if (common_btns & 0x08u) return 2;  // IDCANCEL
  if (common_btns & 0x20u) return 2;  // IDCANCEL / Close
  return 1;
}

i32 TRT_GUEST_ABI trt_TaskDialog(void* hwnd, void* hinst, const u16* title,
                                 const u16* main_inst, const u16* content,
                                 u32 common_buttons, const u16* icon,
                                 int* pn_button) {
  (void)hwnd; (void)hinst; (void)title; (void)main_inst; (void)content; (void)icon;
  log_line("comctl32: TaskDialog (auto-dismissed cleanly with default button)");
  if (pn_button) *pn_button = task_dialog_pick_button(common_buttons);
  return 0;  // S_OK
}

i32 TRT_GUEST_ABI trt_TaskDialogIndirect(const void* task_config, int* pn_button,
                                         int* pn_radio, int* pf_verified) {
  if (!task_config) return (i32)0x80070057u;  // E_INVALIDARG
  const u32 cb = *(const u32*)task_config;
  u32 common_buttons = 1u;
  if (cb == 96u) {
    common_buttons = *(const u32*)((const u8*)task_config + 16);
  } else if (cb >= 152u) {
    common_buttons = *(const u32*)((const u8*)task_config + 28);
  }
  log_line("comctl32: TaskDialogIndirect (auto-dismissed cleanly with default button)");
  if (pn_button) *pn_button = task_dialog_pick_button(common_buttons);
  if (pn_radio) *pn_radio = 0;
  if (pf_verified) *pf_verified = 0;
  return 0;  // S_OK
}


// ---- ImageList family (Wine dlls/comctl32/imagelist.c, bookkeeping) --------
// A real in-memory image list: cx/cy/flags/count/capacity plus one HICON
// per image (allocated via trt_user32_icon_alloc, the same handle pool the
// shell icon extraction uses). There is no GDI surface on the console, so
// Draw/DrawEx are honest no-ops returning TRUE; everything else —
// Create/Destroy/Add/Remove/ReplaceIcon/GetIconSize/SetIconSize/
// GetImageCount/GetImageInfo/GetIcon/SetImageCount/BkColor/drag state —
// is real bookkeeping a game can observe.
constexpr u32 k_imagelist_magic = 0x53414D58;  // "X MAS" (Wine IMAGELIST_MAGIC)
struct trt_imagelist {
  u32 magic;
  int cx;
  int cy;
  u32 flags;
  int count;
  int capacity;
  void** icons;
  u32 bkcolor;
  int overlay[4];
};

static bool il_valid(const trt_imagelist* l) {
  return l && l->magic == k_imagelist_magic;
}

static int il_grow(trt_imagelist* l, int need) {
  if (need <= l->capacity) return 1;
  int nc = l->capacity ? l->capacity : 4;
  while (nc < need) nc *= 2;
  void** ni = (void**)realloc(l->icons, (size_t)nc * sizeof(void*));
  if (!ni) return 0;
  for (int i = l->capacity; i < nc; ++i) ni[i] = nullptr;
  l->icons = ni;
  l->capacity = nc;
  return 1;
}

void* TRT_GUEST_ABI trt_ImageList_Create(int cx, int cy, u32 flags,
                                         int initial, int grow) {
  if (cx <= 0 || cy <= 0) return nullptr;
  auto* l = (trt_imagelist*)malloc(sizeof(trt_imagelist));
  if (!l) return nullptr;
  l->magic = k_imagelist_magic;
  l->cx = cx;
  l->cy = cy;
  l->flags = flags;
  l->count = 0;
  l->capacity = 0;
  l->icons = nullptr;
  l->bkcolor = 0xFFFFFFFFu;  // CLR_NONE
  for (int i = 0; i < 4; ++i) l->overlay[i] = -1;
  if (initial > 0 && !il_grow(l, initial)) { free(l); return nullptr; }
  (void)grow;
  char line[128];
  snprintf(line, sizeof(line), "comctl32: ImageList_Create(%dx%d flags=0x%x) -> %p",
           cx, cy, flags, (void*)l);
  log_line(line);
  return l;
}

int TRT_GUEST_ABI trt_ImageList_Destroy(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  l->magic = 0;
  free(l->icons);
  free(l);
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_Add(void* himl, void* hbm_image, void* hbm_mask) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return -1;
  (void)hbm_image; (void)hbm_mask;
  if (!il_grow(l, l->count + 1)) return -1;
  // The image content lives in a guest HBITMAP we cannot rasterise on the
  // console; the list keeps a real icon handle at the list cell size so
  // GetIcon/Draw have something truthful to hand back.
  void* ico = trt_user32_icon_alloc(l->cx, l->cy);
  l->icons[l->count] = ico;
  return l->count++;
}

// run 95: TETR.IO os-fallback. AddMasked is Add with a colour-key mask;
// the list stores icon handles (see Add), so it shares Add's real path and
// its -1-on-invalid-list contract.
int TRT_GUEST_ABI trt_ImageList_AddMasked(void* himl, void* hbm_image,
                                          u32 cr_mask) {
  (void)cr_mask;
  return trt_ImageList_Add(himl, hbm_image, nullptr);
}

int TRT_GUEST_ABI trt_ImageList_GetImageCount(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  return l->count;
}

static int TRT_GUEST_ABI trt_ImageList_GetIconSize2(void* himl, int* cx, int* cy) {
  auto* l = (trt_imagelist*)himl;
  if (cx) *cx = il_valid(l) ? l->cx : 32;
  if (cy) *cy = il_valid(l) ? l->cy : 32;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_SetIconSize(void* himl, int cx, int cy) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || cx <= 0 || cy <= 0) return 0;
  l->cx = cx;
  l->cy = cy;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_Remove(void* himl, int i) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  if (i == -1) {
    l->count = 0;
    return 1;
  }
  if (i < 0 || i >= l->count) return 0;
  for (int j = i; j + 1 < l->count; ++j) l->icons[j] = l->icons[j + 1];
  --l->count;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_RemoveAll(void* himl) {
  return trt_ImageList_Remove(himl, -1);
}

int TRT_GUEST_ABI trt_ImageList_ReplaceIcon(void* himl, int i, void* hicon) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < -1 || i >= l->count) return -1;
  if (i == -1) {
    if (!il_grow(l, l->count + 1)) return -1;
    l->icons[l->count] = hicon;
    return l->count++;
  }
  l->icons[i] = hicon;
  return i;
}

int TRT_GUEST_ABI trt_ImageList_SetImageCount(void* himl, u32 count) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  if ((int)count > l->count) {
    if (!il_grow(l, (int)count)) return 0;
    while (l->count < (int)count) l->icons[l->count++] = nullptr;
  } else {
    l->count = (int)count;
  }
  return 1;
}

// IMAGEINFO (x64): hbmImage ptr@0, hbmMask ptr@8, Unused1 u32@16,
// Unused2 u32@20, rcImage RECT (4xi32)@24. Total 40 bytes.
int TRT_GUEST_ABI trt_ImageList_GetImageInfo(void* himl, int i, void* info) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count || !info) return 0;
  u8* p = (u8*)info;
  memset(p, 0, 40);
  void* img = l->icons[i];
  memcpy(p + 0, &img, 8);
  const i32 zero = 0;
  memcpy(p + 16, &zero, 4);
  memcpy(p + 20, &zero, 4);
  i32 rect[4] = {0, 0, l->cx, l->cy};
  memcpy(p + 24, rect, 16);
  return 1;
}

void* TRT_GUEST_ABI trt_ImageList_GetIcon(void* himl, int i, u32 flags) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return nullptr;
  (void)flags;
  if (l->icons[i]) return l->icons[i];
  l->icons[i] = trt_user32_icon_alloc(l->cx, l->cy);
  return l->icons[i];
}

u32 TRT_GUEST_ABI trt_ImageList_GetBkColor(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0xFFFFFFFFu;
  return l->bkcolor;
}

u32 TRT_GUEST_ABI trt_ImageList_SetBkColor(void* himl, u32 clr) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0xFFFFFFFFu;
  const u32 prev = l->bkcolor;
  l->bkcolor = clr;
  return prev;
}

int TRT_GUEST_ABI trt_ImageList_Draw(void* himl, int i, void* hdc, int x, int y,
                                     u32 style) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  (void)hdc; (void)x; (void)y; (void)style;
  return 1;  // no GDI surface on the console; the index was valid
}

int TRT_GUEST_ABI trt_ImageList_DrawEx(void* himl, int i, void* hdc, int x, int y,
                                       int dx, int dy, u32 bk, u32 fg, u32 style) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  (void)hdc; (void)x; (void)y; (void)dx; (void)dy; (void)bk; (void)fg; (void)style;
  return 1;
}

// Drag-image state (real tracking; nothing is drawn on the console).
static void* g_drag_himl = nullptr;
static int g_drag_index = -1;
static int g_drag_x = 0, g_drag_y = 0;
static int g_drag_visible = 0;

int TRT_GUEST_ABI trt_ImageList_BeginDrag(void* himl, int track, int dx, int dy) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || track < 0 || track >= l->count) return 0;
  g_drag_himl = himl;
  g_drag_index = track;
  g_drag_x = dx;
  g_drag_y = dy;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_DragEnter(void* hwnd, int x, int y) {
  (void)hwnd;
  if (!g_drag_himl) return 0;
  g_drag_x = x;
  g_drag_y = y;
  g_drag_visible = 1;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_DragMove(int x, int y) {
  if (!g_drag_himl) return 0;
  g_drag_x = x;
  g_drag_y = y;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_DragLeave(void* hwnd) {
  (void)hwnd;
  g_drag_visible = 0;
  return 1;
}
void TRT_GUEST_ABI trt_ImageList_EndDrag(void) {
  g_drag_himl = nullptr;
  g_drag_index = -1;
  g_drag_visible = 0;
}
int TRT_GUEST_ABI trt_ImageList_DragShowNolock(int show) {
  if (!g_drag_himl) return 0;
  g_drag_visible = show ? 1 : 0;
  return 1;
}
int TRT_GUEST_ABI trt_ImageList_SetDragCursorImage(void* himl, int i, int dx, int dy) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  g_drag_himl = himl;
  g_drag_index = i;
  g_drag_x = dx;
  g_drag_y = dy;
  return 1;
}

static int TRT_GUEST_ABI trt_ImageList_GetIconSize(void* himl, int* cx, int* cy) {
  return trt_ImageList_GetIconSize2(himl, cx, cy);
}

int trt_bridge_register_comctl(void) {
  static const trt_named_fn k_comctl32_fns[] = {
      {"ImageList_GetIconSize", (void*)&trt_ImageList_GetIconSize},
      {"ImageList_Create", (void*)&trt_ImageList_Create},
      {"ImageList_Destroy", (void*)&trt_ImageList_Destroy},
      {"ImageList_Add", (void*)&trt_ImageList_Add},
      {"ImageList_AddMasked", (void*)&trt_ImageList_AddMasked},
      {"ImageList_Draw", (void*)&trt_ImageList_Draw},
      {"ImageList_DrawEx", (void*)&trt_ImageList_DrawEx},
      {"ImageList_GetImageCount", (void*)&trt_ImageList_GetImageCount},
      {"ImageList_SetIconSize", (void*)&trt_ImageList_SetIconSize},
      {"ImageList_Remove", (void*)&trt_ImageList_Remove},
      {"ImageList_RemoveAll", (void*)&trt_ImageList_RemoveAll},
      {"ImageList_ReplaceIcon", (void*)&trt_ImageList_ReplaceIcon},
      {"ImageList_SetImageCount", (void*)&trt_ImageList_SetImageCount},
      {"ImageList_GetImageInfo", (void*)&trt_ImageList_GetImageInfo},
      {"ImageList_GetIcon", (void*)&trt_ImageList_GetIcon},
      {"ImageList_GetBkColor", (void*)&trt_ImageList_GetBkColor},
      {"ImageList_SetBkColor", (void*)&trt_ImageList_SetBkColor},
      {"ImageList_BeginDrag", (void*)&trt_ImageList_BeginDrag},
      {"ImageList_DragEnter", (void*)&trt_ImageList_DragEnter},
      {"ImageList_DragMove", (void*)&trt_ImageList_DragMove},
      {"ImageList_DragLeave", (void*)&trt_ImageList_DragLeave},
      {"ImageList_EndDrag", (void*)&trt_ImageList_EndDrag},
      {"ImageList_DragShowNolock", (void*)&trt_ImageList_DragShowNolock},
      {"ImageList_SetDragCursorImage", (void*)&trt_ImageList_SetDragCursorImage},
      {"InitCommonControls", (void*)&trt_InitCommonControls},
      {"InitCommonControlsEx", (void*)&trt_InitCommonControlsEx},
      {"#17", (void*)&trt_InitCommonControls},  // ordinal form of InitCommonControls
      // OrTMM imports COMCTL32 ordinal 380 = InitCommonControlsEx on x64
      // (checked: llvm-objdump shows a bare hint/ord 380 in its COMCTL32
      // import table). The loader passes ordinal-only imports here with
      // symbol == NULL, so the ordinal is registered as "#380".
      {"#380", (void*)&trt_InitCommonControlsEx},
      {"TaskDialog", (void*)&trt_TaskDialog},
      {"#344", (void*)&trt_TaskDialog},
      {"TaskDialogIndirect", (void*)&trt_TaskDialogIndirect},
      {"#345", (void*)&trt_TaskDialogIndirect},
      {"SetWindowSubclass", (void*)&trt_SetWindowSubclass},
      {"RemoveWindowSubclass", (void*)&trt_RemoveWindowSubclass},
      {"DefSubclassProc", (void*)&trt_DefSubclassProc},
  };
  trt_module_register("comctl32.dll", TRT_ROUTE_BUILTIN, k_comctl32_fns,
                      (int)(sizeof(k_comctl32_fns) / sizeof(k_comctl32_fns[0])));
  return 0;
}

} // extern "C"
