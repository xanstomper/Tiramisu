// tiramisu/src/trt/bridge_comctl.cpp
// COMCTL32 bridge. See bridge_comctl.h.
//
// Fail-visible rule: InitCommonControlsEx returns TRUE only when every
// requested ICC_* class is backed by a real state proc (slice 4a below);
// unimplemented/unknown bits return FALSE and are named in the log.
// OrTMM's import is ordinal-only (#380), which resolves to the same
// function through the "#380" registration.
#include "bridge_comctl.h"
#include "bridge_user32.h"
#include "thunk.h"

#include <stdlib.h>
#include "trt.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

#include "images.h"  // trt_call_guest (subclass base dispatch)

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

// One lock for the subclass table and the control-state table below.
// Never held while calling guest code (subclass/base procs) or user32.
static std::mutex g_comctl_mu;

extern "C" {

// ICC bits whose classes are fully backed by real state procs below
// (slices 4a+4b+remainder). STANDARD = user32 builtin classes
// (button/edit/... exist). PAGESCROLLER/NATIVEFNT classes do not
// exist yet: requesting them returns FALSE and names them, instead of
// the old accept-everything TRUE that left CreateWindow to fail later
// on a NULL HWND the caller might not check.
constexpr u32 k_icc_supported =
    ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES | ICC_BAR_CLASSES |
    ICC_TAB_CLASSES | ICC_UPDOWN_CLASS | ICC_PROGRESS_CLASS |
    ICC_HOTCLASS | ICC_DATE_CLASSES | ICC_USEREX_CLASSES |
    ICC_COOL_CLASSES | ICC_INTERNET_CLASSES | ICC_STANDARD_CLASSES |
    ICC_LINK_CLASS;

void TRT_GUEST_ABI trt_InitCommonControls(void) {
  log_line("comctl32: InitCommonControls (supported classes registered: "
           "listview/treeview/bar/tab/updown/progress/hotkey/date/"
           "userex/cool/internet/standard/link; pagescroller/nativefont "
           "absent)");
}

int TRT_GUEST_ABI trt_InitCommonControlsEx(const iccx* classes) {
  if (!classes || classes->dwSize < 8) {
    log_line("comctl32: InitCommonControlsEx(NULL/bad dwSize) -> FALSE");
    return 0;
  }
  log_flags(classes->dwICC);
  const u32 missing = classes->dwICC & ~k_icc_supported;
  if (missing) {
    char line[256];
    snprintf(line, sizeof(line),
             "comctl32: InitCommonControlsEx dwICC=0x%x -> FALSE "
             "(unimplemented ICC bits 0x%x; supported classes still "
             "registered)", classes->dwICC, missing);
    log_line(line);
    return 0;
  }
  return 1;  // TRUE: every requested class exists with a state proc
}

// ---- Subclass family (SetWindowSubclass/RemoveWindowSubclass/DefSubclassProc)
// Real Win32 keeps a per-window subclass chain and a "current proc" cursor
// during dispatch. bridge_user32 dispatch() routes through
// trt_comctl_dispatch (end of file): chain procs run newest-first with
// their id/refdata, DefSubclassProc advances the cursor, and the tail of
// the chain reaches the base wndproc / control state proc / DefWindowProcW.
// bridge_user32.cpp owns the base window procedure
i64 TRT_GUEST_ABI trt_DefWindowProcW(void* hwnd, u32 msg, u64 wparam,
                                     u64 lparam);

struct sub_class {
  void* hwnd;
  void* proc;
  u64 id;
  u64 refdata;
  u64 seq;  // install order; dispatch runs newest first
  int used;
};
static sub_class g_subclasses[128];
static int g_subclass_count = 0;
static u64 g_subclass_seq = 0;

int TRT_GUEST_ABI trt_SetWindowSubclass(void* hwnd, void* proc, u64 id,
                                        u64 refdata) {
  if (!hwnd || !proc) return 0;
  {
    std::lock_guard<std::mutex> lk(g_comctl_mu);
    int free_slot = -1;
    for (int i = 0; i < g_subclass_count; ++i) {
      if (g_subclasses[i].used && g_subclasses[i].hwnd == hwnd &&
          g_subclasses[i].proc == proc && g_subclasses[i].id == id) {
        g_subclasses[i].refdata = refdata;  // update in place, keep order
        return 1;
      }
      if (!g_subclasses[i].used && free_slot < 0) free_slot = i;
    }
    const int cap = (int)(sizeof(g_subclasses) / sizeof(g_subclasses[0]));
    int idx = free_slot >= 0 ? free_slot
                             : (g_subclass_count < cap ? g_subclass_count++ : -1);
    if (idx < 0) {
      log_line("comctl32: SetWindowSubclass table full -> FALSE");
      return 0;
    }
    sub_class& sc = g_subclasses[idx];
    sc.hwnd = hwnd;
    sc.proc = proc;
    sc.id = id;
    sc.refdata = refdata;
    sc.seq = ++g_subclass_seq;
    sc.used = 1;
  }
  char line[128];
  snprintf(line, sizeof(line),
           "comctl32: SetWindowSubclass hwnd=%p proc=%p id=%llu -> chain "
           "dispatched newest-first, DefSubclassProc advances",
           hwnd, proc, (unsigned long long)id);
  log_line(line);
  return 1;
}

int TRT_GUEST_ABI trt_RemoveWindowSubclass(void* hwnd, void* proc, u64 id) {
  std::lock_guard<std::mutex> lk(g_comctl_mu);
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
                                      u64 lparam);  // defined below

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

// Run 418 (Hotline Miami): ImageList_Read/Write serialize an imagelist to an
// IStream in the comctl32 on-disk format, which this bridge does not
// implement. Fail honestly (NULL / FALSE) rather than inventing a stream
// format the guest would then trust.
void* TRT_GUEST_ABI trt_ImageList_Read(void* stream) {
  (void)stream;
  log_line("comctl32: ImageList_Read -> NULL (stream format unsupported)");
  return nullptr;
}
int TRT_GUEST_ABI trt_ImageList_Write(void* himl, void* stream) {
  (void)stream;
  if (!il_valid((trt_imagelist*)himl)) return 0;
  log_line("comctl32: ImageList_Write -> FALSE (stream format unsupported)");
  return 0;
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


// ---- Wine POSIX-to-MSIX comctl32 export completion (Lane 6) ----------------

int TRT_GUEST_ABI trt_GetWindowSubclass(void* hwnd, void* proc, u64 id,
                                        u64* refdata) {
  if (!hwnd || !proc) return 0;
  std::lock_guard<std::mutex> lk(g_comctl_mu);
  for (int i = 0; i < g_subclass_count; ++i) {
    if (g_subclasses[i].used && g_subclasses[i].hwnd == hwnd &&
        g_subclasses[i].proc == proc && g_subclasses[i].id == id) {
      if (refdata) *refdata = g_subclasses[i].refdata;
      return 1;
    }
  }
  return 0;
}

int TRT_GUEST_ABI trt_ImageList_AddIcon(void* himl, void* hicon) {
  return trt_ImageList_ReplaceIcon(himl, -1, hicon);
}

void* TRT_GUEST_ABI trt_ImageList_Duplicate(void* himl) {
  auto* src_l = (trt_imagelist*)himl;
  if (!il_valid(src_l)) return nullptr;
  auto* dst = (trt_imagelist*)trt_ImageList_Create(
      src_l->cx, src_l->cy, src_l->flags, src_l->count, 4);
  if (!dst) return nullptr;
  dst->bkcolor = src_l->bkcolor;
  for (int i = 0; i < 4; ++i) dst->overlay[i] = src_l->overlay[i];
  if (src_l->count > 0) {
    if (!il_grow(dst, src_l->count)) {
      trt_ImageList_Destroy(dst);
      return nullptr;
    }
    for (int i = 0; i < src_l->count; ++i) dst->icons[i] = src_l->icons[i];
    dst->count = src_l->count;
  }
  return dst;
}

int TRT_GUEST_ABI trt_ImageList_Copy(void* himl_dst, int i_dst, void* himl_src,
                                     int i_src, u32 flags) {
  auto* dst = (trt_imagelist*)himl_dst;
  auto* src_l = (trt_imagelist*)himl_src;
  if (!il_valid(dst) || !il_valid(src_l)) return 0;
  if (i_dst < 0 || i_dst >= dst->count || i_src < 0 || i_src >= src_l->count)
    return 0;
  if (flags & 1u) {  // ILCF_SWAP
    void* tmp = dst->icons[i_dst];
    dst->icons[i_dst] = src_l->icons[i_src];
    src_l->icons[i_src] = tmp;
  } else {  // ILCF_MOVE (copy)
    dst->icons[i_dst] = src_l->icons[i_src];
  }
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_GetImageRect(void* himl, int i, int* rc) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || !rc || i < 0 || i >= l->count) return 0;
  rc[0] = 0;
  rc[1] = 0;
  rc[2] = l->cx;
  rc[3] = l->cy;
  return 1;
}

u32 TRT_GUEST_ABI trt_ImageList_GetFlags(void* himl) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  return l->flags;
}

int TRT_GUEST_ABI trt_ImageList_SetFlags(void* himl, u32 flags) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l)) return 0;
  l->flags = flags;
  l->count = 0;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_SetOverlayImage(void* himl, int i_image,
                                                int i_overlay) {
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i_overlay < 1 || i_overlay > 15) return 0;
  if (i_image < 0 || i_image >= l->count) return 0;
  if (i_overlay <= 4) l->overlay[i_overlay - 1] = i_image;
  return 1;
}

void* TRT_GUEST_ABI trt_ImageList_GetDragImage(int* pt, int* pt_hotspot) {
  if (!g_drag_himl) return nullptr;
  if (pt) { pt[0] = g_drag_x; pt[1] = g_drag_y; }
  if (pt_hotspot) { pt_hotspot[0] = 0; pt_hotspot[1] = 0; }
  return g_drag_himl;
}

int TRT_GUEST_ABI trt_ImageList_DrawIndirect(const void* pimldp) {
  if (!pimldp) return 0;
  const u32 cb = *(const u32*)pimldp;
  if (cb < 40) return 0;
  return 1;
}

int TRT_GUEST_ABI trt_ImageList_Replace(void* himl, int i, void* hbm_img,
                                        void* hbm_mask) {
  (void)hbm_img; (void)hbm_mask;
  auto* l = (trt_imagelist*)himl;
  if (!il_valid(l) || i < 0 || i >= l->count) return 0;
  l->icons[i] = trt_user32_icon_alloc(l->cx, l->cy);
  return 1;
}

// ---- DPA (Dynamic Pointer Array) — Wine dlls/comctl32/dpa.c ----------------
struct trt_dpa {
  int count;
  void** ptrs;
  void* heap;
  int cap;
  int grow;
};

void* TRT_GUEST_ABI trt_DPA_CreateEx(int grow, void* heap) {
  auto* d = (trt_dpa*)calloc(1, sizeof(trt_dpa));
  if (!d) return nullptr;
  d->grow = grow > 0 ? grow : 8;
  d->heap = heap;
  return d;
}

void* TRT_GUEST_ABI trt_DPA_Create(int grow) {
  return trt_DPA_CreateEx(grow, nullptr);
}

int TRT_GUEST_ABI trt_DPA_Grow(void* hdpa, int need) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return 0;
  if (need <= d->cap) return 1;
  int grow = d->grow > 0 ? d->grow : 8;
  int nc = ((need + grow - 1) / grow) * grow;
  if (nc < need) nc = need;
  void** np = (void**)realloc(d->ptrs, (size_t)nc * sizeof(void*));
  if (!np) return 0;
  for (int i = d->cap; i < nc; ++i) np[i] = nullptr;
  d->ptrs = np;
  d->cap = nc;
  return 1;
}

int TRT_GUEST_ABI trt_DPA_Destroy(void* hdpa) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return 1;
  free(d->ptrs);
  free(d);
  return 1;
}

void TRT_GUEST_ABI trt_DPA_EnumCallback(void* hdpa, void* cb, void* data) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || !cb) return;
  typedef int (TRT_GUEST_ABI * fn_enum)(void*, void*);
  const fn_enum fn = (fn_enum)cb;
  for (int i = 0; i < d->count; ++i) {
    if (!fn(d->ptrs[i], data)) break;
  }
}

void TRT_GUEST_ABI trt_DPA_DestroyCallback(void* hdpa, void* cb, void* data) {
  trt_DPA_EnumCallback(hdpa, cb, data);
  trt_DPA_Destroy(hdpa);
}

void* TRT_GUEST_ABI trt_DPA_Clone(void* hdpa, void* hdpa_new) {
  auto* src_d = (trt_dpa*)hdpa;
  if (!src_d) return nullptr;
  auto* dst = hdpa_new ? (trt_dpa*)hdpa_new
                       : (trt_dpa*)trt_DPA_CreateEx(src_d->grow, src_d->heap);
  if (!dst) return nullptr;
  if (src_d->count > 0) {
    if (!trt_DPA_Grow(dst, src_d->count)) {
      if (!hdpa_new) trt_DPA_Destroy(dst);
      return nullptr;
    }
    memcpy(dst->ptrs, src_d->ptrs, (size_t)src_d->count * sizeof(void*));
  }
  dst->count = src_d->count;
  return dst;
}

void* TRT_GUEST_ABI trt_DPA_GetPtr(void* hdpa, i64 idx) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0 || idx >= d->count) return nullptr;
  return d->ptrs[idx];
}

int TRT_GUEST_ABI trt_DPA_GetPtrIndex(void* hdpa, const void* ptr) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return -1;
  for (int i = 0; i < d->count; ++i) {
    if (d->ptrs[i] == ptr) return i;
  }
  return -1;
}

int TRT_GUEST_ABI trt_DPA_InsertPtr(void* hdpa, int idx, void* ptr) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0) return -1;
  if (idx > d->count) idx = d->count;
  if (!trt_DPA_Grow(d, d->count + 1)) return -1;
  if (idx < d->count) {
    memmove(&d->ptrs[idx + 1], &d->ptrs[idx],
            (size_t)(d->count - idx) * sizeof(void*));
  }
  d->ptrs[idx] = ptr;
  d->count++;
  return idx;
}

int TRT_GUEST_ABI trt_DPA_SetPtr(void* hdpa, int idx, void* ptr) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0) return 0;
  if (idx >= d->count) {
    if (!trt_DPA_Grow(d, idx + 1)) return 0;
    for (int i = d->count; i < idx; ++i) d->ptrs[i] = nullptr;
    d->count = idx + 1;
  }
  d->ptrs[idx] = ptr;
  return 1;
}

void* TRT_GUEST_ABI trt_DPA_DeletePtr(void* hdpa, int idx) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || idx < 0 || idx >= d->count) return nullptr;
  void* old = d->ptrs[idx];
  if (idx + 1 < d->count) {
    memmove(&d->ptrs[idx], &d->ptrs[idx + 1],
            (size_t)(d->count - idx - 1) * sizeof(void*));
  }
  d->count--;
  return old;
}

int TRT_GUEST_ABI trt_DPA_DeleteAllPtrs(void* hdpa) {
  auto* d = (trt_dpa*)hdpa;
  if (!d) return 0;
  d->count = 0;
  return 1;
}

typedef int (TRT_GUEST_ABI * fn_dpa_cmp)(void*, void*, i64);

static void dpa_mergesort(void** arr, void** tmp, int lo, int hi,
                          fn_dpa_cmp cmp, i64 lparam) {
  if (hi - lo <= 1) return;
  const int mid = lo + (hi - lo) / 2;
  dpa_mergesort(arr, tmp, lo, mid, cmp, lparam);
  dpa_mergesort(arr, tmp, mid, hi, cmp, lparam);
  int i = lo, j = mid, k = lo;
  while (i < mid && j < hi) {
    if (cmp(arr[i], arr[j], lparam) <= 0) tmp[k++] = arr[i++];
    else tmp[k++] = arr[j++];
  }
  while (i < mid) tmp[k++] = arr[i++];
  while (j < hi) tmp[k++] = arr[j++];
  for (int x = lo; x < hi; ++x) arr[x] = tmp[x];
}

int TRT_GUEST_ABI trt_DPA_Sort(void* hdpa, void* cmp, i64 lparam) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || !cmp) return 0;
  if (d->count <= 1) return 1;
  void** tmp = (void**)malloc((size_t)d->count * sizeof(void*));
  if (!tmp) return 0;
  dpa_mergesort(d->ptrs, tmp, 0, d->count, (fn_dpa_cmp)cmp, lparam);
  free(tmp);
  return 1;
}

int TRT_GUEST_ABI trt_DPA_Search(void* hdpa, void* find, int start,
                                 void* cmp, i64 lparam, u32 options) {
  auto* d = (trt_dpa*)hdpa;
  if (!d || !cmp) return -1;
  if (start < 0) start = 0;
  const fn_dpa_cmp fn = (fn_dpa_cmp)cmp;
  if (options & 1u) {  // DPAS_SORTED
    int lo = start, hi = d->count - 1;
    while (lo <= hi) {
      int mid = lo + (hi - lo) / 2;
      int c = fn(find, d->ptrs[mid], lparam);
      if (c == 0) return mid;
      if (c < 0) hi = mid - 1;
      else lo = mid + 1;
    }
    if (options & 2u) return lo;  // DPAS_INSERTBEFORE
    if (options & 4u) return lo;  // DPAS_INSERTAFTER
    return -1;
  }
  for (int i = start; i < d->count; ++i) {
    if (fn(find, d->ptrs[i], lparam) == 0) return i;
  }
  return -1;
}

// ---- DSA (Dynamic Structure Array) — Wine dlls/comctl32/dsa.c --------------
struct trt_dsa {
  int count;
  u8* data;
  int cap;
  int item_size;
  int grow;
};

void* TRT_GUEST_ABI trt_DSA_Create(int item_size, int grow) {
  if (item_size <= 0) return nullptr;
  auto* d = (trt_dsa*)calloc(1, sizeof(trt_dsa));
  if (!d) return nullptr;
  d->item_size = item_size;
  d->grow = grow > 0 ? grow : 8;
  return d;
}

static int dsa_grow(trt_dsa* d, int need) {
  if (need <= d->cap) return 1;
  int grow = d->grow > 0 ? d->grow : 8;
  int nc = ((need + grow - 1) / grow) * grow;
  if (nc < need) nc = need;
  u8* nd = (u8*)realloc(d->data, (size_t)nc * (size_t)d->item_size);
  if (!nd) return 0;
  d->data = nd;
  d->cap = nc;
  return 1;
}

int TRT_GUEST_ABI trt_DSA_Destroy(void* hdsa) {
  auto* d = (trt_dsa*)hdsa;
  if (!d) return 1;
  free(d->data);
  free(d);
  return 1;
}

void TRT_GUEST_ABI trt_DSA_EnumCallback(void* hdsa, void* cb, void* data) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !cb) return;
  typedef int (TRT_GUEST_ABI * fn_enum)(void*, void*);
  const fn_enum fn = (fn_enum)cb;
  for (int i = 0; i < d->count; ++i) {
    if (!fn(d->data + (size_t)i * (size_t)d->item_size, data)) break;
  }
}

void TRT_GUEST_ABI trt_DSA_DestroyCallback(void* hdsa, void* cb, void* data) {
  trt_DSA_EnumCallback(hdsa, cb, data);
  trt_DSA_Destroy(hdsa);
}

int TRT_GUEST_ABI trt_DSA_GetItem(void* hdsa, int idx, void* out) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !out || idx < 0 || idx >= d->count) return 0;
  memcpy(out, d->data + (size_t)idx * (size_t)d->item_size, (size_t)d->item_size);
  return 1;
}

void* TRT_GUEST_ABI trt_DSA_GetItemPtr(void* hdsa, int idx) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || idx < 0 || idx >= d->count) return nullptr;
  return d->data + (size_t)idx * (size_t)d->item_size;
}

int TRT_GUEST_ABI trt_DSA_InsertItem(void* hdsa, int idx, const void* item) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !item || idx < 0) return -1;
  if (idx > d->count) idx = d->count;
  if (!dsa_grow(d, d->count + 1)) return -1;
  if (idx < d->count) {
    memmove(d->data + (size_t)(idx + 1) * (size_t)d->item_size,
            d->data + (size_t)idx * (size_t)d->item_size,
            (size_t)(d->count - idx) * (size_t)d->item_size);
  }
  memcpy(d->data + (size_t)idx * (size_t)d->item_size, item, (size_t)d->item_size);
  d->count++;
  return idx;
}

int TRT_GUEST_ABI trt_DSA_SetItem(void* hdsa, int idx, const void* item) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || !item || idx < 0) return 0;
  if (idx >= d->count) {
    if (!dsa_grow(d, idx + 1)) return 0;
    memset(d->data + (size_t)d->count * (size_t)d->item_size, 0,
           (size_t)(idx - d->count) * (size_t)d->item_size);
    d->count = idx + 1;
  }
  memcpy(d->data + (size_t)idx * (size_t)d->item_size, item, (size_t)d->item_size);
  return 1;
}

int TRT_GUEST_ABI trt_DSA_DeleteItem(void* hdsa, int idx) {
  auto* d = (trt_dsa*)hdsa;
  if (!d || idx < 0 || idx >= d->count) return 0;
  if (idx + 1 < d->count) {
    memmove(d->data + (size_t)idx * (size_t)d->item_size,
            d->data + (size_t)(idx + 1) * (size_t)d->item_size,
            (size_t)(d->count - idx - 1) * (size_t)d->item_size);
  }
  d->count--;
  return 1;
}

int TRT_GUEST_ABI trt_DSA_DeleteAllItems(void* hdsa) {
  auto* d = (trt_dsa*)hdsa;
  if (!d) return 0;
  d->count = 0;
  return 1;
}

// ---- MUI language helpers --------------------------------------------------
static u16 g_mui_lang = 0x0409u;  // en-US

void TRT_GUEST_ABI trt_InitMUILanguage(u16 lang) {
  g_mui_lang = lang ? lang : 0x0409u;
}

u16 TRT_GUEST_ABI trt_GetMUILanguage(void) {
  return g_mui_lang;
}


// ---- R9 slice 4a: common-control window classes + subclass dispatch ------
// State-only wndprocs (brief r9-shell-comctl-comdlg-brief slice 4a, plus
// ToolbarWindow32/SysDateTimePick32/SysMonthCal32/msctls_hotkey32 so the
// ICC_BAR_CLASSES / ICC_DATE_CLASSES / ICC_HOTCLASS bits InitCommonControlsEx
// accepts are fully backed). Every message below reads/writes real stored
// state; WM_PAINT draws nothing (no fake pixels, no fake present), unknown
// WM_USER-range messages are named in the log once and return 0, and no
// notify is synthesised for programmatic changes (Windows does not send
// TCN_SELCHANGE/UDN_DELTAPOS/etc for TCM_SETCURSEL/UDM_SETPOS either).
// SysListView32/SysTreeView32 are slice 4b below (real item/column/
// subitem and node/expand state). ComboBoxEx32/ReBarWindow32/
// SysIPAddress32 are the remainder slice below (real item/band/field
// state, notifications, paint). SysPager/NativeFontCtl do NOT exist
// yet: CreateWindow for them fails ERROR_CLASS_DOES_NOT_EXIST and
// their ICC bits make InitCommonControlsEx return FALSE (named).
//
// Dispatch model: bridge_user32 dispatch() routes every window message
// through trt_comctl_dispatch (weak hook). If the window has a comctl
// subclass chain, procs run newest-first; DefSubclassProc advances the
// chain cursor (thread-local frame stack) and finally reaches the base:
// the guest-replaced GWL_WNDPROC if any, else the control state proc for
// a common-control class, else DefWindowProcW. Control windows are
// created with proc = trt_comctl_control_proc so a guest that subclasses
// via SetWindowLongPtr(GWL_WNDPROC) gets a real previous-proc pointer to
// forward to with CallWindowProc.

extern "C" void* TRT_STDCALL trt_CreateWindowExW(u32, const u16*, const u16*,
                                                  u32, int, int, int, int,
                                                  void*, void*, void*, void*);
extern "C" i64 TRT_STDCALL trt_SetWindowTextW(void*, const u16*);
extern "C" int TRT_STDCALL trt_GetWindowTextW(u64, u16*, int);
extern "C" i64 TRT_STDCALL trt_GetWindowLongPtrW(u64, int);
extern "C" i64 TRT_STDCALL trt_SendMessageW(void*, u32, u64, i64);
extern "C" int TRT_STDCALL trt_DestroyWindow(void*);
extern "C" void* TRT_STDCALL trt_BeginPaint(void*, void*);
extern "C" int TRT_STDCALL trt_EndPaint(void*, const void*);
extern "C" int TRT_STDCALL trt_FillRect(void*, const void*, void*);
extern "C" void* TRT_GUEST_ABI trt_CreateSolidBrush(u32);
extern "C" int TRT_GUEST_ABI trt_DeleteObject(void*);
extern "C" u32 TRT_GUEST_ABI trt_SetTextColor(void*, u32);
extern "C" u32 TRT_GUEST_ABI trt_SetBkColor(void*, u32);
extern "C" int TRT_GUEST_ABI trt_SetBkMode(void*, i32);
extern "C" int TRT_GUEST_ABI trt_TextOutW(void*, int, int, const u16*, int);
extern "C" void* TRT_STDCALL trt_SetFocus(void*);

namespace ctl {

enum kind {
  K_NONE = 0, K_PROGRESS, K_TRACKBAR, K_UPDOWN, K_STATUS, K_TAB, K_HEADER,
  K_TOOLTIP, K_SYSLINK, K_TOOLBAR, K_DATETIME, K_MONTHCAL, K_HOTKEY,
  K_LISTVIEW, K_TREEVIEW, K_COMBOEX, K_REBAR, K_IPADDR
};

struct item {
  u16 text[48];
  i64 lparam;
  i32 image;
  i32 cxy;
  u32 fmt;
  u32 state;
};
struct tool {
  u64 hwnd;
  u64 uid;
  u16 text[48];
  int used;
};
struct button {
  i32 bitmap;
  i32 id;
  u8 state;
  u8 style;
  i64 data;
  i64 str;
};
struct control {
  u64 hwnd;
  int kind;
  int used;
  i32 lo, hi, pos, step, page, line;
  i32 sel_lo, sel_hi, tic_freq, thumb_len;
  u32 bk_color, bar_color, ctl_state, marquee;
  u64 buddy, buddy_left, tooltips, notify, font, imagelist;
  u32 unicode_fmt, version;
  item items[64];
  int item_count, cursel;
  i32 parts[32];
  u16 part_text[32][48];
  int part_count, simple, min_height;
  tool tools[32];
  int tool_count, tool_active;
  i32 delay[4];
  u32 tip_bk, tip_fg;
  i32 max_tip_width;
  button buttons[128];
  int button_count, bitmap_count;
  i32 btn_cx, btn_cy, bmp_cx, bmp_cy, rows;
  u16 sys_time[8];   // SYSTEMTIME
  u16 range_lo[8], range_hi[8];
  u32 range_flags;
  u16 fmt_text[48];
  i32 first_day, max_sel, month_delta;
  u32 hotkey;        // vk | modifiers<<8
  u32 hotkey_rules;
  u16 link_id[48];
  u16 link_url[128];
  u32 link_state;
};

constexpr int k_max_controls = 128;
control g_controls[k_max_controls];
std::mutex& g_mu = g_comctl_mu;  // defined with subclass table above

bool name_eq(const u16* cls, const char* want) {
  if (!cls || ((uintptr_t)cls >> 16) == 0) return false;
  size_t i = 0;
  for (; want[i]; ++i) {
    u16 c = cls[i];
    if (c >= 'A' && c <= 'Z') c = (u16)(c + 32);
    if (c != (u16)want[i]) return false;
  }
  return cls[i] == 0;
}

int kind_of(const u16* cls) {
  if (name_eq(cls, "msctls_progress32")) return K_PROGRESS;
  if (name_eq(cls, "msctls_trackbar32")) return K_TRACKBAR;
  if (name_eq(cls, "msctls_updown32")) return K_UPDOWN;
  if (name_eq(cls, "msctls_statusbar32")) return K_STATUS;
  if (name_eq(cls, "systabcontrol32")) return K_TAB;
  if (name_eq(cls, "sysheader32")) return K_HEADER;
  if (name_eq(cls, "tooltips_class32")) return K_TOOLTIP;
  if (name_eq(cls, "syslink")) return K_SYSLINK;
  if (name_eq(cls, "toolbarwindow32")) return K_TOOLBAR;
  if (name_eq(cls, "sysdatetimepick32")) return K_DATETIME;
  if (name_eq(cls, "sysmonthcal32")) return K_MONTHCAL;
  if (name_eq(cls, "msctls_hotkey32")) return K_HOTKEY;
  if (name_eq(cls, "syslistview32")) return K_LISTVIEW;
  if (name_eq(cls, "systreeview32")) return K_TREEVIEW;
  if (name_eq(cls, "comboboxex32")) return K_COMBOEX;
  if (name_eq(cls, "rebarwindow32")) return K_REBAR;
  if (name_eq(cls, "sysipaddress32")) return K_IPADDR;
  return K_NONE;
}

const char* kind_name(int k) {
  switch (k) {
    case K_PROGRESS: return "msctls_progress32";
    case K_TRACKBAR: return "msctls_trackbar32";
    case K_UPDOWN: return "msctls_updown32";
    case K_STATUS: return "msctls_statusbar32";
    case K_TAB: return "SysTabControl32";
    case K_HEADER: return "SysHeader32";
    case K_TOOLTIP: return "tooltips_class32";
    case K_SYSLINK: return "SysLink";
    case K_TOOLBAR: return "ToolbarWindow32";
    case K_DATETIME: return "SysDateTimePick32";
    case K_MONTHCAL: return "SysMonthCal32";
    case K_HOTKEY: return "msctls_hotkey32";
    case K_LISTVIEW: return "SysListView32";
    case K_TREEVIEW: return "SysTreeView32";
    case K_COMBOEX: return "ComboBoxEx32";
    case K_REBAR: return "ReBarWindow32";
    case K_IPADDR: return "SysIPAddress32";
    default: return "?";
  }
}

void now_systemtime(u16* st) {
#ifdef _WIN32
  SYSTEMTIME s;
  GetLocalTime(&s);
  st[0] = s.wYear; st[1] = s.wMonth; st[2] = s.wDayOfWeek; st[3] = s.wDay;
  st[4] = s.wHour; st[5] = s.wMinute; st[6] = s.wSecond; st[7] = s.wMilliseconds;
#else
  time_t t = time(nullptr);
  struct tm tmv;
  localtime_r(&t, &tmv);
  st[0] = (u16)(tmv.tm_year + 1900); st[1] = (u16)(tmv.tm_mon + 1);
  st[2] = (u16)tmv.tm_wday; st[3] = (u16)tmv.tm_mday;
  st[4] = (u16)tmv.tm_hour; st[5] = (u16)tmv.tm_min;
  st[6] = (u16)tmv.tm_sec; st[7] = 0;
#endif
}

// Caller holds g_mu. Lazily materialises state on first message so a
// SendMessage immediately after CreateWindow (before the pump delivers
// WM_CREATE) observes real defaults, exactly like a created control.
control* get_locked(u64 hwnd, int k) {
  for (int i = 0; i < k_max_controls; ++i)
    if (g_controls[i].used && g_controls[i].hwnd == hwnd) return &g_controls[i];
  for (int i = 0; i < k_max_controls; ++i) {
    if (g_controls[i].used) continue;
    control& c = g_controls[i];
    memset(&c, 0, sizeof(c));
    c.hwnd = hwnd;
    c.kind = k;
    c.used = 1;
    c.lo = 0; c.hi = 100; c.pos = 0; c.step = 10; c.page = 20; c.line = 1;
    c.sel_lo = 0; c.sel_hi = 0; c.tic_freq = 1;
    c.bk_color = 0xFFFFFFFFu;  // CLR_NONE
    c.bar_color = 0xFFFFFFFFu;
    c.cursel = -1;
    c.part_count = 1; c.parts[0] = -1;
    c.unicode_fmt = 1; c.version = 6;
    c.delay[0] = 500; c.delay[1] = 5000; c.delay[2] = 100; c.delay[3] = 500;
    c.tip_bk = 0x00E1FFFFu; c.tip_fg = 0;
    c.max_tip_width = -1;
    c.first_day = -1; c.max_sel = 1; c.month_delta = 1;
    now_systemtime(c.sys_time);
    memcpy(c.range_lo, c.sys_time, sizeof(c.sys_time));
    memcpy(c.range_hi, c.sys_time, sizeof(c.sys_time));
    if (k == K_UPDOWN) { c.lo = 100; c.hi = 0; }  // UDM default range 100..0
    return &c;
  }
  return nullptr;
}

extern "C++" void forget_lv_tv_locked(u64 hwnd);  // slice 4b, below

void forget_locked(u64 hwnd) {
  for (int i = 0; i < k_max_controls; ++i)
    if (g_controls[i].used && g_controls[i].hwnd == hwnd)
      g_controls[i].used = 0;
  forget_lv_tv_locked(hwnd);
}

i32 clamp_pos(const control& c, i32 v) {
  const i32 mn = c.lo < c.hi ? c.lo : c.hi;
  const i32 mx = c.lo < c.hi ? c.hi : c.lo;
  return v < mn ? mn : (v > mx ? mx : v);
}

void copy_u16(u16* dst, size_t cap, const u16* src) {
  size_t i = 0;
  if (src) for (; i + 1 < cap && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
}
void copy_a(u16* dst, size_t cap, const char* src) {
  size_t i = 0;
  if (src) for (; i + 1 < cap && src[i]; ++i) dst[i] = (u16)(u8)src[i];
  dst[i] = 0;
}
int write_u16(const u16* src, u16* dst, int cap) {
  if (!dst || cap <= 0) return 0;
  int i = 0;
  for (; i + 1 < cap && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
  return i;
}
int write_a(const u16* src, char* dst, int cap) {
  if (!dst || cap <= 0) return 0;
  int i = 0;
  for (; i + 1 < cap && src[i]; ++i)
    dst[i] = src[i] < 128 ? (char)src[i] : '?';
  dst[i] = 0;
  return i;
}
int u16_len(const u16* s) {
  int n = 0;
  while (s[n]) ++n;
  return n;
}

void log_unhandled(int k, u32 msg) {
  static u32 seen[64];
  static int seen_count = 0;
  const u32 key = ((u32)k << 24) ^ msg;
  for (int i = 0; i < seen_count; ++i) if (seen[i] == key) return;
  if (seen_count < 64) seen[seen_count++] = key;
  char line[160];
  snprintf(line, sizeof(line),
           "comctl32: %s msg=0x%x unimplemented -> 0 (state-only control, "
           "no rendering)", kind_name(k), msg);
  log_line(line);
}

// TCITEMW/A x64: mask@0 state@4 stateMask@8 pszText@16 cchTextMax@24
// iImage@28 lParam@32. HDITEMW/A x64: mask@0 cxy@4 pszText@8 hbm@16
// cchTextMax@24 fmt@28 lParam@32 iImage@40 iOrder@44.
i64 item_insert(control& c, int idx, const u8* p, bool header, bool wide) {
  if (!p) return -1;
  if (idx < 0) idx = 0;
  if (idx > c.item_count) idx = c.item_count;
  if (c.item_count >= 64) return -1;
  for (int i = c.item_count; i > idx; --i) c.items[i] = c.items[i - 1];
  item& it = c.items[idx];
  memset(&it, 0, sizeof(it));
  const u32 mask = *(const u32*)p;
  if (header) {
    if (mask & 0x0001u) it.cxy = *(const i32*)(p + 4);          // HDI_WIDTH
    if ((mask & 0x0002u) && *(void* const*)(p + 8)) {           // HDI_TEXT
      if (wide) copy_u16(it.text, 48, *(const u16* const*)(p + 8));
      else copy_a(it.text, 48, *(const char* const*)(p + 8));
    }
    if (mask & 0x0004u) it.fmt = *(const u32*)(p + 28);         // HDI_FORMAT
    if (mask & 0x0008u) it.lparam = *(const i64*)(p + 32);      // HDI_LPARAM
    if (mask & 0x0020u) it.image = *(const i32*)(p + 40);       // HDI_IMAGE
  } else {
    if ((mask & 0x0001u) && *(void* const*)(p + 16)) {          // TCIF_TEXT
      if (wide) copy_u16(it.text, 48, *(const u16* const*)(p + 16));
      else copy_a(it.text, 48, *(const char* const*)(p + 16));
    }
    if (mask & 0x0002u) it.image = *(const i32*)(p + 28);       // TCIF_IMAGE
    if (mask & 0x0008u) it.lparam = *(const i64*)(p + 32);      // TCIF_PARAM
    if (mask & 0x0010u) it.state = *(const u32*)(p + 4);        // TCIF_STATE
  }
  ++c.item_count;
  if (c.kind == K_TAB && c.cursel < 0) c.cursel = 0;
  else if (c.kind == K_TAB && idx <= c.cursel) ++c.cursel;
  return idx;
}

i64 item_get(control& c, int idx, u8* p, bool header, bool wide) {
  if (!p || idx < 0 || idx >= c.item_count) return 0;
  const item& it = c.items[idx];
  const u32 mask = *(const u32*)p;
  if (header) {
    if (mask & 0x0001u) *(i32*)(p + 4) = it.cxy;
    if ((mask & 0x0002u) && *(void**)(p + 8)) {
      const int cap = *(const i32*)(p + 24);
      if (wide) write_u16(it.text, *(u16**)(p + 8), cap);
      else write_a(it.text, *(char**)(p + 8), cap);
    }
    if (mask & 0x0004u) *(u32*)(p + 28) = it.fmt;
    if (mask & 0x0008u) *(i64*)(p + 32) = it.lparam;
    if (mask & 0x0020u) *(i32*)(p + 40) = it.image;
  } else {
    if ((mask & 0x0001u) && *(void**)(p + 16)) {
      const int cap = *(const i32*)(p + 24);
      if (wide) write_u16(it.text, *(u16**)(p + 16), cap);
      else write_a(it.text, *(char**)(p + 16), cap);
    }
    if (mask & 0x0002u) *(i32*)(p + 28) = it.image;
    if (mask & 0x0008u) *(i64*)(p + 32) = it.lparam;
    if (mask & 0x0010u) *(u32*)(p + 4) = it.state;
  }
  return 1;
}

i64 item_delete(control& c, int idx) {
  if (idx < 0 || idx >= c.item_count) return 0;
  for (int i = idx; i + 1 < c.item_count; ++i) c.items[i] = c.items[i + 1];
  --c.item_count;
  if (c.kind == K_TAB) {
    if (c.item_count == 0) c.cursel = -1;
    else if (idx < c.cursel) --c.cursel;
    else if (c.cursel >= c.item_count) c.cursel = c.item_count - 1;
  }
  return 1;
}


extern "C++" {  // slice 4b: C++ types inside the extern C ctl namespace
// ---- R9 slice 4b: SysListView32 + SysTreeView32 real state ---------------
// Items/columns/subitems and tree nodes are stored per window (dynamic,
// no fixed item cap below 1M); every message below reads/writes that
// store. The remainder slice adds real WM_PAINT (report-view header +
// rows into the window DC), geometry from that same layout (item/sub
// rects, hittest), LVN_INSERTITEM/DELETEITEM/DELETEALLITEMS/
// ITEMCHANGED notifications, NM_CUSTOMDRAW + LVS_OWNERDRAWFIXED
// WM_DRAWITEM, and LVN_GETDISPINFOW for callback/owner-data text at
// paint time. String width still returns honest 0 (no font metrics in
// the state model), label edit and drag images return NULL (no edit
// session or image exists), and LVN_ITEMCHANGING veto is parked.
// Sort comparators and header-child creation run OUTSIDE g_mu (deferred
// to the proc epilogue): a guest comparator may SendMessage the control,
// and creating the SysHeader32 child dispatches WM_CREATE back here.

struct notify_rec {
  u8 buf[160];  // NMHDR + payload; hwndFrom/idFrom filled at send time
};
struct defer {
  int type = 0;        // 1 = LVM_SORTITEMS(EX), 2 = TVM_SORTCHILDRENCB
  void* fn = nullptr;
  i64 param = 0;
  u64 node = 0;        // TV parent handle for type 2
  bool ex = false;
  bool need_header = false;
  bool sync_header = false;
  // WM_NOTIFY records queued under g_mu, sent by the epilogue outside
  // it (a parent proc may SendMessage the control back).
  std::vector<notify_rec> notifies;
  u64 notify_target_override = 0;  // RB_SETPARENT
  bool need_cbx_combo = false;     // CBEM_GETCOMBOCONTROL child creation
  bool need_cbx_edit = false;      // CBEM_GETEDITCONTROL child creation
  bool cbx_edit_changed_query = false;
  u64 cbx_edit_hwnd = 0;
  std::basic_string<u16> cbx_selected_text;
  bool ip_set_focus = false;       // IPM_SETFOCUS
};

using ustr = std::basic_string<u16>;
constexpr size_t k_max_text = 8192;
constexpr size_t k_max_lv_items = 1000000;
constexpr size_t k_max_tv_nodes = 1000000;
constexpr int k_max_lv_cols = 256;

ustr read_text(const void* p, bool wide, bool* callback) {
  *callback = false;
  ustr out;
  if (!p) return out;
  if (p == (const void*)-1) {  // LPSTR_TEXTCALLBACK
    *callback = true;
    return out;
  }
  if (wide) {
    const u16* s = (const u16*)p;
    for (size_t i = 0; i < k_max_text && s[i]; ++i) out.push_back(s[i]);
  } else {
    const char* s = (const char*)p;
    for (size_t i = 0; i < k_max_text && s[i]; ++i)
      out.push_back((u16)(u8)s[i]);
  }
  return out;
}
void write_text(const ustr& s, void* dst, int cap, bool wide) {
  if (!dst || cap <= 0) return;
  int i = 0;
  if (wide) {
    u16* d = (u16*)dst;
    for (; i + 1 < cap && i < (int)s.size(); ++i) d[i] = s[(size_t)i];
    d[i] = 0;
  } else {
    char* d = (char*)dst;
    for (; i + 1 < cap && i < (int)s.size(); ++i)
      d[i] = s[(size_t)i] < 128 ? (char)s[(size_t)i] : '?';
    d[i] = 0;
  }
}
u16 fold16(u16 c) {
  return (c >= 'A' && c <= 'Z') ? (u16)(c + 32) : c;
}
int ustr_cmp_ci(const ustr& a, const ustr& b) {
  const size_t n = a.size() < b.size() ? a.size() : b.size();
  for (size_t i = 0; i < n; ++i) {
    const u16 x = fold16(a[i]), y = fold16(b[i]);
    if (x != y) return x < y ? -1 : 1;
  }
  if (a.size() == b.size()) return 0;
  return a.size() < b.size() ? -1 : 1;
}
bool ustr_prefix_ci(const ustr& s, const ustr& prefix) {
  if (prefix.size() > s.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i)
    if (fold16(s[i]) != fold16(prefix[i])) return false;
  return true;
}

// Guest struct field access (x64 layouts verified against mingw commctrl.h)
u32 rd32(const u8* p, int off) { return *(const u32*)(p + off); }
i32 rdi32(const u8* p, int off) { return *(const i32*)(p + off); }
u64 rd64(const u8* p, int off) { return *(const u64*)(p + off); }
i64 rdi64(const u8* p, int off) { return *(const i64*)(p + off); }
void wr32(u8* p, int off, u32 v) { *(u32*)(p + off) = v; }
void wri32(u8* p, int off, i32 v) { *(i32*)(p + off) = v; }
void wr64(u8* p, int off, u64 v) { *(u64*)(p + off) = v; }

// Queue a WM_NOTIFY record (code at NMHDR+16); nullptr past the cap so
// a 1M-item state change cannot flood the parent. Caller holds g_mu.
u8* queue_notify(defer* d, i32 code) {
  if (d->notifies.size() >= 1024) return nullptr;
  d->notifies.push_back(notify_rec{});
  u8* buf = d->notifies.back().buf;
  memset(buf, 0, sizeof(notify_rec));
  wr32(buf, 16, (u32)code);
  return buf;
}
// NMLISTVIEW: hdr@0 iItem@24 iSubItem@28 uNewState@32 uOldState@36
// uChanged@40 ptAction@48 lParam@56.
void queue_lv_notify(defer* d, i32 code, i32 item, i32 sub, u32 new_state,
                     u32 old_state, u32 changed, i64 lparam) {
  u8* buf = queue_notify(d, code);
  if (!buf) return;
  wri32(buf, 24, item);
  wri32(buf, 28, sub);
  wr32(buf, 32, new_state);
  wr32(buf, 36, old_state);
  wr32(buf, 40, changed);
  wr64(buf, 56, (u64)lparam);
}

// ---- ListView state --------------------------------------------------------
// LVITEMW/A x64: mask@0 iItem@4 iSubItem@8 state@12 stateMask@16
// pszText@24 cchTextMax@32 iImage@36 lParam@40 iIndent@48 iGroupId@52.
// LVCOLUMNW/A x64: mask@0 fmt@4 cx@8 pszText@16 cchTextMax@24
// iSubItem@28 iImage@32 iOrder@36 cxMin@40 cxDefault@44 cxIdeal@48.
struct lv_sub {
  ustr text;
  bool text_callback = false;
  i32 image = -2;  // I_IMAGENONE
  u32 state = 0;
};
struct lv_item {
  std::vector<lv_sub> subs;  // subs[0] is the item text/image
  u32 state = 0;
  i64 lparam = 0;
  i32 indent = 0;
  i32 group_id = -1;
  u32 id = 0;  // LVM_MAPINDEXTOID stable id, never reused in this control
  i32 pos_x = 0, pos_y = 0;
  bool has_pos = false;
};
struct lv_col {
  u32 fmt = 0;
  i32 cx = 0;
  ustr text;
  bool text_callback = false;
  i32 subitem = 0;
  i32 image = -2;
  i32 order = 0;
  i32 cx_min = 0, cx_default = 0, cx_ideal = 0;
};
struct lv_state {
  u64 hwnd = 0;
  std::vector<lv_item> items;
  std::vector<lv_col> cols;
  std::vector<i32> col_order;
  u32 bk = 0xFFFFFFFFu;         // CLR_NONE
  u32 text_color = 0;
  u32 text_bk = 0xFFFFFFFFu;    // CLR_NONE
  u64 imagelist[4] = {};        // LVSIL_NORMAL/SMALL/STATE/GROUPHEADER
  u32 callback_mask = 0;
  u32 ex_style = 0;
  i32 hot = -1;
  i32 sel_mark = -1;
  u32 hover = 0xFFFFFFFFu;      // HOVER_DEFAULT
  u64 tooltips = 0;
  u64 header = 0;               // real SysHeader32 child, created on demand
  i32 view = 0;
  i32 selected_col = -1;
  u64 hot_cursor = 0;
  std::vector<i32> work_areas;  // RECTs flattened, max 16
  u32 bkimg_flags = 0;
  u64 bkimg_hbm = 0;
  ustr bkimg_text;
  i32 bkimg_x = 0, bkimg_y = 0;
  u32 outline = 0xFFFFFFFFu;
  u32 insertmark_color = 0xFFFFFFFFu;
  i32 icon_spacing_x = 0, icon_spacing_y = 0;
  u32 next_id = 1;
  u64 generation = 1;  // bumped on mutation; sort aborts if it moves
  bool virtual_mode = false;  // LVS_OWNERDATA
};
std::vector<lv_state> g_lv_states;

lv_state* get_lv_locked(u64 hwnd, u32 style, bool create) {
  for (auto& s : g_lv_states)
    if (s.hwnd == hwnd) return &s;
  if (!create) return nullptr;
  lv_state s;
  s.hwnd = hwnd;
  s.view = (i32)(style & 0x3u);  // LVS_ICON/REPORT/SMALLICON/LIST == LV_VIEW_*
  s.virtual_mode = (style & 0x1000u) != 0;  // LVS_OWNERDATA
  g_lv_states.push_back(std::move(s));
  return &g_lv_states.back();
}

void lv_ensure_sub(lv_item& it, int sub) {
  if ((int)it.subs.size() <= sub) it.subs.resize((size_t)sub + 1);
}

// Apply LVITEM fields (mask-selected) to an item. Caller holds g_mu.
bool lv_apply_item(lv_item& it, const u8* p, bool wide) {
  const u32 mask = rd32(p, 0);
  const i32 sub = rdi32(p, 8);
  if (sub < 0 || sub >= k_max_lv_cols) return false;
  lv_ensure_sub(it, sub);
  if (mask & 0x0001u) {  // LVIF_TEXT
    bool cb = false;
    it.subs[(size_t)sub].text =
        read_text((const void*)(uintptr_t)rd64(p, 24), wide, &cb);
    it.subs[(size_t)sub].text_callback = cb;
  }
  if (mask & 0x0002u) it.subs[(size_t)sub].image = rdi32(p, 36);  // LVIF_IMAGE
  if (mask & 0x0004u) it.lparam = rdi64(p, 40);                   // LVIF_PARAM
  if (mask & 0x0008u) {                                           // LVIF_STATE
    const u32 smask = rd32(p, 16);
    u32& target = (sub == 0) ? it.state : it.subs[(size_t)sub].state;
    target = (target & ~smask) | (rd32(p, 12) & smask);
  }
  if (mask & 0x0010u) it.indent = rdi32(p, 48);      // LVIF_INDENT
  if (mask & 0x0100u) it.group_id = rdi32(p, 52);    // LVIF_GROUPID
  if (mask & 0x10200u)  // LVIF_COLUMNS|LVIF_COLFMT: tile view, parked
    log_line("comctl32: SysListView32 LVIF_COLUMNS/COLFMT (tile view) "
             "unimplemented, item stored without tile columns");
  return true;
}

bool lv_fill_item(const lv_item& it, u8* p, bool wide) {
  const u32 mask = rd32(p, 0);
  const i32 sub = rdi32(p, 8);
  if (sub < 0 || sub >= k_max_lv_cols) return false;
  static const lv_sub k_empty_sub;
  const lv_sub& s =
      sub < (int)it.subs.size() ? it.subs[(size_t)sub] : k_empty_sub;
  if (mask & 0x0001u) {  // LVIF_TEXT
    if (s.text_callback) {
      wr64(p, 24, (u64)-1);  // LPSTR_TEXTCALLBACK round-trips
    } else if (rd64(p, 24)) {
      write_text(s.text, (void*)(uintptr_t)rd64(p, 24), rdi32(p, 32), wide);
    }
  }
  if (mask & 0x0002u) wri32(p, 36, s.image);
  if (mask & 0x0004u) wr64(p, 40, (u64)it.lparam);
  if (mask & 0x0008u) {
    const u32 smask = rd32(p, 16);
    const u32 state = (sub == 0) ? it.state : s.state;
    wr32(p, 12, smask ? (state & smask) : state);
  }
  if (mask & 0x0010u) wri32(p, 48, it.indent);
  if (mask & 0x0100u) wri32(p, 52, it.group_id);
  return true;
}

bool lv_apply_col(lv_col& col, const u8* p, bool wide, int idx) {
  const u32 mask = rd32(p, 0);
  if (mask & 0x0001u) col.fmt = rd32(p, 4);        // LVCF_FMT
  if (mask & 0x0002u) col.cx = rdi32(p, 8);        // LVCF_WIDTH
  if (mask & 0x0004u) {                            // LVCF_TEXT
    bool cb = false;
    col.text = read_text((const void*)(uintptr_t)rd64(p, 16), wide, &cb);
    col.text_callback = cb;
  }
  col.subitem = (mask & 0x0008u) ? rdi32(p, 28) : idx;  // LVCF_SUBITEM
  if (mask & 0x0010u) col.image = rdi32(p, 32);          // LVCF_IMAGE
  if (mask & 0x0040u) col.cx_min = rdi32(p, 40);         // LVCF_MINWIDTH
  if (mask & 0x0080u) col.cx_default = rdi32(p, 44);     // LVCF_DEFAULTWIDTH
  if (mask & 0x0100u) col.cx_ideal = rdi32(p, 48);       // LVCF_IDEALWIDTH
  return true;
}

void lv_fill_col(const lv_col& col, u8* p, bool wide) {
  const u32 mask = rd32(p, 0);
  if (mask & 0x0001u) wr32(p, 4, col.fmt);
  if (mask & 0x0002u) wri32(p, 8, col.cx);
  if ((mask & 0x0004u) && rd64(p, 16)) {
    if (col.text_callback) wr64(p, 16, (u64)-1);
    else write_text(col.text, (void*)(uintptr_t)rd64(p, 16), rdi32(p, 24), wide);
  }
  if (mask & 0x0008u) wri32(p, 28, col.subitem);
  if (mask & 0x0010u) wri32(p, 32, col.image);
  if (mask & 0x0020u) wri32(p, 36, col.order);  // LVCF_ORDER
  if (mask & 0x0040u) wri32(p, 40, col.cx_min);
  if (mask & 0x0080u) wri32(p, 44, col.cx_default);
  if (mask & 0x0100u) wri32(p, 48, col.cx_ideal);
}

// Keep col_order a permutation of [0, cols) and each col.order in sync.
void lv_fix_col_order(lv_state& s) {
  if ((int)s.col_order.size() != (int)s.cols.size()) {
    s.col_order.clear();
    for (int i = 0; i < (int)s.cols.size(); ++i) s.col_order.push_back(i);
  }
  for (int i = 0; i < (int)s.col_order.size(); ++i)
    if (s.col_order[(size_t)i] >= 0 &&
        s.col_order[(size_t)i] < (int)s.cols.size())
      s.cols[(size_t)s.col_order[(size_t)i]].order = i;
}

constexpr i32 k_lv_header_h = 18;
constexpr i32 k_lv_row_h = 16;

bool lv_has_header(u32 style, int view, size_t cols) {
  return view == 1 && cols > 0 && !(style & 0x4000u);  // REPORT, !NOCOLUMNHEADER
}
i32 lv_col_paint_cx(const lv_col& c) { return c.cx > 0 ? c.cx : 80; }

// LVM handler. Caller holds g_mu. Returns handled.
bool lv_handle(u64 hwnd, u32 style, i32 win_cx, i32 win_cy, u32 msg,
               u64 wp, i64 lp, i64* result, defer* d) {
  lv_state& s = *get_lv_locked(hwnd, style, true);
  const int count = (int)s.items.size();
  const u8* p = (const u8*)(uintptr_t)lp;
  u8* pw = (u8*)(uintptr_t)lp;
  auto bump = [&]() { ++s.generation; };
  switch (msg) {
    case 0x1000: *result = (i64)(i32)s.bk; return true;             // GETBKCOLOR
    case 0x1001: {                                                  // SETBKCOLOR
      const u32 prev = s.bk;
      s.bk = (u32)wp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x1002:  // GETIMAGELIST (wp = LVSIL_*)
      *result = wp < 4 ? (i64)s.imagelist[wp] : 0;
      return true;
    case 0x1003: {  // SETIMAGELIST, returns previous
      if (wp >= 4) return true;
      const u64 prev = s.imagelist[wp];
      s.imagelist[wp] = (u64)lp;
      *result = (i64)prev;
      return true;
    }
    case 0x1004: *result = count; return true;  // GETITEMCOUNT
    case 0x1005: case 0x104B: {                 // GETITEMA/W
      if (!p) return true;
      const i32 idx = rdi32(p, 4);
      if (idx < 0 || idx >= count) return true;
      *result = lv_fill_item(s.items[(size_t)idx], pw, msg == 0x104B) ? 1 : 0;
      return true;
    }
    case 0x1006: case 0x104C: {  // SETITEMA/W
      if (!p) return true;
      const i32 idx = rdi32(p, 4);
      if (idx < 0 || idx >= count) return true;
      const u32 old_state = s.items[(size_t)idx].state;
      *result = lv_apply_item(s.items[(size_t)idx], p, msg == 0x104C) ? 1 : 0;
      if (*result) {
        bump();
        const u32 new_state = s.items[(size_t)idx].state;
        if ((rd32(p, 0) & 0x0008u) && rdi32(p, 8) == 0 &&
            new_state != old_state)
          queue_lv_notify(d, -101, idx, 0, new_state, old_state, 0x0008u,
                          s.items[(size_t)idx].lparam);  // LVN_ITEMCHANGED
      }
      return true;
    }
    case 0x1007: case 0x104D: {  // INSERTITEMA/W
      if (!p || rdi32(p, 8) != 0) { *result = -1; return true; }
      if (s.items.size() >= k_max_lv_items) {
        log_line("comctl32: SysListView32 item cap reached -> -1");
        *result = -1;
        return true;
      }
      i32 idx = rdi32(p, 4);
      if (idx < 0) idx = 0;
      if (idx > count) idx = count;
      lv_item it;
      it.id = s.next_id++;
      lv_ensure_sub(it, 0);
      if (!lv_apply_item(it, p, msg == 0x104D)) { *result = -1; return true; }
      s.items.insert(s.items.begin() + idx, std::move(it));
      if (s.hot >= idx) ++s.hot;
      if (s.sel_mark >= idx) ++s.sel_mark;
      bump();
      queue_lv_notify(d, -102, idx, 0, s.items[(size_t)idx].state, 0, 0,
                      s.items[(size_t)idx].lparam);  // LVN_INSERTITEM
      *result = idx;
      return true;
    }
    case 0x1008: {  // DELETEITEM
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count) return true;
      queue_lv_notify(d, -103, idx, 0, 0, s.items[(size_t)idx].state, 0,
                      s.items[(size_t)idx].lparam);  // LVN_DELETEITEM
      s.items.erase(s.items.begin() + idx);
      if (s.hot == idx) s.hot = -1;
      else if (s.hot > idx) --s.hot;
      if (s.sel_mark == idx) s.sel_mark = -1;
      else if (s.sel_mark > idx) --s.sel_mark;
      bump();
      *result = 1;
      return true;
    }
    case 0x1009:  // DELETEALLITEMS
      if (count > 0)
        queue_lv_notify(d, -104, -1, 0, 0, 0, 0, 0);  // LVN_DELETEALLITEMS
      s.items.clear();
      s.hot = -1;
      s.sel_mark = -1;
      bump();
      *result = 1;
      return true;
    case 0x100A: *result = s.callback_mask; return true;  // GETCALLBACKMASK
    case 0x100B: s.callback_mask = (u32)wp; *result = 1; return true;
    case 0x100C: {  // GETNEXTITEM (wp = start, lp = LVNI_* flags)
      const u32 flags = (u32)lp;
      if (flags & 0x0C00u) { *result = -1; return true; }  // LEFT/RIGHT: no geometry
      const bool prev = (flags & 0x0020u) || (flags & 0x0100u);  // PREVIOUS|ABOVE
      const u32 want = flags & 0x000Fu;  // FOCUSED|SELECTED|CUT|DROPHILITED
      i32 i = (i32)wp;
      for (;;) {
        i += prev ? -1 : 1;
        if (i < 0 || i >= count) { *result = -1; return true; }
        if (!want || (s.items[(size_t)i].state & want) == want) {
          *result = i;
          return true;
        }
      }
    }
    case 0x100D: case 0x1053: {  // FINDITEMA/W (wp = start, lp = LVFINDINFO*)
      *result = -1;
      if (!p) return true;
      const u32 flags = rd32(p, 0);
      bool cb = false;
      const ustr needle =
          (flags & 0x0002u)  // LVFI_STRING
              ? read_text((const void*)(uintptr_t)rd64(p, 8), msg == 0x1053, &cb)
              : ustr();
      const i32 start = (i32)wp;
      for (int pass = 0; pass < 2; ++pass) {
        const int lo = pass == 0 ? start + 1 : 0;
        const int hi = pass == 0 ? count : start + 1;
        if (pass == 1 && !(flags & 0x0020u)) break;  // LVFI_WRAP
        for (int i = lo; i < hi && i < count; ++i) {
          if (i < 0) continue;
          const lv_item& it = s.items[(size_t)i];
          bool ok = true;
          if (flags & 0x0001u) ok = ok && it.lparam == rdi64(p, 16);  // PARAM
          if (flags & 0x0002u) {
            static const ustr k_no_text;
            const ustr& text = it.subs.empty() ? k_no_text : it.subs[0].text;
            ok = ok && ((flags & 0x0008u)  // LVFI_PARTIAL
                            ? ustr_prefix_ci(text, needle)
                            : ustr_cmp_ci(text, needle) == 0);
          }
          if (ok && (flags & 0x0003u)) { *result = i; return true; }
        }
      }
      return true;
    }
    case 0x100E: case 0x1038: {  // GETITEMRECT/GETSUBITEMRECT
      // Same layout paint uses: header row, then 16px rows; columns in
      // display order. rect.left = LVIR_* code; for subitems rect.top
      // carries the subitem index on entry.
      const i32 idx = (i32)wp;
      if (!pw || idx < 0 || idx >= count) {
        if (pw) memset(pw, 0, 16);
        return true;  // FALSE
      }
      const i32 code = rdi32(p, 0);
      const i32 sub = msg == 0x1038 ? rdi32(p, 4) : 0;
      const i32 header_h =
          lv_has_header(style, s.view, s.cols.size()) ? k_lv_header_h : 0;
      const i32 y = header_h + idx * k_lv_row_h;
      i32 x = 0, cx = win_cx;
      if (s.view == 1 && !s.cols.empty()) {
        lv_fix_col_order(s);
        i32 total = 0;
        for (i32 ci : s.col_order) {
          if (ci == sub) x = total;
          total += lv_col_paint_cx(s.cols[(size_t)ci]);
        }
        cx = msg == 0x1038
                 ? (sub >= 0 && sub < (int)s.cols.size()
                        ? lv_col_paint_cx(s.cols[(size_t)sub])
                        : 0)
                 : total;
        if (msg == 0x100E) x = 0;
      }
      if (code == 1) cx = 16;             // LVIR_ICON
      else if (code == 2 || code == 3) {  // LVIR_LABEL/SELECTBOUNDS
        if (msg == 0x100E && s.view == 1 && !s.cols.empty()) {
          x = 16;
          cx = lv_col_paint_cx(s.cols[0]) - 16;
          if (cx < 0) cx = 0;
        }
      }
      wri32(pw, 0, x);
      wri32(pw, 4, y);
      wri32(pw, 8, x + cx);
      wri32(pw, 12, y + k_lv_row_h);
      *result = 1;
      return true;
    }
    case 0x100F: {  // SETITEMPOSITION (lp = MAKELPARAM(x,y))
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count) return true;
      s.items[(size_t)idx].pos_x = (i32)(i16)(lp & 0xFFFF);
      s.items[(size_t)idx].pos_y = (i32)(i16)((lp >> 16) & 0xFFFF);
      s.items[(size_t)idx].has_pos = true;
      bump();
      *result = 1;
      return true;
    }
    case 0x1031: {  // SETITEMPOSITION32 (lp = POINT*)
      const i32 idx = (i32)wp;
      if (!p || idx < 0 || idx >= count) return true;
      s.items[(size_t)idx].pos_x = rdi32(p, 0);
      s.items[(size_t)idx].pos_y = rdi32(p, 4);
      s.items[(size_t)idx].has_pos = true;
      bump();
      *result = 1;
      return true;
    }
    case 0x1010: {  // GETITEMPOSITION (lp = POINT*)
      const i32 idx = (i32)wp;
      if (!pw || idx < 0 || idx >= count) return true;
      const lv_item& it = s.items[(size_t)idx];
      wri32(pw, 0, it.has_pos ? it.pos_x : 0);
      wri32(pw, 4, it.has_pos ? it.pos_y : 0);
      *result = it.has_pos ? 1 : 0;  // auto layout position does not exist
      return true;
    }
    case 0x1011: case 0x1057:  // GETSTRINGWIDTHA/W: no font metrics
      log_unhandled(K_LISTVIEW, msg);
      return true;
    case 0x1012: case 0x1039: {  // HITTEST/SUBITEMHITTEST (paint layout)
      *result = -1;
      if (!pw) return true;
      const i32 x = rdi32(p, 0), y = rdi32(p, 4);
      const i32 header_h =
          lv_has_header(style, s.view, s.cols.size()) ? k_lv_header_h : 0;
      wr32(pw, 8, 0x0001u);  // LVHT_NOWHERE
      wri32(pw, 12, -1);
      wri32(pw, 16, -1);
      if (x < 0 || y < header_h) return true;
      const i32 idx = (y - header_h) / k_lv_row_h;
      if (idx >= count) return true;
      i32 sub = 0;
      if (s.view == 1 && !s.cols.empty()) {
        lv_fix_col_order(s);
        i32 total = 0;
        sub = -1;
        for (i32 ci : s.col_order) {
          const i32 w = lv_col_paint_cx(s.cols[(size_t)ci]);
          if (x >= total && x < total + w) { sub = ci; break; }
          total += w;
        }
        if (sub < 0) return true;  // right of the last column
      } else if (win_cx > 0 && x >= win_cx) {
        return true;
      }
      wr32(pw, 8, 0x0004u);  // LVHT_ONITEMLABEL
      wri32(pw, 12, idx);
      wri32(pw, 16, sub);
      *result = idx;
      return true;
    }
    case 0x1013:  // ENSUREVISIBLE: exists = visible in the state model
      *result = ((i32)wp >= 0 && (i32)wp < count) ? 1 : 0;
      return true;
    case 0x1014:  // SCROLL: no viewport to scroll
      log_unhandled(K_LISTVIEW, msg);
      return true;
    case 0x1015: case 0x1016: case 0x102A:  // REDRAWITEMS/ARRANGE/UPDATE
      *result = 1;  // accepted no-op: nothing is drawn either way
      return true;
    case 0x1017: case 0x1076:  // EDITLABELA/W: no edit session exists
      log_unhandled(K_LISTVIEW, msg);
      return true;  // NULL edit control
    case 0x1018: return true;  // GETEDITCONTROL: NULL, none exists
    case 0x1019: case 0x105F: {  // GETCOLUMNA/W (wp = column)
      if (!p || (i32)wp < 0 || (i32)wp >= (int)s.cols.size()) return true;
      lv_fill_col(s.cols[(size_t)wp], pw, msg == 0x105F);
      *result = 1;
      return true;
    }
    case 0x101A: case 0x1060: {  // SETCOLUMNA/W
      if (!p || (i32)wp < 0 || (i32)wp >= (int)s.cols.size()) return true;
      lv_col& col = s.cols[(size_t)wp];
      const u32 mask = rd32(p, 0);
      lv_apply_col(col, p, msg == 0x1060, (i32)wp);
      if (mask & 0x0020u) {  // LVCF_ORDER: move in the order array
        const i32 want = rdi32(p, 36);
        lv_fix_col_order(s);
        for (int i = 0; i < (int)s.col_order.size(); ++i) {
          if (s.col_order[(size_t)i] != (i32)wp) continue;
          s.col_order.erase(s.col_order.begin() + i);
          i32 at = want < 0 ? 0 : want;
          if (at > (int)s.col_order.size()) at = (int)s.col_order.size();
          s.col_order.insert(s.col_order.begin() + at, (i32)wp);
          break;
        }
        lv_fix_col_order(s);
      }
      bump();
      if (s.header) d->sync_header = true;
      *result = 1;
      return true;
    }
    case 0x101B: case 0x1061: {  // INSERTCOLUMNA/W (wp = index)
      if (!p || (int)s.cols.size() >= k_max_lv_cols) { *result = -1; return true; }
      i32 idx = (i32)wp;
      if (idx < 0) idx = 0;
      if (idx > (int)s.cols.size()) idx = (int)s.cols.size();
      lv_col col;
      lv_apply_col(col, p, msg == 0x1061, idx);
      s.cols.insert(s.cols.begin() + idx, std::move(col));
      for (auto& o : s.col_order)
        if (o >= idx) ++o;
      s.col_order.insert(s.col_order.begin() + idx, idx);
      lv_fix_col_order(s);
      bump();
      if (s.header) d->sync_header = true;
      *result = idx;
      return true;
    }
    case 0x101C: {  // DELETECOLUMN
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= (int)s.cols.size()) return true;
      s.cols.erase(s.cols.begin() + idx);
      for (auto& it : s.items)
        if (idx < (int)it.subs.size())
          it.subs.erase(it.subs.begin() + idx);
      std::vector<i32> order;
      for (i32 o : s.col_order) {
        if (o == idx) continue;
        order.push_back(o > idx ? o - 1 : o);
      }
      s.col_order = std::move(order);
      lv_fix_col_order(s);
      bump();
      if (s.header) d->sync_header = true;
      *result = 1;
      return true;
    }
    case 0x101D: {  // GETCOLUMNWIDTH
      if ((i32)wp < 0 || (i32)wp >= (int)s.cols.size()) return true;
      const i32 cx = s.cols[(size_t)wp].cx;
      *result = cx >= 0 ? cx : 0;  // -1/-2 autosize has no metrics to compute
      return true;
    }
    case 0x101E: {  // SETCOLUMNWIDTH (lp = cx, -1/-2 autosize stored as-is)
      if ((i32)wp < 0 || (i32)wp >= (int)s.cols.size()) return true;
      s.cols[(size_t)wp].cx = (i32)lp;
      bump();
      if (s.header) d->sync_header = true;
      *result = 1;
      return true;
    }
    case 0x101F:  // GETHEADER: real SysHeader32 child, created outside lock
      if (s.header) *result = (i64)s.header;
      else d->need_header = true;
      return true;
    case 0x1021: return true;  // CREATEDRAGIMAGE: NULL, no image exists
    case 0x1022: {  // GETVIEWRECT: bounding rect of header + rows
      if (!pw) return true;
      const i32 header_h =
          lv_has_header(style, s.view, s.cols.size()) ? k_lv_header_h : 0;
      wri32(pw, 0, 0);
      wri32(pw, 4, 0);
      wri32(pw, 8, win_cx);
      wri32(pw, 12, header_h + count * k_lv_row_h);
      *result = 1;
      return true;
    }
    case 0x1023: *result = (i64)(i32)s.text_color; return true;
    case 0x1024: s.text_color = (u32)wp; *result = 1; return true;
    case 0x1025: *result = (i64)(i32)s.text_bk; return true;
    case 0x1026: s.text_bk = (u32)wp; *result = 1; return true;
    case 0x1027: *result = 0; return true;        // GETTOPINDEX: never scrolled
    case 0x1028: {  // GETCOUNTPERPAGE from the paint layout
      const i32 header_h =
          lv_has_header(style, s.view, s.cols.size()) ? k_lv_header_h : 0;
      *result = win_cy > header_h ? (win_cy - header_h) / k_lv_row_h : count;
      if (*result < 1 && count > 0) *result = 1;
      return true;
    }
    case 0x1029:                                  // GETORIGIN
      if (pw) { wri32(pw, 0, 0); wri32(pw, 4, 0); }
      *result = 1;
      return true;
    case 0x102B: {  // SETITEMSTATE (wp = index or -1 all, lp = LVITEM*)
      if (!p) return true;
      const u32 smask = rd32(p, 16);
      const u32 state = rd32(p, 12);
      const i32 idx = (i32)wp;
      if (idx == -1) {
        for (int i = 0; i < count; ++i) {
          lv_item& it = s.items[(size_t)i];
          const u32 old_state = it.state;
          it.state = (it.state & ~smask) | (state & smask);
          if (it.state != old_state)
            queue_lv_notify(d, -101, i, 0, it.state, old_state, 0x0008u,
                            it.lparam);  // LVN_ITEMCHANGED
        }
        bump();
        *result = 1;
      } else if (idx >= 0 && idx < count) {
        lv_item& it = s.items[(size_t)idx];
        const u32 old_state = it.state;
        it.state = (it.state & ~smask) | (state & smask);
        bump();
        if (it.state != old_state)
          queue_lv_notify(d, -101, idx, 0, it.state, old_state, 0x0008u,
                          it.lparam);  // LVN_ITEMCHANGED
        *result = 1;
      }
      return true;
    }
    case 0x102C: {  // GETITEMSTATE (wp = index, lp = mask)
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count) return true;
      *result = s.items[(size_t)idx].state & (u32)lp;
      return true;
    }
    case 0x102D: case 0x1073: {  // GETITEMTEXTA/W (wp = index)
      if (!p || (i32)wp < 0 || (i32)wp >= count) return true;
      u8 buf[88];
      memset(buf, 0, sizeof(buf));
      wr32(buf, 0, 0x0001u);              // LVIF_TEXT
      wri32(buf, 8, rdi32(p, 8));         // iSubItem
      wr64(buf, 24, rd64(p, 24));         // pszText
      wri32(buf, 32, rdi32(p, 32));       // cchTextMax
      lv_fill_item(s.items[(size_t)wp], buf, msg == 0x1073);
      // Return value is the text length copied.
      const i32 sub = rdi32(p, 8);
      if (sub >= 0 && sub < (int)s.items[(size_t)wp].subs.size() &&
          !s.items[(size_t)wp].subs[(size_t)sub].text_callback) {
        const size_t len = s.items[(size_t)wp].subs[(size_t)sub].text.size();
        const i32 cap = rdi32(p, 32);
        *result = cap > 0 && (i64)len >= cap ? cap - 1 : (i64)len;
      }
      return true;
    }
    case 0x102E: case 0x1074: {  // SETITEMTEXTA/W (wp = index)
      if (!p || (i32)wp < 0 || (i32)wp >= count) return true;
      u8 buf[88];
      memset(buf, 0, sizeof(buf));
      wr32(buf, 0, 0x0001u);
      wri32(buf, 8, rdi32(p, 8));
      wr64(buf, 24, rd64(p, 24));
      *result = lv_apply_item(s.items[(size_t)wp], buf, msg == 0x1074) ? 1 : 0;
      if (*result) bump();
      return true;
    }
    case 0x102F: {  // SETITEMCOUNT
      if (!s.virtual_mode) {
        *result = 1;  // allocation hint only; count is the real item count
        return true;
      }
      const i32 want = (i32)wp;
      if (want < 0 || (size_t)want > k_max_lv_items) return true;
      while ((int)s.items.size() < want) {
        lv_item it;
        it.id = s.next_id++;
        lv_ensure_sub(it, 0);
        s.items.push_back(std::move(it));
      }
      if ((int)s.items.size() > want) s.items.resize((size_t)want);
      log_line("comctl32: SysListView32 LVS_OWNERDATA count set; item text "
               "is owner-supplied via LVN_GETDISPINFOW at paint time, "
               "state/selection stored here");
      bump();
      *result = 1;
      return true;
    }
    case 0x1030: case 0x1051: {  // SORTITEMS / SORTITEMSEX: guest comparator
      if (!lp) return true;
      d->type = 1;
      d->fn = (void*)(uintptr_t)lp;
      d->param = (i64)wp;
      d->ex = msg == 0x1051;
      return true;  // result set by lv_sort outside the lock
    }
    case 0x1032: {  // GETSELECTEDCOUNT
      int n = 0;
      for (const auto& it : s.items)
        if (it.state & 0x0002u) ++n;  // LVIS_SELECTED
      *result = n;
      return true;
    }
    case 0x1033: return true;  // GETITEMSPACING: 0, no geometry
    case 0x1034: case 0x1075:  // GETISEARCHSTRINGA/W: no search string
      if (pw) pw[0] = 0;
      return true;
    case 0x1035: {  // SETICONSPACING, returns previous packed
      *result = (i64)(u32)((u16)s.icon_spacing_x |
                           ((u32)(u16)s.icon_spacing_y << 16));
      s.icon_spacing_x = (i32)(i16)(lp & 0xFFFF);
      s.icon_spacing_y = (i32)(i16)((lp >> 16) & 0xFFFF);
      return true;
    }
    case 0x1036: {  // SETEXTENDEDLISTVIEWSTYLE (wp = mask, lp = style)
      const u32 prev = s.ex_style;
      const u32 mask = wp ? (u32)wp : 0xFFFFFFFFu;
      s.ex_style = (s.ex_style & ~mask) | ((u32)lp & mask);
      *result = prev;
      return true;
    }
    case 0x1037: *result = s.ex_style; return true;
    case 0x103A: {  // SETCOLUMNORDERARRAY (wp = count, lp = int*)
      const i32 n = (i32)wp;
      if (!p || n != (int)s.cols.size()) return true;
      std::vector<i32> order;
      std::vector<int> seen(s.cols.size(), 0);
      for (i32 i = 0; i < n; ++i) {
        const i32 o = rdi32(p, i * 4);
        if (o < 0 || o >= n || seen[(size_t)o]) return true;  // not a permutation
        seen[(size_t)o] = 1;
        order.push_back(o);
      }
      s.col_order = std::move(order);
      lv_fix_col_order(s);
      bump();
      *result = 1;
      return true;
    }
    case 0x103B: {  // GETCOLUMNORDERARRAY
      const i32 n = (i32)wp;
      if (!pw || n < 0) return true;
      lv_fix_col_order(s);
      for (i32 i = 0; i < n && i < (int)s.col_order.size(); ++i)
        wri32(pw, i * 4, s.col_order[(size_t)i]);
      *result = 1;
      return true;
    }
    case 0x103C: {  // SETHOTITEM, returns previous
      const i32 prev = s.hot;
      const i32 idx = (i32)wp;
      s.hot = (idx >= -1 && idx < count) ? idx : prev;
      *result = prev;
      return true;
    }
    case 0x103D: *result = s.hot; return true;  // GETHOTITEM
    case 0x103E: {                              // SETHOTCURSOR
      const u64 prev = s.hot_cursor;
      s.hot_cursor = wp;
      *result = (i64)prev;
      return true;
    }
    case 0x103F: *result = (i64)s.hot_cursor; return true;
    case 0x1040:  // APPROXIMATEVIEWRECT: no geometry
      if (pw) memset(pw, 0, 16);
      log_unhandled(K_LISTVIEW, msg);
      return true;
    case 0x1041: {  // SETWORKAREAS (wp = count, lp = RECT*)
      const i32 n = (i32)wp;
      if (!p || n < 0 || n > 16) return true;
      s.work_areas.clear();
      for (i32 i = 0; i < n * 4; ++i) s.work_areas.push_back(rdi32(p, i * 4));
      *result = 1;
      return true;
    }
    case 0x1047: {  // SETHOVERTIME, returns previous
      const u32 prev = s.hover;
      s.hover = (u32)wp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x1048: *result = (i64)(i32)s.hover; return true;  // GETHOVERTIME
    case 0x1046: {  // GETWORKAREAS
      const i32 n = (i32)wp;
      if (!pw || n < 0) return true;
      const int have = (int)s.work_areas.size() / 4;
      for (i32 i = 0; i < n && i < have; ++i)
        for (int j = 0; j < 4; ++j)
          wri32(pw, (i * 4 + j) * 4, s.work_areas[(size_t)(i * 4 + j)]);
      *result = 1;
      return true;
    }
    case 0x1049: {  // GETNUMBEROFWORKAREAS (lp = UINT*)
      if (pw) wr32(pw, 0, (u32)(s.work_areas.size() / 4));
      *result = 1;
      return true;
    }
    case 0x1042: *result = s.sel_mark; return true;  // GETSELECTIONMARK
    case 0x1043: {                                   // SETSELECTIONMARK
      const i32 prev = s.sel_mark;
      const i32 idx = (i32)wp;
      s.sel_mark = (idx >= -1 && idx < count) ? idx : prev;
      *result = prev;
      return true;
    }
    case 0x104A: {  // SETTOOLTIPS, returns previous
      const u64 prev = s.tooltips;
      s.tooltips = wp;
      *result = (i64)prev;
      return true;
    }
    case 0x104E: *result = (i64)s.tooltips; return true;  // GETTOOLTIPS
    case 0x1044: case 0x108A: {  // SETBKIMAGEA/W (LVBKIMAGE x64 below)
      if (!p) return true;
      // ulFlags@0 hbm@8 pszImage@16 cchImageMax@24 xOffsetPercent@28
      // yOffsetPercent@32
      s.bkimg_flags = rd32(p, 0);
      s.bkimg_hbm = rd64(p, 8);
      bool cb = false;
      s.bkimg_text = read_text((const void*)(uintptr_t)rd64(p, 16),
                               msg == 0x108A, &cb);
      s.bkimg_x = rdi32(p, 28);
      s.bkimg_y = rdi32(p, 32);
      *result = 1;
      return true;
    }
    case 0x1045: case 0x108B: {  // GETBKIMAGEA/W
      if (!pw) return true;
      wr32(pw, 0, s.bkimg_flags);
      wr64(pw, 8, s.bkimg_hbm);
      if (rd64(p, 16))
        write_text(s.bkimg_text, (void*)(uintptr_t)rd64(p, 16), rdi32(p, 24),
                   msg == 0x108B);
      wri32(pw, 28, s.bkimg_x);
      wri32(pw, 32, s.bkimg_y);
      *result = 1;
      return true;
    }
    case 0x108C: s.selected_col = (i32)wp; return true;  // SETSELECTEDCOLUMN
    case 0x10AE: *result = s.selected_col; return true;  // GETSELECTEDCOLUMN
    case 0x108E: {                                       // SETVIEW
      if ((i32)wp < 0 || (i32)wp > 4) { *result = -1; return true; }
      s.view = (i32)wp;
      *result = 1;
      return true;
    }
    case 0x108F: *result = s.view; return true;  // GETVIEW
    case 0x1098: *result = 0; return true;       // GETGROUPCOUNT: none stored
    case 0x109D: {                               // ENABLEGROUPVIEW
      *result = wp ? -1 : 0;  // enabling groups is parked, disabling is real
      if (wp) log_unhandled(K_LISTVIEW, msg);
      return true;
    }
    case 0x10A1: return true;  // HASGROUP: FALSE, no groups exist
    case 0x10AF: return true;  // ISGROUPVIEWENABLED: FALSE
    case 0x10AA: case 0x10AB: {  // SET/GETINSERTMARKCOLOR
      if (msg == 0x10AA) {
        const u32 prev = s.insertmark_color;
        s.insertmark_color = (u32)wp;
        *result = (i64)(i32)prev;
      } else {
        *result = (i64)(i32)s.insertmark_color;
      }
      return true;
    }
    case 0x10B1: case 0x10B0: {  // SET/GETOUTLINECOLOR
      if (msg == 0x10B1) {
        const u32 prev = s.outline;
        s.outline = (u32)wp;
        *result = (i64)(i32)prev;
      } else {
        *result = (i64)(i32)s.outline;
      }
      return true;
    }
    case 0x10B4: {  // MAPINDEXTOID
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count) { *result = -1; return true; }
      *result = s.items[(size_t)idx].id;
      return true;
    }
    case 0x10B5: {  // MAPIDTOINDEX
      *result = -1;
      for (int i = 0; i < count; ++i)
        if (s.items[(size_t)i].id == (u32)wp) { *result = i; break; }
      return true;
    }
    case 0x10B6:  // ISITEMVISIBLE: all items visible in the state model
      *result = ((i32)wp >= 0 && (i32)wp < count) ? 1 : 0;
      return true;
    default:
      return false;  // groups/tile/insertmark/etc: named by log_unhandled
  }
}

typedef int (TRT_GUEST_ABI * lv_compare_fn)(i64, i64, i64);

// LVM_SORTITEMS(EX) outside g_mu: snapshot, guest comparator, replace
// only if nothing mutated the control during the callbacks.
i64 lv_sort(u64 hwnd, void* fn, i64 param, bool ex) {
  std::vector<lv_item> items;
  u64 generation = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    lv_state* s = get_lv_locked(hwnd, 0, false);
    if (!s) return 0;
    items = s->items;
    generation = s->generation;
  }
  std::vector<size_t> order(items.size());
  for (size_t i = 0; i < order.size(); ++i) order[i] = i;
  auto* cmp = (lv_compare_fn)fn;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    const i64 x = ex ? (i64)a : items[a].lparam;
    const i64 y = ex ? (i64)b : items[b].lparam;
    return cmp(x, y, param) < 0;
  });
  std::lock_guard<std::mutex> lk(g_mu);
  lv_state* s = get_lv_locked(hwnd, 0, false);
  if (!s || s->generation != generation || s->items.size() != items.size()) {
    log_line("comctl32: SysListView32 sort aborted, control mutated "
             "during comparator callbacks");
    return 0;
  }
  std::vector<lv_item> sorted;
  sorted.reserve(items.size());
  for (size_t i : order) sorted.push_back(std::move(items[i]));
  s->items = std::move(sorted);
  ++s->generation;
  return 1;
}

// Push LV columns into the header child (HDM_*), outside g_mu. Direct
// header edits by the guest are not pulled back (parked drift, named in
// the log on first sync).
void lv_sync_header(u64 hwnd) {
  std::vector<lv_col> cols;
  u64 header = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    lv_state* s = get_lv_locked(hwnd, 0, false);
    if (!s || !s->header) return;
    cols = s->cols;
    header = s->header;
  }
  void* hh = (void*)(uintptr_t)header;
  i64 n = trt_SendMessageW(hh, 0x1200, 0, 0);  // HDM_GETITEMCOUNT
  while (n-- > 0) trt_SendMessageW(hh, 0x1202, 0, 0);  // HDM_DELETEITEM 0
  for (int i = 0; i < (int)cols.size(); ++i) {
    // HDITEMW x64: mask@0 cxy@4 pszText@8 hbm@16 cchTextMax@24 fmt@28
    // lParam@32 iImage@40 iOrder@44
    u8 buf[56];
    memset(buf, 0, sizeof(buf));
    u16 text[256] = {};
    write_text(cols[(size_t)i].text, text, 256, true);
    wr32(buf, 0, 0x0001u | 0x0002u | 0x0004u | 0x0020u);  // WIDTH|TEXT|FORMAT|IMAGE
    wri32(buf, 4, cols[(size_t)i].cx >= 0 ? cols[(size_t)i].cx : 0);
    wr64(buf, 8, (u64)(uintptr_t)text);
    wri32(buf, 24, 256);
    wr32(buf, 28, (cols[(size_t)i].fmt & 0x3u) | 0x4000u |
                      (cols[(size_t)i].fmt & 0x800u));  // HDF_STRING|HDF_IMAGE
    wri32(buf, 40, cols[(size_t)i].image);
    trt_SendMessageW(hh, 0x120A, (u64)i, (i64)(uintptr_t)buf);  // INSERTITEMW
  }
}

// LVM_GETHEADER outside g_mu: create the real SysHeader32 child once.
i64 lv_ensure_header(u64 hwnd) {
  {
    std::lock_guard<std::mutex> lk(g_mu);
    lv_state* s = get_lv_locked(hwnd, 0, false);
    if (!s) return 0;
    if (s->header) return (i64)s->header;
  }
  u16 wcls[32] = {};
  copy_a(wcls, 32, "SysHeader32");
  void* hh = trt_CreateWindowExW(0, wcls, nullptr, 0x50000000u, 0, 0, 0, 0,
                                 (void*)(uintptr_t)hwnd, nullptr, nullptr,
                                 nullptr);
  if (!hh) {
    log_line("comctl32: SysListView32 header child creation failed -> NULL");
    return 0;
  }
  u64 existing = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    lv_state* s = get_lv_locked(hwnd, 0, false);
    if (s && !s->header) {
      s->header = (u64)(uintptr_t)hh;
      existing = s->header;
    } else if (s) {
      existing = s->header;
    }
  }
  if (existing != (u64)(uintptr_t)hh) {
    trt_DestroyWindow(hh);  // lost a race or the listview died meanwhile
    return (i64)existing;
  }
  log_line("comctl32: SysListView32 header child created; columns sync "
           "listview->header, direct header edits are not pulled back");
  lv_sync_header(hwnd);
  return (i64)(uintptr_t)hh;
}


// ---- TreeView state --------------------------------------------------------
// TVITEMW/A x64: mask@0 hItem@8 state@16 stateMask@20 pszText@24
// cchTextMax@32 iImage@36 iSelectedImage@40 cChildren@44 lParam@48
// (TVITEMEX adds iIntegral@56 uStateEx@60 hwnd@64 iExpandedImage@72).
// TVINSERTSTRUCTW/A x64: hParent@0 hInsertAfter@8 item@16.
// HTREEITEM handles are opaque, monotonic, never reused (global counter),
// so a stale handle fails lookup instead of aliasing a new node.
// Sibling order is an explicit order key per node; traversal is DFS in
// sibling order, visibility respects TVIS_EXPANDED on ancestors.
struct tv_node {
  u64 id = 0;
  u64 parent = 0;  // 0 = root level
  i64 order = 0;   // sibling order key
  ustr text;
  bool text_callback = false;
  u32 state = 0;
  u32 state_ex = 0;
  i32 image = -2;           // I_IMAGENONE
  i32 sel_image = -2;
  i32 expanded_image = -2;
  i32 children_flag = 0;    // cChildren as set (1 = has/claims children,
                            // -1 = I_CHILDRENCALLBACK)
  i64 lparam = 0;
  i32 integral = 1;
};
struct tv_state {
  u64 hwnd = 0;
  std::vector<tv_node> nodes;
  u64 caret = 0;
  u64 drophilite = 0;
  u64 first_visible = 0;
  u64 hot = 0;
  u64 insert_mark = 0;
  bool insert_mark_after = false;
  i32 indent = 19;
  i32 item_height = 16;
  u64 imagelist[3] = {};  // TVSIL_NORMAL(0) / STATE(2)
  u64 tooltips = 0;
  u32 bk = 0xFFFFFFFFu;          // CLR_NONE = default
  u32 text_color = 0xFFFFFFFFu;  // CLR_NONE = default (documented for TV)
  u32 line_color = 0xFFFFFFFFu;
  u32 insertmark_color = 0xFFFFFFFFu;
  u32 ex_style = 0;
  u32 scroll_time = 100;
  u32 border_flags = 0;
  i32 autoscroll_rate = 0, autoscroll_period = 0;
  u64 generation = 1;
};
std::vector<tv_state> g_tv_states;
u64 g_tv_next_handle = 1;

tv_state* get_tv_locked(u64 hwnd, bool create) {
  for (auto& s : g_tv_states)
    if (s.hwnd == hwnd) return &s;
  if (!create) return nullptr;
  tv_state s;
  s.hwnd = hwnd;
  g_tv_states.push_back(std::move(s));
  return &g_tv_states.back();
}

tv_node* tv_find(tv_state& s, u64 id) {
  if (!id) return nullptr;
  for (auto& n : s.nodes)
    if (n.id == id) return &n;
  return nullptr;
}

// Child ids of parent (0 = roots) in sibling order.
std::vector<u64> tv_children(const tv_state& s, u64 parent) {
  std::vector<const tv_node*> kids;
  for (const auto& n : s.nodes)
    if (n.parent == parent) kids.push_back(&n);
  std::sort(kids.begin(), kids.end(),
            [](const tv_node* a, const tv_node* b) { return a->order < b->order; });
  std::vector<u64> out;
  for (const tv_node* n : kids) out.push_back(n->id);
  return out;
}

void tv_collect_dfs(const tv_state& s, u64 parent, bool visible_only,
                    std::vector<u64>* out) {
  for (u64 id : tv_children(s, parent)) {
    out->push_back(id);
    const tv_node* n = nullptr;
    for (const auto& cand : s.nodes)
      if (cand.id == id) n = &cand;
    if (!n) continue;
    if (!visible_only || (n->state & 0x0020u))  // TVIS_EXPANDED
      tv_collect_dfs(s, id, visible_only, out);
  }
}

bool tv_is_descendant(const tv_state& s, u64 id, u64 ancestor) {
  u64 cur = id;
  while (cur) {
    if (cur == ancestor) return true;
    const tv_node* n = nullptr;
    for (const auto& cand : s.nodes)
      if (cand.id == cur) n = &cand;
    cur = n ? n->parent : 0;
  }
  return false;
}

void tv_apply_item(tv_node& n, const u8* p, bool wide) {
  const u32 mask = rd32(p, 0);
  if (mask & 0x0001u) {  // TVIF_TEXT
    bool cb = false;
    n.text = read_text((const void*)(uintptr_t)rd64(p, 24), wide, &cb);
    n.text_callback = cb;
  }
  if (mask & 0x0002u) n.image = rdi32(p, 36);        // TVIF_IMAGE
  if (mask & 0x0020u) n.sel_image = rdi32(p, 40);    // TVIF_SELECTEDIMAGE
  if (mask & 0x0040u) n.children_flag = rdi32(p, 44);  // TVIF_CHILDREN
  if (mask & 0x0004u) n.lparam = rdi64(p, 48);       // TVIF_PARAM
  if (mask & 0x0008u) {                              // TVIF_STATE
    const u32 smask = rd32(p, 20);
    n.state = (n.state & ~smask) | (rd32(p, 16) & smask);
  }
  if (mask & 0x0080u) n.integral = rdi32(p, 56);     // TVIF_INTEGRAL (EX)
  if (mask & 0x0100u) n.state_ex = rd32(p, 60);      // TVIF_STATEEX (EX)
  if (mask & 0x0200u) n.expanded_image = rdi32(p, 72);  // TVIF_EXPANDEDIMAGE
}

void tv_fill_item(const tv_state& s, const tv_node& n, u8* p, bool wide) {
  const u32 mask = rd32(p, 0);
  if (mask & 0x0010u) wr64(p, 8, n.id);  // TVIF_HANDLE
  if (mask & 0x0001u) {                  // TVIF_TEXT
    if (n.text_callback) {
      wr64(p, 24, (u64)-1);  // LPSTR_TEXTCALLBACK round-trips
    } else if (rd64(p, 24)) {
      write_text(n.text, (void*)(uintptr_t)rd64(p, 24), rdi32(p, 32), wide);
    }
  }
  if (mask & 0x0002u) wri32(p, 36, n.image);
  if (mask & 0x0020u) wri32(p, 40, n.sel_image);
  if (mask & 0x0040u) {  // TVIF_CHILDREN: claimed flag, raised by reality
    const bool has = !tv_children(s, n.id).empty();
    wri32(p, 44, n.children_flag == -1 ? -1
                                       : (has && n.children_flag < 1
                                              ? 1
                                              : n.children_flag));
  }
  if (mask & 0x0004u) wr64(p, 48, (u64)n.lparam);
  if (mask & 0x0008u) {
    const u32 smask = rd32(p, 20);
    wr32(p, 16, smask ? (n.state & smask) : n.state);
  }
  if (mask & 0x0080u) wri32(p, 56, n.integral);
  if (mask & 0x0100u) wr32(p, 60, n.state_ex);
  if (mask & 0x0200u) wri32(p, 72, n.expanded_image);
}

// Delete a subtree (or all when root_id == 0). Caller holds g_mu.
void tv_delete_subtree(tv_state& s, u64 root_id) {
  std::vector<u64> doomed;
  if (root_id == 0) {
    for (const auto& n : s.nodes) doomed.push_back(n.id);
  } else {
    doomed.push_back(root_id);
    tv_collect_dfs(s, root_id, false, &doomed);
  }
  auto is_doomed = [&](u64 id) {
    for (u64 d : doomed)
      if (d == id) return true;
    return false;
  };
  std::vector<tv_node> keep;
  for (auto& n : s.nodes)
    if (!is_doomed(n.id)) keep.push_back(std::move(n));
  s.nodes = std::move(keep);
  if (is_doomed(s.caret)) s.caret = 0;
  if (is_doomed(s.drophilite)) s.drophilite = 0;
  if (is_doomed(s.first_visible)) s.first_visible = 0;
  if (is_doomed(s.hot)) s.hot = 0;
  if (is_doomed(s.insert_mark)) s.insert_mark = 0;
  ++s.generation;
}

// Sort children of parent by text (case-insensitive), optionally recursive.
void tv_sort_text(tv_state& s, u64 parent, bool recursive) {
  std::vector<u64> kids = tv_children(s, parent);
  std::stable_sort(kids.begin(), kids.end(), [&](u64 a, u64 b) {
    const tv_node* na = tv_find(s, a);
    const tv_node* nb = tv_find(s, b);
    return ustr_cmp_ci(na ? na->text : ustr(), nb ? nb->text : ustr()) < 0;
  });
  for (size_t i = 0; i < kids.size(); ++i)
    if (tv_node* n = tv_find(s, kids[i])) n->order = (i64)i;
  if (recursive)
    for (u64 id : kids) tv_sort_text(s, id, true);
}

// TVM handler. Caller holds g_mu. Returns handled.
bool tv_handle(u64 hwnd, u32 msg, u64 wp, i64 lp, i64* result, defer* d) {
  tv_state& s = *get_tv_locked(hwnd, true);
  const u8* p = (const u8*)(uintptr_t)lp;
  u8* pw = (u8*)(uintptr_t)lp;
  const u64 k_tvi_root = (u64)-0x10000ll;
  const u64 k_tvi_first = (u64)-0xFFFFll;
  const u64 k_tvi_last = (u64)-0xFFFell;
  const u64 k_tvi_sort = (u64)-0xFFFDll;
  switch (msg) {
    case 0x1100: case 0x1132: {  // INSERTITEMA/W (lp = TVINSERTSTRUCT*)
      if (!p || s.nodes.size() >= k_max_tv_nodes) return true;
      u64 parent = rd64(p, 0);
      const u64 after = rd64(p, 8);
      if (parent == k_tvi_root || parent == 0) parent = 0;
      else if (!tv_find(s, parent)) return true;
      tv_node n;
      n.id = 0x5456000000000000ull | (g_tv_next_handle++ & 0xFFFFFFFFull);
      n.parent = parent;
      tv_apply_item(n, p + 16, msg == 0x1132);
      const std::vector<u64> kids = tv_children(s, parent);
      if (after == k_tvi_first) {
        n.order = kids.empty() ? 0 : tv_find(s, kids[0])->order - 1;
      } else if (after == k_tvi_last || after == k_tvi_root || after == 0) {
        n.order = kids.empty() ? 0 : tv_find(s, kids.back())->order + 1;
      } else if (after == k_tvi_sort) {
        n.order = kids.empty() ? 0 : tv_find(s, kids.back())->order + 1;
        const u64 sorted_id = n.id;
        s.nodes.push_back(std::move(n));
        tv_sort_text(s, parent, false);
        ++s.generation;
        *result = (i64)sorted_id;
        return true;
      } else {
        tv_node* anchor = tv_find(s, after);
        if (!anchor || anchor->parent != parent) return true;
        n.order = anchor->order + 1;
        for (auto& sib : s.nodes)
          if (sib.parent == parent && sib.order >= n.order) ++sib.order;
      }
      const u64 new_id = n.id;
      s.nodes.push_back(std::move(n));
      ++s.generation;
      *result = (i64)new_id;
      return true;
    }
    case 0x1101: {  // DELETEITEM (lp = node, TVI_ROOT = all)
      const u64 id = (u64)lp;
      if (id == k_tvi_root) {
        tv_delete_subtree(s, 0);
        *result = 1;
      } else if (tv_find(s, id)) {
        tv_delete_subtree(s, id);
        *result = 1;
      }
      return true;
    }
    case 0x1102: {  // EXPAND (wp = TVE_*, lp = node)
      tv_node* n = tv_find(s, (u64)lp);
      if (!n) return true;
      const u32 code = (u32)wp;
      const bool expanded = (n->state & 0x0020u) != 0;  // TVIS_EXPANDED
      // TVE_COLLAPSE=1, TVE_EXPAND=2, TVE_TOGGLE=3 (both bits).
      const bool want_expand =
          (code & 0x0003u) == 0x0003u ? !expanded : (code & 0x0002u) != 0;
      if (want_expand) {
        n->state |= 0x0020u | 0x0040u;                  // EXPANDED|EXPANDEDONCE
        if (code & 0x4000u) n->state |= 0x0080u;        // EXPANDPARTIAL
      } else if (code & 0x0003u) {                      // collapse/toggle off
        n->state &= ~(0x0020u | 0x0080u);
        if (code & 0x8000u) {  // TVE_COLLAPSERESET: children are removed
          n->state &= ~0x0040u;
          const u64 id = n->id;
          std::vector<u64> kids = tv_children(s, id);
          for (u64 kid : kids) tv_delete_subtree(s, kid);
        }
      }
      ++s.generation;
      *result = 1;
      return true;
    }
    case 0x1104:  // GETITEMRECT: no geometry (item handle rides in RECT.left)
      if (pw) memset(pw, 0, 16);
      log_unhandled(K_TREEVIEW, msg);
      return true;  // FALSE
    case 0x1105: *result = (i64)s.nodes.size(); return true;  // GETCOUNT
    case 0x1106: *result = s.indent; return true;             // GETINDENT
    case 0x1107:                                              // SETINDENT
      s.indent = (i32)wp < 0 ? 0 : (i32)wp;
      *result = 1;
      return true;
    case 0x1108:  // GETIMAGELIST (wp = TVSIL_*)
      *result = wp < 3 ? (i64)s.imagelist[wp] : 0;
      return true;
    case 0x1109: {  // SETIMAGELIST, returns previous
      if (wp >= 3) return true;
      const u64 prev = s.imagelist[wp];
      s.imagelist[wp] = (u64)lp;
      *result = (i64)prev;
      return true;
    }
    case 0x110A: {  // GETNEXTITEM (wp = TVGN_*, lp = node)
      const u64 id = (u64)lp;
      std::vector<u64> visible;
      tv_collect_dfs(s, 0, true, &visible);
      auto visible_index = [&](u64 want) {
        for (size_t i = 0; i < visible.size(); ++i)
          if (visible[i] == want) return (int)i;
        return -1;
      };
      switch (wp) {
        case 0x0: {  // TVGN_ROOT
          const std::vector<u64> roots = tv_children(s, 0);
          *result = roots.empty() ? 0 : (i64)roots[0];
          return true;
        }
        case 0x1: case 0x2: {  // NEXT/PREVIOUS sibling
          tv_node* n = tv_find(s, id);
          if (!n) return true;
          const std::vector<u64> sibs = tv_children(s, n->parent);
          for (size_t i = 0; i < sibs.size(); ++i) {
            if (sibs[i] != id) continue;
            const int j = wp == 0x1 ? (int)i + 1 : (int)i - 1;
            if (j >= 0 && j < (int)sibs.size()) *result = (i64)sibs[(size_t)j];
            return true;
          }
          return true;
        }
        case 0x3: {  // TVGN_PARENT
          tv_node* n = tv_find(s, id);
          *result = n ? (i64)n->parent : 0;
          return true;
        }
        case 0x4: {  // TVGN_CHILD
          if (!tv_find(s, id)) return true;
          const std::vector<u64> kids = tv_children(s, id);
          *result = kids.empty() ? 0 : (i64)kids[0];
          return true;
        }
        case 0x5:  // TVGN_FIRSTVISIBLE
          if (s.first_visible && visible_index(s.first_visible) >= 0)
            *result = (i64)s.first_visible;
          else
            *result = visible.empty() ? 0 : (i64)visible[0];
          return true;
        case 0x6: case 0x7: {  // NEXTVISIBLE/PREVIOUSVISIBLE
          const int i = visible_index(id);
          if (i < 0) return true;
          const int j = wp == 0x6 ? i + 1 : i - 1;
          if (j >= 0 && j < (int)visible.size()) *result = (i64)visible[(size_t)j];
          return true;
        }
        case 0x8: *result = (i64)s.drophilite; return true;  // DROPHILITE
        case 0x9: *result = (i64)s.caret; return true;       // CARET
        case 0xA:  // LASTVISIBLE
          *result = visible.empty() ? 0 : (i64)visible.back();
          return true;
        case 0xB: {  // NEXTSELECTED (DFS order, after lp)
          std::vector<u64> all;
          tv_collect_dfs(s, 0, false, &all);
          bool past = id == 0;
          for (u64 cand : all) {
            if (!past) {
              if (cand == id) past = true;
              continue;
            }
            tv_node* n = tv_find(s, cand);
            if (n && (n->state & 0x0002u)) { *result = (i64)cand; return true; }
          }
          return true;
        }
        default:
          return true;
      }
    }
    case 0x110B: {  // SELECTITEM (wp = TVGN_*, lp = node or 0)
      const u64 id = (u64)lp;
      if (id && !tv_find(s, id)) return true;
      if (wp == 0x9) {  // TVGN_CARET
        for (auto& n : s.nodes) n.state &= ~0x0002u;  // TVIS_SELECTED
        s.caret = id;
        if (tv_node* n = tv_find(s, id)) n->state |= 0x0002u;
        ++s.generation;
        *result = 1;
      } else if (wp == 0x8) {  // TVGN_DROPHILITE
        for (auto& n : s.nodes) n.state &= ~0x0008u;  // TVIS_DROPHILITED
        s.drophilite = id;
        if (tv_node* n = tv_find(s, id)) n->state |= 0x0008u;
        ++s.generation;
        *result = 1;
      } else if (wp == 0x5) {  // TVGN_FIRSTVISIBLE: scroll anchor
        s.first_visible = id;
        *result = 1;
      }
      return true;
    }
    case 0x110C: case 0x113E: {  // GETITEMA/W (lp = TVITEM*, hItem inside)
      if (!p) return true;
      tv_node* n = tv_find(s, rd64(p, 8));
      if (!n) return true;
      tv_fill_item(s, *n, pw, msg == 0x113E);
      *result = 1;
      return true;
    }
    case 0x110D: case 0x113F: {  // SETITEMA/W
      if (!p) return true;
      tv_node* n = tv_find(s, rd64(p, 8));
      if (!n) return true;
      tv_apply_item(*n, p, msg == 0x113F);
      // Keep caret/selection coherent when TVIS_SELECTED is set directly.
      if ((rd32(p, 0) & 0x0008u) && (rd32(p, 20) & 0x0002u) &&
          (n->state & 0x0002u))
        s.caret = n->id;
      ++s.generation;
      *result = 1;
      return true;
    }
    case 0x110E: case 0x1141:  // EDITLABELA/W: no edit session exists
      log_unhandled(K_TREEVIEW, msg);
      return true;  // NULL edit control
    case 0x110F: return true;  // GETEDITCONTROL: NULL, none exists
    case 0x1110: {             // GETVISIBLECOUNT
      std::vector<u64> visible;
      tv_collect_dfs(s, 0, true, &visible);
      *result = (i64)visible.size();
      return true;
    }
    case 0x1111: {  // HITTEST: nothing rendered
      if (pw) {
        // TVHITTESTINFO x64: pt@0 flags@8 hItem@16
        wr32(pw, 8, 0x0001u);  // TVHT_NOWHERE
        wr64(pw, 16, 0);
      }
      return true;  // NULL item
    }
    case 0x1112: return true;  // CREATEDRAGIMAGE: NULL, no image exists
    case 0x1113: {             // SORTCHILDREN (wp = recursive, lp = parent)
      u64 parent = (u64)lp;
      if (parent == k_tvi_root) parent = 0;
      if (parent && !tv_find(s, parent)) return true;
      tv_sort_text(s, parent, wp != 0);
      ++s.generation;
      *result = 1;
      return true;
    }
    case 0x1114: {  // ENSUREVISIBLE: expand ancestors, anchor scroll there
      tv_node* n = tv_find(s, (u64)lp);
      if (!n) return true;
      u64 cur = n->parent;
      while (cur) {
        tv_node* anc = tv_find(s, cur);
        if (!anc) break;
        anc->state |= 0x0020u | 0x0040u;
        cur = anc->parent;
      }
      s.first_visible = n->id;
      ++s.generation;
      *result = 1;
      return true;
    }
    case 0x1115: {  // SORTCHILDRENCB (lp = TVSORTCB*): guest comparator
      if (!p || !rd64(p, 8)) return true;
      u64 parent = rd64(p, 0);
      if (parent == k_tvi_root) parent = 0;
      if (parent && !tv_find(s, parent)) return true;
      d->type = 2;
      d->fn = (void*)(uintptr_t)rd64(p, 8);
      d->param = rdi64(p, 16);
      d->node = parent;
      return true;  // result set by tv_sort_cb outside the lock
    }
    case 0x1116: return true;  // ENDEDITLABELNOW: FALSE, no edit session
    case 0x1117: case 0x1140:  // GETISEARCHSTRINGA/W: no search string
      if (pw) pw[0] = 0;
      return true;
    case 0x1118: {  // SETTOOLTIPS, returns previous
      const u64 prev = s.tooltips;
      s.tooltips = wp;
      *result = (i64)prev;
      return true;
    }
    case 0x1119: *result = (i64)s.tooltips; return true;  // GETTOOLTIPS
    case 0x111A: {                                        // SETINSERTMARK
      const u64 id = (u64)lp;
      if (id && !tv_find(s, id)) return true;
      s.insert_mark = id;
      s.insert_mark_after = wp != 0;
      *result = 1;
      return true;
    }
    case 0x111B: {  // SETITEMHEIGHT, returns previous
      const i32 prev = s.item_height;
      s.item_height = (i32)lp < 0 ? 16 : (i32)lp;  // -1 = default height
      *result = prev;
      return true;
    }
    case 0x111C: *result = s.item_height; return true;  // GETITEMHEIGHT
    case 0x111D: {                                      // SETBKCOLOR
      const u32 prev = s.bk;
      s.bk = (u32)lp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x111E: {  // SETTEXTCOLOR
      const u32 prev = s.text_color;
      s.text_color = (u32)lp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x111F: *result = (i64)(i32)s.bk; return true;          // GETBKCOLOR
    case 0x1120: *result = (i64)(i32)s.text_color; return true;  // GETTEXTCOLOR
    case 0x1121: {                                               // SETSCROLLTIME
      const u32 prev = s.scroll_time;
      s.scroll_time = (u32)wp;
      *result = prev;
      return true;
    }
    case 0x1122: *result = s.scroll_time; return true;  // GETSCROLLTIME
    case 0x1123: {                                      // SETBORDER (flags)
      const u32 prev = s.border_flags;
      s.border_flags = (u32)wp;
      *result = prev;
      return true;
    }
    case 0x1125: {  // SETINSERTMARKCOLOR
      const u32 prev = s.insertmark_color;
      s.insertmark_color = (u32)lp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x1126: *result = (i64)(i32)s.insertmark_color; return true;
    case 0x1127: {  // GETITEMSTATE (wp = node, lp = mask)
      tv_node* n = tv_find(s, wp);
      if (n) *result = n->state & (u32)lp;
      return true;
    }
    case 0x1128: {  // SETLINECOLOR
      const u32 prev = s.line_color;
      s.line_color = (u32)lp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x1129: *result = (i64)(i32)s.line_color; return true;
    case 0x112A: {  // MAPACCIDTOHTREEITEM (wp = 1-based DFS index)
      std::vector<u64> all;
      tv_collect_dfs(s, 0, false, &all);
      if (wp >= 1 && wp <= all.size()) *result = (i64)all[wp - 1];
      return true;
    }
    case 0x112B: {  // MAPHTREEITEMTOACCID (wp = node)
      std::vector<u64> all;
      tv_collect_dfs(s, 0, false, &all);
      for (size_t i = 0; i < all.size(); ++i)
        if (all[i] == wp) { *result = (i64)i + 1; break; }
      return true;
    }
    case 0x112C: {  // SETEXTENDEDSTYLE (wp = mask, lp = style)
      const u32 prev = s.ex_style;
      const u32 mask = wp ? (u32)wp : 0xFFFFFFFFu;
      s.ex_style = (s.ex_style & ~mask) | ((u32)lp & mask);
      *result = prev;
      return true;
    }
    case 0x112D: *result = s.ex_style; return true;  // GETEXTENDEDSTYLE
    case 0x113A: {                                   // SETHOT (lp = node)
      const u64 id = (u64)lp;
      if (id && !tv_find(s, id)) return true;
      s.hot = id;
      *result = 1;
      return true;
    }
    case 0x113B:  // SETAUTOSCROLLINFO (wp = rate, lp = period)
      s.autoscroll_rate = (i32)wp;
      s.autoscroll_period = (i32)lp;
      return true;
    case 0x1146: {  // GETSELECTEDCOUNT
      int n = 0;
      for (const auto& node : s.nodes)
        if (node.state & 0x0002u) ++n;
      *result = n;
      return true;
    }
    default:
      return false;
  }
}

typedef int (TRT_GUEST_ABI * tv_compare_fn)(i64, i64, i64);

// TVM_SORTCHILDRENCB outside g_mu, same snapshot/generation rule as LV.
i64 tv_sort_cb(u64 hwnd, u64 parent, void* fn, i64 param) {
  std::vector<u64> kids;
  std::vector<i64> lparams;
  u64 generation = 0;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    tv_state* s = get_tv_locked(hwnd, false);
    if (!s) return 0;
    kids = tv_children(*s, parent);
    for (u64 id : kids) {
      tv_node* n = tv_find(*s, id);
      lparams.push_back(n ? n->lparam : 0);
    }
    generation = s->generation;
  }
  std::vector<size_t> order(kids.size());
  for (size_t i = 0; i < order.size(); ++i) order[i] = i;
  auto* cmp = (tv_compare_fn)fn;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return cmp(lparams[a], lparams[b], param) < 0;
  });
  std::lock_guard<std::mutex> lk(g_mu);
  tv_state* s = get_tv_locked(hwnd, false);
  if (!s || s->generation != generation) {
    log_line("comctl32: SysTreeView32 sort aborted, control mutated "
             "during comparator callbacks");
    return 0;
  }
  for (size_t i = 0; i < order.size(); ++i)
    if (tv_node* n = tv_find(*s, kids[order[i]])) n->order = (i64)i;
  ++s->generation;
  return 1;
}

// ---- comctl remainder: ComboBoxEx32 + ReBarWindow32 + SysIPAddress32 ----
// Real state procs for the three classes slice 4a/4b left absent, plus
// the ListView notify/custom-draw/owner-draw/paint surface (paint and
// geometry live with the layout constants below). Every message reads
// or writes the stored records; unsupported operations return the
// truthful failure (CB_ERR / FALSE / -1) and are named in the log.
// Notifications are queued in defer and sent by the proc epilogue
// outside g_mu, only for events that actually happened (insert /
// delete / state change / band layout / IP field edit). Programmatic
// IPM_SETADDRESS sends no IPN_FIELDCHANGED, matching Windows; the
// notification fires when a typed edit leaves a changed field.
// Parked, named: ComboBoxEx dropdown list UI (CB_SHOWDROPDOWN ->
// CB_ERR), ReBar drag/chevron UI (RB_BEGINDRAG/RB_PUSHCHEVRON ->
// FALSE), LVN_ITEMCHANGING veto (ITEMCHANGED still sent after the
// change), label edit sessions, SysPager/NativeFontCtl classes.

// ---- ComboBoxEx state ------------------------------------------------------
// COMBOBOXEXITEMW/A x64: mask@0 iItem@8 pszText@16 cchTextMax@24
// iImage@28 iSelectedImage@32 iOverlay@36 iIndent@40 lParam@48.
struct cbx_item {
  ustr text;
  bool text_callback = false;
  i32 image = -1, sel_image = -1, overlay = -1, indent = 0;
  i64 lparam = 0;
};
struct cbx_state {
  u64 hwnd = 0;
  std::vector<cbx_item> items;
  i32 cursel = -1;
  u64 imagelist = 0;
  u32 ex_style = 0;
  ustr edit_text;
  bool edit_changed = false;
  u64 combo_child = 0, edit_child = 0;
  i32 item_height = 16, edit_height = 16;
  i32 top_index = 0, horz_extent = 0, dropped_width = 0;
  i32 edit_sel_lo = 0, edit_sel_hi = 0, limit_text = 0;
  u32 locale = 0;
  bool extended_ui = false;
};
std::vector<cbx_state> g_cbx_states;
constexpr size_t k_max_cbx_items = 100000;

cbx_state* get_cbx_locked(u64 hwnd, bool create) {
  for (auto& s : g_cbx_states)
    if (s.hwnd == hwnd) return &s;
  if (!create) return nullptr;
  cbx_state s;
  s.hwnd = hwnd;
  g_cbx_states.push_back(std::move(s));
  return &g_cbx_states.back();
}

void cbx_apply_item(cbx_item& it, const u8* p, bool wide) {
  const u32 mask = rd32(p, 0);
  if (mask & 0x0001u) {  // CBEIF_TEXT
    bool cb = false;
    it.text = read_text((const void*)(uintptr_t)rd64(p, 16), wide, &cb);
    it.text_callback = cb;
  }
  if (mask & 0x0002u) it.image = rdi32(p, 28);
  if (mask & 0x0004u) it.sel_image = rdi32(p, 32);
  if (mask & 0x0008u) it.overlay = rdi32(p, 36);
  if (mask & 0x0010u) it.indent = rdi32(p, 40);
  if (mask & 0x0020u) it.lparam = rdi64(p, 48);
}
void cbx_fill_item(const cbx_item& it, i32 idx, u8* p, bool wide) {
  const u32 mask = rd32(p, 0);
  wri32(p, 8, idx);
  if (mask & 0x0001u) {
    if (it.text_callback) wr64(p, 16, (u64)-1);
    else if (rd64(p, 16))
      write_text(it.text, (void*)(uintptr_t)rd64(p, 16), rdi32(p, 24), wide);
  }
  if (mask & 0x0002u) wri32(p, 28, it.image);
  if (mask & 0x0004u) wri32(p, 32, it.sel_image);
  if (mask & 0x0008u) wri32(p, 36, it.overlay);
  if (mask & 0x0010u) wri32(p, 40, it.indent);
  if (mask & 0x0020u) wr64(p, 48, (u64)it.lparam);
}
// NMCOMBOBOXEX: hdr@0 ceItem@24. Queue CBEN_INSERTITEM/DELETEITEM.
void queue_cben(defer* d, i32 code, const cbx_item& it, i32 idx) {
  u8* buf = queue_notify(d, code);
  if (!buf) return;
  wr32(buf, 24, 0x3Fu);  // ceItem.mask = all CBEIF_*
  cbx_fill_item(it, idx, buf + 24, true);
}

bool cbx_handle(u64 hwnd, u32 style, u32 msg, u64 wp, i64 lp, bool unicode,
                i64* result, defer* d) {
  cbx_state& s = *get_cbx_locked(hwnd, true);
  const int count = (int)s.items.size();
  const u8* p = (const u8*)(uintptr_t)lp;
  u8* pw = (u8*)(uintptr_t)lp;
  switch (msg) {
    case 0x0401: case 0x040B: {  // CBEM_INSERTITEMA/W
      *result = -1;              // CB_ERR
      if (!p || s.items.size() >= k_max_cbx_items) return true;
      i64 idx = rdi64(p, 8);
      if (idx == -1 || idx > count) idx = count;
      if (idx < 0) return true;
      cbx_item it;
      cbx_apply_item(it, p, msg == 0x040B);
      s.items.insert(s.items.begin() + (int)idx, std::move(it));
      if (s.cursel >= idx) ++s.cursel;
      queue_cben(d, -801, s.items[(size_t)idx], (i32)idx);  // CBEN_INSERTITEM
      *result = idx;
      return true;
    }
    case 0x0405: case 0x040C: {  // CBEM_SETITEMA/W
      if (!p) return true;
      const i64 idx = rdi64(p, 8);
      if (idx < 0 || idx >= count) return true;
      cbx_apply_item(s.items[(size_t)idx], p, msg == 0x040C);
      if (idx == s.cursel && (rd32(p, 0) & 0x0001u)) {
        s.edit_text = s.items[(size_t)idx].text;
        s.edit_changed = false;
      }
      *result = 1;
      return true;
    }
    case 0x0404: case 0x040D: {  // CBEM_GETITEMA/W
      if (!p) return true;
      const i64 idx = rdi64(p, 8);
      if (idx < 0 || idx >= count) return true;
      cbx_fill_item(s.items[(size_t)idx], (i32)idx, pw, msg == 0x040D);
      *result = 1;
      return true;
    }
    case 0x0402: {  // CBEM_SETIMAGELIST, returns previous
      const u64 prev = s.imagelist;
      s.imagelist = wp;
      *result = (i64)prev;
      return true;
    }
    case 0x0403: *result = (i64)s.imagelist; return true;  // GETIMAGELIST
    case 0x0406:  // CBEM_GETCOMBOCONTROL: real ComboBox child, deferred
      if (s.combo_child) *result = (i64)s.combo_child;
      else d->need_cbx_combo = true;
      return true;
    case 0x0407:  // CBEM_GETEDITCONTROL: none for CBS_DROPDOWNLIST
      if ((style & 0x3u) == 0x3u) {
        log_line("comctl32: ComboBoxEx32 CBEM_GETEDITCONTROL on "
                 "CBS_DROPDOWNLIST -> NULL (no edit control exists)");
        return true;
      }
      if (s.edit_child) *result = (i64)s.edit_child;
      else d->need_cbx_edit = true;
      return true;
    case 0x0408: case 0x040E: {  // CBEM_SETEXSTYLE/SETEXTENDEDSTYLE
      const u32 prev = s.ex_style;
      const u32 mask = wp ? (u32)wp : 0xFFFFFFFFu;
      s.ex_style = (s.ex_style & ~mask) | ((u32)lp & mask);
      *result = prev;
      return true;
    }
    case 0x0409: *result = s.ex_style; return true;  // CBEM_GETEXSTYLE
    case 0x040A:  // CBEM_HASEDITCHANGED: compare edit child outside lock
      if (!s.edit_child) { *result = s.edit_changed ? 1 : 0; return true; }
      d->cbx_edit_changed_query = true;
      d->cbx_edit_hwnd = s.edit_child;
      d->cbx_selected_text = s.cursel >= 0 && s.cursel < count
                                 ? s.items[(size_t)s.cursel].text
                                 : ustr();
      return true;  // result set by epilogue
    // CB_* forwarded surface (the child combo's state lives here)
    case 0x0146: *result = count; return true;        // CB_GETCOUNT
    case 0x0147: *result = s.cursel; return true;     // CB_GETCURSEL
    case 0x014E: {                                    // CB_SETCURSEL
      const i32 idx = (i32)wp;
      if (idx == -1) {
        s.cursel = -1;
        s.edit_text.clear();
        s.edit_changed = false;
        *result = -1;
      } else if (idx >= 0 && idx < count) {
        s.cursel = idx;
        s.edit_text = s.items[(size_t)idx].text;
        s.edit_changed = false;
        *result = idx;
      } else {
        *result = -1;  // CB_ERR, selection unchanged
      }
      return true;
    }
    case 0x0143: case 0x014A: {  // CB_ADDSTRING / CB_INSERTSTRING
      *result = -1;
      if (!lp || s.items.size() >= k_max_cbx_items) return true;
      bool cb = false;
      cbx_item it;
      it.text = read_text((const void*)(uintptr_t)lp, unicode, &cb);
      it.text_callback = cb;
      i32 idx;
      if (msg == 0x014A) {
        idx = (i32)wp;
        if (idx == -1 || idx > count) idx = count;
        if (idx < 0) return true;
      } else if (style & 0x0100u) {  // CBS_SORT
        idx = 0;
        while (idx < count &&
               ustr_cmp_ci(s.items[(size_t)idx].text, it.text) < 0)
          ++idx;
      } else {
        idx = count;
      }
      s.items.insert(s.items.begin() + idx, std::move(it));
      if (s.cursel >= idx) ++s.cursel;
      queue_cben(d, -801, s.items[(size_t)idx], idx);
      *result = idx;
      return true;
    }
    case 0x0144: {  // CB_DELETESTRING == CBEM_DELETEITEM
      const i32 idx = (i32)wp;
      *result = -1;
      if (idx < 0 || idx >= count) return true;
      queue_cben(d, -802, s.items[(size_t)idx], idx);  // CBEN_DELETEITEM
      s.items.erase(s.items.begin() + idx);
      if (s.cursel == idx) s.cursel = -1;
      else if (s.cursel > idx) --s.cursel;
      *result = count - 1;
      return true;
    }
    case 0x014B:  // CB_RESETCONTENT
      for (int i = 0; i < count; ++i)
        queue_cben(d, -802, s.items[(size_t)i], i);
      s.items.clear();
      s.cursel = -1;
      s.edit_text.clear();
      s.edit_changed = false;
      *result = 0;  // CB_OKAY
      return true;
    case 0x0148: {  // CB_GETLBTEXT (wp = index, lp = buffer)
      const i32 idx = (i32)wp;
      *result = -1;
      if (idx < 0 || idx >= count || !lp) return true;
      const ustr& t = s.items[(size_t)idx].text;
      write_text(t, (void*)(uintptr_t)lp, (int)t.size() + 1, unicode);
      *result = (i64)t.size();
      return true;
    }
    case 0x0149: {  // CB_GETLBTEXTLEN
      const i32 idx = (i32)wp;
      *result = (idx >= 0 && idx < count)
                    ? (i64)s.items[(size_t)idx].text.size()
                    : -1;
      return true;
    }
    case 0x014C: case 0x0158: case 0x014D: {  // FINDSTRING/EXACT/SELECTSTRING
      *result = -1;
      if (!lp || count == 0) return true;
      bool cb = false;
      const ustr needle = read_text((const void*)(uintptr_t)lp, unicode, &cb);
      const i32 start = (i32)wp;
      for (int pass = 0; pass < 2; ++pass) {
        const int lo = pass == 0 ? start + 1 : 0;
        const int hi = pass == 0 ? count : start + 1;
        for (int i = lo; i < hi && i < count; ++i) {
          if (i < 0) continue;
          const ustr& t = s.items[(size_t)i].text;
          const bool ok = msg == 0x0158 ? ustr_cmp_ci(t, needle) == 0
                                        : ustr_prefix_ci(t, needle);
          if (!ok) continue;
          if (msg == 0x014D) {  // SELECTSTRING also selects
            s.cursel = i;
            s.edit_text = t;
            s.edit_changed = false;
          }
          *result = i;
          return true;
        }
      }
      return true;
    }
    case 0x0150: {  // CB_GETITEMDATA
      const i32 idx = (i32)wp;
      *result = (idx >= 0 && idx < count) ? s.items[(size_t)idx].lparam : -1;
      return true;
    }
    case 0x0151: {  // CB_SETITEMDATA
      const i32 idx = (i32)wp;
      *result = -1;
      if (idx < 0 || idx >= count) return true;
      s.items[(size_t)idx].lparam = lp;
      *result = 0;
      return true;
    }
    case 0x0153:  // CB_SETITEMHEIGHT (wp -1 = edit, else item)
      if ((i32)lp < 0) { *result = -1; return true; }
      if ((i32)wp == -1) s.edit_height = (i32)lp;
      else s.item_height = (i32)lp;
      *result = 0;
      return true;
    case 0x0154:  // CB_GETITEMHEIGHT
      *result = (i32)wp == -1 ? s.edit_height : s.item_height;
      return true;
    case 0x0157: *result = 0; return true;  // GETDROPPEDSTATE: never dropped
    case 0x014F:  // CB_SHOWDROPDOWN: no dropdown UI exists
      log_line("comctl32: ComboBoxEx32 CB_SHOWDROPDOWN -> CB_ERR "
               "(dropdown list UI unimplemented, not faked)");
      *result = -1;
      return true;
    case 0x0140:  // CB_GETEDITSEL
      if (wp) *(i32*)(uintptr_t)wp = s.edit_sel_lo;
      if (lp) *(i32*)(uintptr_t)lp = s.edit_sel_hi;
      *result = (i64)(u32)((u16)s.edit_sel_lo |
                           ((u32)(u16)s.edit_sel_hi << 16));
      return true;
    case 0x0142:  // CB_SETEDITSEL
      s.edit_sel_lo = (i32)(i16)(lp & 0xFFFF);
      s.edit_sel_hi = (i32)(i16)((lp >> 16) & 0xFFFF);
      *result = 1;
      return true;
    case 0x0141: s.limit_text = (i32)wp; *result = 0; return true;
    case 0x0155: s.extended_ui = wp != 0; *result = 0; return true;
    case 0x0156: *result = s.extended_ui ? 1 : 0; return true;
    case 0x0159: s.locale = (u32)wp; *result = 0; return true;
    case 0x015A: *result = s.locale; return true;
    case 0x015B: *result = s.top_index; return true;
    case 0x015C:
      *result = -1;
      if ((i32)wp >= 0 && (i32)wp < count) {
        s.top_index = (i32)wp;
        *result = 0;
      }
      return true;
    case 0x015D: *result = s.horz_extent; return true;
    case 0x015E: s.horz_extent = (i32)wp; return true;
    case 0x015F: *result = s.dropped_width; return true;
    case 0x0160:
      *result = -1;
      if ((i32)wp >= 0) { s.dropped_width = (i32)wp; *result = 0; }
      return true;
    case 0x0161: *result = wp; return true;  // CB_INITSTORAGE: capacity hint
    case 0x0145: case 0x0163:  // CB_DIR / CB_MULTIPLEADDSTRING
      log_line("comctl32: ComboBoxEx32 CB_DIR/CB_MULTIPLEADDSTRING -> "
               "CB_ERR (unimplemented, not faked)");
      *result = -1;
      return true;
    default:
      return false;
  }
}

// ---- ReBar state -----------------------------------------------------------
// REBARBANDINFOW/A x64: cbSize@0 fMask@4 fStyle@8 clrFore@12 clrBack@16
// lpText@24 cch@32 iImage@36 hwndChild@40 cxMinChild@48 cyMinChild@52
// cx@56 hbmBack@64 wID@72 cyChild@76 cyMaxChild@80 cyIntegral@84
// cxIdeal@88 lParam@96 cxHeader@104 rcChevron@108 uChevronState@124.
struct rb_band {
  u32 style = 0, clr_fore = 0, clr_back = 0xFFFFFFFFu;
  ustr text;
  i32 image = -1;
  u64 child = 0;
  i32 cx_min_child = 0, cy_min_child = 0, cx = 0;
  u64 hbm_back = 0;
  u32 id = 0;
  i32 cy_child = 0, cy_max_child = 0, cy_integral = 0, cx_ideal = 0;
  i64 lparam = 0;
  i32 cx_header = 0;
};
struct rb_state {
  u64 hwnd = 0;
  std::vector<rb_band> bands;
  u64 imagelist = 0, tooltips = 0, palette = 0, notify_parent = 0;
  u32 bk = 0xFFFFFFFFu, text_color = 0, ex_style = 0;
};
std::vector<rb_state> g_rb_states;
constexpr size_t k_max_rb_bands = 256;

rb_state* get_rb_locked(u64 hwnd, bool create) {
  for (auto& s : g_rb_states)
    if (s.hwnd == hwnd) return &s;
  if (!create) return nullptr;
  rb_state s;
  s.hwnd = hwnd;
  g_rb_states.push_back(std::move(s));
  return &g_rb_states.back();
}

i32 rb_band_width(const rb_band& b) {
  if (b.cx > 0) return b.cx;
  if (b.cx_ideal > 0) return b.cx_ideal;
  const i32 w = b.cx_min_child + b.cx_header;
  return w > 0 ? w : 100;
}
i32 rb_band_height(const rb_band& b) {
  i32 h = b.cy_min_child > b.cy_child ? b.cy_min_child : b.cy_child;
  if (h < 22) h = 22;
  if (b.cy_max_child > 0 && h > b.cy_max_child) h = b.cy_max_child;
  return h;
}
struct rb_rect { i32 x, y, cx, cy, row; };
// Layout visible bands left-to-right; RBBS_BREAK (0x1) ends a row and
// a band that would overflow the window width wraps to the next row.
std::vector<rb_rect> rb_layout(const rb_state& s, i32 win_cx) {
  std::vector<rb_rect> out(s.bands.size(), {-1, -1, 0, 0, -1});
  i32 x = 0, y = 0, row = 0, row_h = 0;
  bool row_started = false;
  for (size_t i = 0; i < s.bands.size(); ++i) {
    const rb_band& b = s.bands[i];
    if (b.style & 0x8u) continue;  // RBBS_HIDDEN: no rect, no row space
    const i32 w = rb_band_width(b);
    const i32 h = rb_band_height(b);
    if (row_started && win_cx > 0 && x + w > win_cx) {
      y += row_h; x = 0; ++row; row_h = 0; row_started = false;
    }
    out[i] = {x, y, w, h, row};
    x += w;
    if (h > row_h) row_h = h;
    row_started = true;
    if (b.style & 0x1u) {  // RBBS_BREAK
      y += row_h; x = 0; ++row; row_h = 0; row_started = false;
    }
  }
  return out;
}
i32 rb_bar_height(const rb_state& s, i32 win_cx) {
  const std::vector<rb_rect> r = rb_layout(s, win_cx);
  i32 bottom = 0;
  for (const rb_rect& e : r)
    if (e.y >= 0 && e.y + e.cy > bottom) bottom = e.y + e.cy;
  return bottom;
}
// NMREBAR: hdr@0 dwMask@24 uBand@28 fStyle@32 wID@36 lParam@40.
void queue_rbn(defer* d, i32 code, const rb_band* b, i32 idx) {
  u8* buf = queue_notify(d, code);
  if (!buf) return;
  wr32(buf, 24, 0x3u);  // RBNM_ID|RBNM_STYLE
  wri32(buf, 28, idx);
  if (b) {
    wr32(buf, 32, b->style);
    wr32(buf, 36, b->id);
    wr64(buf, 40, (u64)b->lparam);
  }
}

bool rb_apply_band(rb_band& b, const u8* p, bool wide) {
  const u32 cb = rd32(p, 0);
  if (cb < 80) {  // pre-Vista REBARBANDINFO is 80 bytes; smaller is invalid
    log_line("comctl32: ReBarWindow32 REBARBANDINFO cbSize too small -> FALSE");
    return false;
  }
  const u32 mask = rd32(p, 4);
  if (mask & 0x0001u) b.style = rd32(p, 8);              // RBBIM_STYLE
  if (mask & 0x0002u) {                                  // RBBIM_COLORS
    b.clr_fore = rd32(p, 12);
    b.clr_back = rd32(p, 16);
  }
  if (mask & 0x0004u) {                                  // RBBIM_TEXT
    bool cbk = false;
    b.text = read_text((const void*)(uintptr_t)rd64(p, 24), wide, &cbk);
  }
  if (mask & 0x0008u) b.image = rdi32(p, 36);            // RBBIM_IMAGE
  if (mask & 0x0010u) b.child = rd64(p, 40);             // RBBIM_CHILD
  if (mask & 0x0020u) {                                  // RBBIM_CHILDSIZE
    b.cx_min_child = rdi32(p, 48);
    b.cy_min_child = rdi32(p, 52);
    if (cb >= 88) {
      b.cy_child = rdi32(p, 76);
      b.cy_max_child = rdi32(p, 80);
      b.cy_integral = rdi32(p, 84);
    }
  }
  if (mask & 0x0040u) b.cx = rdi32(p, 56);               // RBBIM_SIZE
  if (mask & 0x0080u) b.hbm_back = rd64(p, 64);          // RBBIM_BACKGROUND
  if (mask & 0x0100u) b.id = rd32(p, 72);                // RBBIM_ID
  if ((mask & 0x0200u) && cb >= 92) b.cx_ideal = rdi32(p, 88);
  if ((mask & 0x0400u) && cb >= 104) b.lparam = rdi64(p, 96);
  if ((mask & 0x0800u) && cb >= 108) b.cx_header = rdi32(p, 104);
  return true;
}
void rb_fill_band(const rb_band& b, u8* p, bool wide) {
  const u32 cb = rd32(p, 0);
  const u32 mask = rd32(p, 4);
  if (mask & 0x0001u) wr32(p, 8, b.style);
  if (mask & 0x0002u) { wr32(p, 12, b.clr_fore); wr32(p, 16, b.clr_back); }
  if ((mask & 0x0004u) && rd64(p, 24))
    write_text(b.text, (void*)(uintptr_t)rd64(p, 24), (int)rd32(p, 32), wide);
  if (mask & 0x0008u) wri32(p, 36, b.image);
  if (mask & 0x0010u) wr64(p, 40, b.child);
  if (mask & 0x0020u) {
    wri32(p, 48, b.cx_min_child);
    wri32(p, 52, b.cy_min_child);
    if (cb >= 88) {
      wri32(p, 76, b.cy_child);
      wri32(p, 80, b.cy_max_child);
      wri32(p, 84, b.cy_integral);
    }
  }
  if (mask & 0x0040u) wri32(p, 56, b.cx);
  if (mask & 0x0080u) wr64(p, 64, b.hbm_back);
  if (mask & 0x0100u) wr32(p, 72, b.id);
  if ((mask & 0x0200u) && cb >= 92) wri32(p, 88, b.cx_ideal);
  if ((mask & 0x0400u) && cb >= 104) wr64(p, 96, (u64)b.lparam);
  if ((mask & 0x0800u) && cb >= 108) wri32(p, 104, b.cx_header);
  if ((mask & 0x1000u) && cb >= 124) memset(p + 108, 0, 16);  // no chevron
  if ((mask & 0x2000u) && cb >= 128) wr32(p, 124, 0);
}

bool rb_handle(u64 hwnd, u32 style, i32 win_cx, u32 msg, u64 wp, i64 lp,
               i64* result, defer* d) {
  rb_state& s = *get_rb_locked(hwnd, true);
  const int count = (int)s.bands.size();
  const u8* p = (const u8*)(uintptr_t)lp;
  u8* pw = (u8*)(uintptr_t)lp;
  const i32 height_before = rb_bar_height(s, win_cx);
  auto layout_changed = [&](const rb_band* b, i32 idx) {
    queue_rbn(d, -833, b, idx);  // RBN_LAYOUTCHANGED
    if (rb_bar_height(s, win_cx) != height_before)
      queue_rbn(d, -831, b, idx);  // RBN_HEIGHTCHANGE
  };
  switch (msg) {
    case 0x0401: case 0x040A: {  // RB_INSERTBANDA/W (wp = index, -1 = end)
      if (!p || s.bands.size() >= k_max_rb_bands) return true;
      i32 idx = (i32)wp;
      if (idx == -1 || idx > count) idx = count;
      if (idx < 0) return true;
      rb_band b;
      if (!rb_apply_band(b, p, msg == 0x040A)) return true;
      s.bands.insert(s.bands.begin() + idx, std::move(b));
      layout_changed(&s.bands[(size_t)idx], idx);
      *result = 1;
      return true;
    }
    case 0x0402: {  // RB_DELETEBAND
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count) return true;
      queue_rbn(d, -837, &s.bands[(size_t)idx], idx);  // RBN_DELETINGBAND
      const rb_band gone = s.bands[(size_t)idx];
      s.bands.erase(s.bands.begin() + idx);
      queue_rbn(d, -838, &gone, idx);  // RBN_DELETEDBAND
      layout_changed(nullptr, idx);
      *result = 1;
      return true;
    }
    case 0x0403:  // RB_GETBARINFO (REBARINFO: cbSize@0 fMask@4 himl@8)
      if (!pw || rd32(p, 0) < 16) return true;
      if (rd32(p, 4) & 0x1u) wr64(pw, 8, s.imagelist);  // RBIM_IMAGELIST
      *result = 1;
      return true;
    case 0x0404:  // RB_SETBARINFO
      if (!p || rd32(p, 0) < 16) return true;
      if (rd32(p, 4) & 0x1u) s.imagelist = rd64(p, 8);
      *result = 1;
      return true;
    case 0x0406: case 0x040B: {  // RB_SETBANDINFOA/W
      const i32 idx = (i32)wp;
      if (!p || idx < 0 || idx >= count) return true;
      if (!rb_apply_band(s.bands[(size_t)idx], p, msg == 0x040B))
        return true;
      layout_changed(&s.bands[(size_t)idx], idx);
      *result = 1;
      return true;
    }
    case 0x041C: case 0x041D: {  // RB_GETBANDINFOW/A
      const i32 idx = (i32)wp;
      if (!pw || idx < 0 || idx >= count) return true;
      rb_fill_band(s.bands[(size_t)idx], pw, msg == 0x041C);
      *result = 1;
      return true;
    }
    case 0x0407: {  // RB_SETPARENT: notify target override, returns prev
      const u64 prev = s.notify_parent;
      s.notify_parent = wp;
      d->notify_target_override = wp;
      *result = (i64)prev;
      return true;
    }
    case 0x0408: {  // RB_HITTEST (RBHITTESTINFO: pt@0 flags@8 iBand@12)
      *result = -1;
      if (!pw) return true;
      const i32 x = rdi32(p, 0), y = rdi32(p, 4);
      const std::vector<rb_rect> r = rb_layout(s, win_cx);
      wr32(pw, 8, 0x0001u);  // RBHT_NOWHERE
      wri32(pw, 12, -1);
      for (int i = 0; i < count; ++i) {
        const rb_rect& e = r[(size_t)i];
        if (e.y < 0 || x < e.x || x >= e.x + e.cx || y < e.y ||
            y >= e.y + e.cy)
          continue;
        const rb_band& b = s.bands[(size_t)i];
        u32 flags = 0x0003u;  // RBHT_CLIENT
        if (!(b.style & 0x100u) && x - e.x < 8) flags = 0x0004u;  // GRABBER
        else if (b.cx_header > 0 && x - e.x < b.cx_header)
          flags = 0x0002u;  // RBHT_CAPTION
        wr32(pw, 8, flags);
        wri32(pw, 12, i);
        *result = i;
        return true;
      }
      return true;
    }
    case 0x0409: {  // RB_GETRECT (wp = band, lp = RECT*)
      const i32 idx = (i32)wp;
      if (!pw || idx < 0 || idx >= count) return true;
      const rb_rect e = rb_layout(s, win_cx)[(size_t)idx];
      if (e.y < 0) { memset(pw, 0, 16); return true; }  // hidden: empty
      wri32(pw, 0, e.x); wri32(pw, 4, e.y);
      wri32(pw, 8, e.x + e.cx); wri32(pw, 12, e.y + e.cy);
      *result = 1;
      return true;
    }
    case 0x040C: *result = count; return true;  // RB_GETBANDCOUNT
    case 0x040D: {                              // RB_GETROWCOUNT
      const std::vector<rb_rect> r = rb_layout(s, win_cx);
      i32 rows = 0;
      for (const rb_rect& e : r)
        if (e.row + 1 > rows) rows = e.row + 1;
      *result = rows;
      return true;
    }
    case 0x040E: {  // RB_GETROWHEIGHT (wp = row)
      const std::vector<rb_rect> r = rb_layout(s, win_cx);
      i32 h = 0;
      for (const rb_rect& e : r)
        if (e.row == (i32)wp && e.cy > h) h = e.cy;
      *result = h;
      return true;
    }
    case 0x0410:  // RB_IDTOINDEX
      *result = -1;
      for (int i = 0; i < count; ++i)
        if (s.bands[(size_t)i].id == (u32)wp) { *result = i; break; }
      return true;
    case 0x0411: *result = (i64)s.tooltips; return true;
    case 0x0412: {  // RB_SETTOOLTIPS, returns previous
      const u64 prev = s.tooltips;
      s.tooltips = wp;
      *result = (i64)prev;
      return true;
    }
    case 0x0413: {  // RB_SETBKCOLOR
      const u32 prev = s.bk;
      s.bk = (u32)wp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x0414: *result = (i64)(i32)s.bk; return true;
    case 0x0415: {
      const u32 prev = s.text_color;
      s.text_color = (u32)wp;
      *result = (i64)(i32)prev;
      return true;
    }
    case 0x0416: *result = (i64)(i32)s.text_color; return true;
    case 0x0417: {  // RB_SIZETORECT: fit bands to the rect width
      if (!p || count == 0) return true;
      const i32 want = rdi32(p, 8) - rdi32(p, 0);
      if (want <= 0) return true;
      i32 total = 0;
      for (const rb_band& b : s.bands)
        if (!(b.style & 0x8u)) total += rb_band_width(b);
      // Absorb the delta in the last visible non-fixed band.
      for (int i = count - 1; i >= 0; --i) {
        rb_band& b = s.bands[(size_t)i];
        if ((b.style & 0x8u) || (b.style & 0x2u)) continue;  // hidden/fixed
        i32 nw = rb_band_width(b) + (want - total);
        const i32 floor_w = b.cx_min_child + b.cx_header;
        if (nw < floor_w) nw = floor_w;
        if (nw < 1) nw = 1;
        b.cx = nw;
        break;
      }
      layout_changed(nullptr, -1);
      *result = 1;
      return true;
    }
    case 0x0418: case 0x0419: case 0x041A:  // BEGINDRAG/ENDDRAG/DRAGMOVE
      log_line("comctl32: ReBarWindow32 RB_BEGINDRAG/ENDDRAG/DRAGMOVE -> "
               "FALSE (band drag UI unimplemented, not faked)");
      return true;
    case 0x041B: *result = rb_bar_height(s, win_cx); return true;
    case 0x041E: case 0x041F: {  // RB_MINIMIZEBAND / RB_MAXIMIZEBAND
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count) return true;
      rb_band& b = s.bands[(size_t)idx];
      if (msg == 0x041E) {
        const i32 w = b.cx_min_child + b.cx_header;
        b.cx = w > 0 ? w : 1;
      } else {
        b.cx = b.cx_ideal > 0 ? b.cx_ideal : rb_band_width(b);
      }
      layout_changed(&b, idx);
      *result = 1;
      return true;
    }
    case 0x0422: {  // RB_GETBANDBORDERS (wp = band, lp = RECT*)
      const i32 idx = (i32)wp;
      if (!pw || idx < 0 || idx >= count) return true;
      const i32 border = (style & 0x400u) ? 2 : 0;  // RBS_BANDBORDERS
      wri32(pw, 0, border); wri32(pw, 4, border);
      wri32(pw, 8, border); wri32(pw, 12, border);
      *result = 1;
      return true;
    }
    case 0x0423: {  // RB_SHOWBAND (wp = band, lp = show)
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count) return true;
      rb_band& b = s.bands[(size_t)idx];
      if (lp) b.style &= ~0x8u;
      else b.style |= 0x8u;
      layout_changed(&b, idx);
      *result = 1;
      return true;
    }
    case 0x0425: {  // RB_SETPALETTE, returns previous
      const u64 prev = s.palette;
      s.palette = wp;
      *result = (i64)prev;
      return true;
    }
    case 0x0426: *result = (i64)s.palette; return true;
    case 0x0427: {  // RB_MOVEBAND (wp = from, lp = to)
      const i32 from = (i32)wp;
      i32 to = (i32)lp;
      if (from < 0 || from >= count || to < 0 || to >= count) return true;
      if (from != to) {
        rb_band b = std::move(s.bands[(size_t)from]);
        s.bands.erase(s.bands.begin() + from);
        s.bands.insert(s.bands.begin() + to, std::move(b));
        layout_changed(&s.bands[(size_t)to], to);
      }
      *result = 1;
      return true;
    }
    case 0x0428:  // RB_GETBANDMARGINS: no theme margins in this model
      if (pw) memset(pw, 0, 16);
      *result = 1;
      return true;
    case 0x0429: {  // RB_SETEXTENDEDSTYLE (wp = mask, lp = style)
      const u32 prev = s.ex_style;
      const u32 mask = wp ? (u32)wp : 0xFFFFFFFFu;
      s.ex_style = (s.ex_style & ~mask) | ((u32)lp & mask);
      *result = prev;
      return true;
    }
    case 0x042A: *result = s.ex_style; return true;
    case 0x042B:  // RB_PUSHCHEVRON: no chevron UI exists
      log_line("comctl32: ReBarWindow32 RB_PUSHCHEVRON -> FALSE "
               "(chevron UI unimplemented, not faked)");
      return true;
    case 0x042C: {  // RB_SETBANDWIDTH (wp = band, lp = width)
      const i32 idx = (i32)wp;
      if (idx < 0 || idx >= count || (i32)lp < 0) return true;
      s.bands[(size_t)idx].cx = (i32)lp;
      layout_changed(&s.bands[(size_t)idx], idx);
      *result = 1;
      return true;
    }
    default:
      return false;
  }
}

// ---- IPAddress state -------------------------------------------------------
struct ip_state {
  u64 hwnd = 0;
  i32 value[4] = {-1, -1, -1, -1};  // -1 = blank field
  i32 range_lo[4] = {0, 0, 0, 0};
  i32 range_hi[4] = {255, 255, 255, 255};
  i32 focus = 0;
  i32 focus_start = -1;  // value when the field gained focus
  i32 typed = 0;         // digits typed since focus entry
};
std::vector<ip_state> g_ip_states;

ip_state* get_ip_locked(u64 hwnd, bool create) {
  for (auto& s : g_ip_states)
    if (s.hwnd == hwnd) return &s;
  if (!create) return nullptr;
  ip_state s;
  s.hwnd = hwnd;
  s.focus_start = s.value[0];
  g_ip_states.push_back(s);
  return &g_ip_states.back();
}
// NMIPADDRESS: hdr@0 iField@24 iValue@28.
void ip_leave_field(ip_state& s, defer* d) {
  if (s.value[s.focus] != s.focus_start) {
    u8* buf = queue_notify(d, -860);  // IPN_FIELDCHANGED
    if (buf) {
      wri32(buf, 24, s.focus);
      wri32(buf, 28, s.value[s.focus]);
    }
  }
}
void ip_move_focus(ip_state& s, i32 field, defer* d) {
  if (field == s.focus) return;
  ip_leave_field(s, d);
  s.focus = field;
  s.focus_start = s.value[field];
  s.typed = 0;
}

bool ip_handle(u64 hwnd, u32 msg, u64 wp, i64 lp, i64* result, defer* d) {
  ip_state& s = *get_ip_locked(hwnd, true);
  switch (msg) {
    case 0x0464:  // IPM_CLEARADDRESS
      for (int i = 0; i < 4; ++i) s.value[i] = -1;
      s.focus_start = -1;
      s.typed = 0;
      return true;
    case 0x0465:  // IPM_SETADDRESS (lp = MAKEIPADDRESS packed bytes)
      for (int i = 0; i < 4; ++i)
        s.value[i] = (i32)((lp >> (24 - 8 * i)) & 0xFF);
      s.focus_start = s.value[s.focus];
      s.typed = 0;
      *result = 1;
      return true;  // no IPN_FIELDCHANGED for programmatic set
    case 0x0466: {  // IPM_GETADDRESS (lp = DWORD*), returns nonblank count
      if (!lp) return true;
      u32 packed = 0;
      int nonblank = 0;
      for (int i = 0; i < 4; ++i) {
        if (s.value[i] >= 0) ++nonblank;
        packed |= (u32)(s.value[i] < 0 ? 0 : s.value[i]) << (24 - 8 * i);
      }
      *(u32*)(uintptr_t)lp = packed;
      *result = nonblank;
      return true;
    }
    case 0x0467: {  // IPM_SETRANGE (wp = field, lp = MAKELPARAM(lo,hi))
      const i32 field = (i32)wp;
      const i32 lo = (i32)(lp & 0xFF);
      const i32 hi = (i32)((lp >> 8) & 0xFF);
      if (field < 0 || field > 3 || lo > hi) {
        log_line("comctl32: SysIPAddress32 IPM_SETRANGE invalid -> FALSE");
        return true;
      }
      s.range_lo[field] = lo;
      s.range_hi[field] = hi;
      *result = 1;
      return true;
    }
    case 0x0468: {  // IPM_SETFOCUS (wp = field)
      const i32 field = (i32)wp;
      if (field < 0 || field > 3) return true;
      ip_move_focus(s, field, d);
      d->ip_set_focus = true;
      *result = 1;
      return true;
    }
    case 0x0469:  // IPM_ISBLANK
      *result = (s.value[0] < 0 && s.value[1] < 0 && s.value[2] < 0 &&
                 s.value[3] < 0)
                    ? 1
                    : 0;
      return true;
    case 0x0007:  // WM_SETFOCUS: begin a field edit session
      s.focus_start = s.value[s.focus];
      s.typed = 0;
      return true;
    case 0x0008:  // WM_KILLFOCUS: leaving the control ends the edit
      ip_leave_field(s, d);
      s.focus_start = s.value[s.focus];
      s.typed = 0;
      return true;
    case 0x0102: {  // WM_CHAR: real field editing
      const u32 ch = (u32)wp;
      if (ch >= '0' && ch <= '9') {
        const i32 digit = (i32)(ch - '0');
        const i32 next = s.typed == 0 ? digit
                                      : s.value[s.focus] * 10 + digit;
        if (next > s.range_hi[s.focus] || next > 255) {
          log_line("comctl32: SysIPAddress32 digit rejected (field "
                   "range exceeded, value unchanged)");
          return true;
        }
        s.value[s.focus] = next;
        ++s.typed;
        if (s.typed >= 3 && s.focus < 3) ip_move_focus(s, s.focus + 1, d);
      } else if (ch == '.' || ch == '\t') {
        if (s.focus < 3) ip_move_focus(s, s.focus + 1, d);
      } else if (ch == '\b') {
        if (s.typed > 0) {
          --s.typed;
          s.value[s.focus] = s.typed == 0 ? -1 : s.value[s.focus] / 10;
        } else if (s.focus > 0) {
          ip_move_focus(s, s.focus - 1, d);
        }
      }
      return true;
    }
    case 0x0100:  // WM_KEYDOWN: left/right move between fields
      if (wp == 0x25 && s.focus > 0) ip_move_focus(s, s.focus - 1, d);
      else if (wp == 0x27 && s.focus < 3) ip_move_focus(s, s.focus + 1, d);
      return true;
    default:
      return false;
  }
}

// WM_SETTEXT/WM_GETTEXT backing for ComboBoxEx (edit text) and
// IPAddress (dotted quad). Called from the proc outside the generic
// title path; each takes g_mu itself.
bool cbx_set_text(u64 hwnd, const u16* text) {
  std::lock_guard<std::mutex> lk(g_mu);
  cbx_state& s = *get_cbx_locked(hwnd, true);
  bool cb = false;
  s.edit_text = read_text(text, true, &cb);
  s.edit_changed = true;
  return true;
}
int cbx_get_text(u64 hwnd, u16* dst, int cap) {
  std::lock_guard<std::mutex> lk(g_mu);
  cbx_state& s = *get_cbx_locked(hwnd, true);
  write_text(s.edit_text, dst, cap, true);
  return (int)s.edit_text.size();
}
bool ip_set_text(u64 hwnd, const u16* text) {
  if (!text) return false;
  i32 fields[4];
  int n = 0;
  const u16* p = text;
  for (;;) {
    if (n >= 4 || *p < '0' || *p > '9') return false;
    i32 v = 0;
    while (*p >= '0' && *p <= '9') {
      v = v * 10 + (*p - '0');
      if (v > 255) return false;
      ++p;
    }
    fields[n++] = v;
    if (*p == 0) break;
    if (*p != '.') return false;
    ++p;
  }
  if (n != 4) return false;
  std::lock_guard<std::mutex> lk(g_mu);
  ip_state& s = *get_ip_locked(hwnd, true);
  for (int i = 0; i < 4; ++i) s.value[i] = fields[i];
  s.focus_start = s.value[s.focus];
  s.typed = 0;
  return true;
}
int ip_get_text(u64 hwnd, u16* dst, int cap) {
  i32 v[4];
  {
    std::lock_guard<std::mutex> lk(g_mu);
    ip_state& s = *get_ip_locked(hwnd, true);
    for (int i = 0; i < 4; ++i) v[i] = s.value[i];
  }
  char buf[32];
  snprintf(buf, sizeof(buf), "%s.%s.%s.%s",
           v[0] < 0 ? "" : std::to_string(v[0]).c_str(),
           v[1] < 0 ? "" : std::to_string(v[1]).c_str(),
           v[2] < 0 ? "" : std::to_string(v[2]).c_str(),
           v[3] < 0 ? "" : std::to_string(v[3]).c_str());
  u16 wide[32];
  copy_a(wide, 32, buf);
  return write_u16(wide, dst, cap);
}

// ---- Painting --------------------------------------------------------------
// WM_PAINT for ListView/ComboBoxEx/ReBar/IPAddress draws the real stored
// state into the window DC (BeginPaint/EndPaint). ListView report view
// draws the header row and item/subitem text at the same layout the
// geometry messages report; NM_CUSTOMDRAW stages and LVS_OWNERDRAWFIXED
// WM_DRAWITEM go to the parent, and callback/owner-data text is fetched
// with LVN_GETDISPINFOW. Snapshot under g_mu, draw outside it: parent
// callbacks may SendMessage the control.
i64 send_notify_to(u64 target, u64 hwnd, u8* buf) {
  if (!target) return 0;
  const i64 id = trt_GetWindowLongPtrW(hwnd, -12);  // GWL_ID
  wr64(buf, 0, hwnd);
  wr64(buf, 8, (u64)id);
  return trt_SendMessageW((void*)(uintptr_t)target, 0x004Eu, (u64)id,
                          (i64)(uintptr_t)buf);
}
void paint_fill(void* hdc, i32 x, i32 y, i32 cx, i32 cy, u32 color) {
  if (cx <= 0 || cy <= 0) return;
  void* brush = trt_CreateSolidBrush(color);
  const i32 rc[4] = {x, y, x + cx, y + cy};
  trt_FillRect(hdc, rc, brush);
  trt_DeleteObject(brush);
}
void paint_text(void* hdc, i32 x, i32 y, const ustr& text, u32 color,
                u32 bk) {
  if (text.empty()) return;
  trt_SetTextColor(hdc, color);
  trt_SetBkColor(hdc, bk);
  trt_SetBkMode(hdc, 1);  // TRANSPARENT
  trt_TextOutW(hdc, x, y, text.data(), (int)text.size());
}
void paint_border(void* hdc, i32 cx, i32 cy) {
  paint_fill(hdc, 0, 0, cx, 1, 0x808080u);
  paint_fill(hdc, 0, cy - 1, cx, 1, 0x808080u);
  paint_fill(hdc, 0, 0, 1, cy, 0x808080u);
  paint_fill(hdc, cx - 1, 0, 1, cy, 0x808080u);
}

void paint_listview(u64 hwnd, u32 style, const trt_window_info& info) {
  lv_state snap;
  u64 notify_target = info.parent;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    snap = *get_lv_locked(hwnd, style, true);
    control* c = get_locked(hwnd, K_LISTVIEW);
    if (c && c->notify) notify_target = c->notify;
  }
  const i32 win_cx = info.cx > 0 ? info.cx : 0;
  const i32 win_cy = info.cy > 0 ? info.cy : 0;
  u8 ps[72] = {};
  void* hdc = trt_BeginPaint((void*)(uintptr_t)hwnd, ps);
  if (!hdc) return;
  const u32 bk = snap.bk == 0xFFFFFFFFu ? 0xFFFFFFu : snap.bk;
  paint_fill(hdc, 0, 0, win_cx, win_cy, bk);
  const bool header = lv_has_header(style, snap.view, snap.cols.size());
  const i32 header_h = header ? k_lv_header_h : 0;
  // Column x offsets in display order.
  std::vector<i32> col_x(snap.cols.size(), 0);
  i32 total_cx = 0;
  if (snap.view == 1) {
    lv_fix_col_order(snap);
    for (i32 ci : snap.col_order) {
      col_x[(size_t)ci] = total_cx;
      total_cx += lv_col_paint_cx(snap.cols[(size_t)ci]);
    }
  }
  if (header) {
    paint_fill(hdc, 0, 0, win_cx, header_h, 0xF0F0F0u);
    for (size_t i = 0; i < snap.cols.size(); ++i)
      paint_text(hdc, col_x[i] + 4, 2, snap.cols[i].text, 0, 0xF0F0F0u);
  }
  // Resolve callback / owner-data text through LVN_GETDISPINFOW.
  const int rows = win_cy > header_h
                       ? (win_cy - header_h) / k_lv_row_h + 1
                       : (int)snap.items.size();
  const int visible = rows < (int)snap.items.size()
                          ? rows
                          : (int)snap.items.size();
  for (int i = 0; i < visible; ++i) {
    lv_item& it = snap.items[(size_t)i];
    const int subs = snap.view == 1 ? (int)snap.cols.size() : 1;
    for (int sub = 0; sub < subs; ++sub) {
      const bool callback =
          sub < (int)it.subs.size() && it.subs[(size_t)sub].text_callback;
      const bool owner_empty =
          snap.virtual_mode &&
          (sub >= (int)it.subs.size() || it.subs[(size_t)sub].text.empty());
      if (!callback && !owner_empty) continue;
      if (!notify_target) continue;
      u16 text_buf[256] = {};
      u8 nm[24 + 88] = {};
      wr32(nm, 16, (u32)-177);  // LVN_GETDISPINFOW
      u8* item = nm + 24;
      wr32(item, 0, 0x0001u);  // LVIF_TEXT
      wri32(item, 4, i);
      wri32(item, 8, sub);
      wr64(item, 24, (u64)(uintptr_t)text_buf);
      wri32(item, 32, 256);
      send_notify_to(notify_target, hwnd, nm);
      lv_ensure_sub(it, sub);
      bool cb = false;
      it.subs[(size_t)sub].text = read_text(text_buf, true, &cb);
      it.subs[(size_t)sub].text_callback = false;
    }
  }
  // Custom-draw prepaint stage.
  auto custom_draw = [&](u32 stage, i32 item_idx, i32 sub, i32 x, i32 y,
                         i32 cx, i32 cy, u32 item_state, i64 lparam,
                         u32* clr_text, u32* clr_bk) -> i64 {
    u8 nm[120] = {};
    wr32(nm, 16, (u32)-12);  // NM_CUSTOMDRAW
    wr32(nm, 24, stage);     // dwDrawStage
    wr64(nm, 32, (u64)(uintptr_t)hdc);
    wri32(nm, 40, x); wri32(nm, 44, y);
    wri32(nm, 48, x + cx); wri32(nm, 52, y + cy);
    wr64(nm, 56, (u64)(i64)item_idx);  // dwItemSpec
    wr32(nm, 64, item_state);          // uItemState
    wr64(nm, 72, (u64)lparam);         // lItemlParam
    wr32(nm, 80, *clr_text);           // clrText
    wr32(nm, 84, *clr_bk);             // clrTextBk
    wri32(nm, 88, sub);                // iSubItem
    const i64 rc = send_notify_to(notify_target, hwnd, nm);
    *clr_text = rd32(nm, 80);
    *clr_bk = rd32(nm, 84);
    return rc;
  };
  u32 cd_text = snap.text_color;
  u32 cd_bk = snap.text_bk == 0xFFFFFFFFu ? bk : snap.text_bk;
  i64 pre = 0;
  if (notify_target)
    pre = custom_draw(0x1u, -1, 0, 0, 0, win_cx, win_cy, 0, 0, &cd_text,
                      &cd_bk);  // CDDS_PREPAINT
  const bool owner_draw = (style & 0x0400u) != 0;  // LVS_OWNERDRAWFIXED
  if (!(pre & 0x4u)) {                             // !CDRF_SKIPDEFAULT
    for (int i = 0; i < visible; ++i) {
      const lv_item& it = snap.items[(size_t)i];
      const i32 y = header_h + i * k_lv_row_h;
      const bool selected = (it.state & 0x2u) != 0;
      const u32 row_bk = selected ? 0xD77800u : bk;  // highlight-ish blue
      const i32 row_cx = snap.view == 1 && total_cx > 0 ? total_cx : win_cx;
      if (selected) {
        const i32 hl_cx = (snap.ex_style & 0x20u) ? row_cx
                          : snap.cols.empty()    ? win_cx
                                                 : lv_col_paint_cx(snap.cols[0]);
        paint_fill(hdc, 0, y, hl_cx, k_lv_row_h, row_bk);
      }
      if (owner_draw && notify_target) {
        // DRAWITEMSTRUCT: CtlType@0 CtlID@4 itemID@8 itemAction@12
        // itemState@16 hwndItem@24 hDC@32 rcItem@40 itemData@56.
        u8 dis[64] = {};
        wr32(dis, 0, 102);  // ODT_LISTVIEW
        wr32(dis, 4, (u32)trt_GetWindowLongPtrW(hwnd, -12));
        wri32(dis, 8, i);
        wr32(dis, 12, 1);  // ODA_DRAWENTIRE
        wr32(dis, 16, (selected ? 0x1u : 0u) |
                          ((it.state & 0x1u) ? 0x10u : 0u));
        wr64(dis, 24, hwnd);
        wr64(dis, 32, (u64)(uintptr_t)hdc);
        wri32(dis, 40, 0); wri32(dis, 44, y);
        wri32(dis, 48, row_cx); wri32(dis, 52, y + k_lv_row_h);
        wr64(dis, 56, (u64)it.lparam);
        trt_SendMessageW((void*)(uintptr_t)notify_target, 0x002Bu,
                         (u64)trt_GetWindowLongPtrW(hwnd, -12),
                         (i64)(uintptr_t)dis);  // WM_DRAWITEM
        continue;
      }
      u32 item_text = selected ? 0xFFFFFFu : cd_text;
      u32 item_bk = row_bk;
      if (pre & 0x20u) {  // CDRF_NOTIFYITEMDRAW
        const u32 state = (selected ? 0x1u : 0u) |
                          ((it.state & 0x1u) ? 0x10u : 0u);
        const i64 rc = custom_draw(0x10001u, i, 0, 0, y, row_cx,
                                   k_lv_row_h, state, it.lparam,
                                   &item_text, &item_bk);
        if (rc & 0x4u) continue;  // CDRF_SKIPDEFAULT for this item
      }
      const int subs = snap.view == 1 ? (int)snap.cols.size() : 1;
      for (int sub = 0; sub < subs; ++sub) {
        if (sub >= (int)it.subs.size()) continue;
        const i32 x = snap.view == 1 ? col_x[(size_t)sub] : 0;
        u32 sub_text = item_text, sub_bk = item_bk;
        if ((pre & 0x20u) && sub > 0) {
          // Subitem stage only when the parent asked via item stage;
          // reusing NOTIFYSUBITEMDRAW bit from prepaint is the common
          // pattern, so gate on it here as well.
          const i32 cx = lv_col_paint_cx(snap.cols[(size_t)sub]);
          const i64 rc = custom_draw(0x30001u, i, sub, x, y, cx,
                                     k_lv_row_h, selected ? 0x1u : 0u,
                                     it.lparam, &sub_text, &sub_bk);
          if (rc & 0x4u) continue;
        }
        paint_text(hdc, x + 4, y + 1, it.subs[(size_t)sub].text, sub_text,
                   sub_bk);
      }
      if (snap.ex_style & 0x1u)  // LVS_EX_GRIDLINES
        paint_fill(hdc, 0, y + k_lv_row_h - 1, row_cx, 1, 0xD4D0C8u);
    }
  }
  if ((pre & 0x10u) && notify_target)  // CDRF_NOTIFYPOSTPAINT
    custom_draw(0x2u, -1, 0, 0, 0, win_cx, win_cy, 0, 0, &cd_text, &cd_bk);
  trt_EndPaint((void*)(uintptr_t)hwnd, ps);
}

void paint_comboex(u64 hwnd, const trt_window_info& info) {
  cbx_state snap;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    snap = *get_cbx_locked(hwnd, true);
  }
  const i32 win_cx = info.cx > 0 ? info.cx : 0;
  const i32 win_cy = info.cy > 0 ? info.cy : 0;
  u8 ps[72] = {};
  void* hdc = trt_BeginPaint((void*)(uintptr_t)hwnd, ps);
  if (!hdc) return;
  paint_fill(hdc, 0, 0, win_cx, win_cy, 0xFFFFFFu);
  paint_border(hdc, win_cx, win_cy);
  i32 x = 4;
  if (snap.cursel >= 0 && snap.cursel < (int)snap.items.size()) {
    const cbx_item& it = snap.items[(size_t)snap.cursel];
    x += it.indent * 8;
    if (snap.imagelist && it.image >= 0 && !(snap.ex_style & 0x1u)) {
      trt_ImageList_Draw((void*)(uintptr_t)snap.imagelist, it.image, hdc, x,
                         2, 0);
      x += 20;
    }
  }
  paint_text(hdc, x, 2, snap.edit_text, 0, 0xFFFFFFu);
  if (win_cx > 16) {  // dropdown button
    paint_fill(hdc, win_cx - 16, 1, 15, win_cy - 2, 0xF0F0F0u);
    ustr arrow;
    arrow.push_back((u16)'v');
    paint_text(hdc, win_cx - 12, 2, arrow, 0, 0xF0F0F0u);
  }
  trt_EndPaint((void*)(uintptr_t)hwnd, ps);
}

void paint_rebar(u64 hwnd, const trt_window_info& info) {
  rb_state snap;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    snap = *get_rb_locked(hwnd, true);
  }
  const i32 win_cx = info.cx > 0 ? info.cx : 0;
  const i32 win_cy = info.cy > 0 ? info.cy : 0;
  u8 ps[72] = {};
  void* hdc = trt_BeginPaint((void*)(uintptr_t)hwnd, ps);
  if (!hdc) return;
  const u32 bk = snap.bk == 0xFFFFFFFFu ? 0xF0F0F0u : snap.bk;
  paint_fill(hdc, 0, 0, win_cx, win_cy, bk);
  const std::vector<rb_rect> rects = rb_layout(snap, win_cx);
  for (size_t i = 0; i < snap.bands.size(); ++i) {
    const rb_rect& e = rects[i];
    if (e.y < 0) continue;
    const rb_band& b = snap.bands[i];
    const u32 band_bk = b.clr_back == 0xFFFFFFFFu ? bk : b.clr_back;
    if (band_bk != bk) paint_fill(hdc, e.x, e.y, e.cx, e.cy, band_bk);
    if (!(b.style & 0x100u))  // gripper (not RBBS_NOGRIPPER)
      paint_fill(hdc, e.x + 2, e.y + 3, 3, e.cy - 6, 0xA0A0A0u);
    if (!(b.style & 0x400u))  // not RBBS_HIDETITLE
      paint_text(hdc, e.x + 8, e.y + 3, b.text, b.clr_fore, band_bk);
    // The band child window paints itself; nothing drawn for it here.
  }
  trt_EndPaint((void*)(uintptr_t)hwnd, ps);
}

void paint_ipaddress(u64 hwnd, const trt_window_info& info) {
  ip_state snap;
  {
    std::lock_guard<std::mutex> lk(g_mu);
    snap = *get_ip_locked(hwnd, true);
  }
  const i32 win_cx = info.cx > 0 ? info.cx : 0;
  const i32 win_cy = info.cy > 0 ? info.cy : 0;
  u8 ps[72] = {};
  void* hdc = trt_BeginPaint((void*)(uintptr_t)hwnd, ps);
  if (!hdc) return;
  paint_fill(hdc, 0, 0, win_cx, win_cy, 0xFFFFFFu);
  paint_border(hdc, win_cx, win_cy);
  const i32 field_cx = win_cx / 4;
  for (int i = 0; i < 4; ++i) {
    if (snap.value[i] >= 0) {
      char buf[8];
      snprintf(buf, sizeof(buf), "%d", snap.value[i]);
      ustr text;
      for (int j = 0; buf[j]; ++j) text.push_back((u16)buf[j]);
      paint_text(hdc, i * field_cx + 4, 2, text, 0, 0xFFFFFFu);
    }
    if (i < 3) {
      ustr dot;
      dot.push_back((u16)'.');
      paint_text(hdc, (i + 1) * field_cx - 4, 2, dot, 0, 0xFFFFFFu);
    }
  }
  trt_EndPaint((void*)(uintptr_t)hwnd, ps);
}

void paint_control(u64 hwnd, int k, u32 style, const trt_window_info& info) {
  if (k == K_LISTVIEW) paint_listview(hwnd, style, info);
  else if (k == K_COMBOEX) paint_comboex(hwnd, info);
  else if (k == K_REBAR) paint_rebar(hwnd, info);
  else if (k == K_IPADDR) paint_ipaddress(hwnd, info);
}

// Drop LV/TV/CBX/RB/IP state for a destroyed window (forget_locked).
void forget_lv_tv_locked(u64 hwnd) {
  for (size_t i = 0; i < g_cbx_states.size(); ++i)
    if (g_cbx_states[i].hwnd == hwnd) {
      g_cbx_states.erase(g_cbx_states.begin() + (int)i);
      break;
    }
  for (size_t i = 0; i < g_rb_states.size(); ++i)
    if (g_rb_states[i].hwnd == hwnd) {
      g_rb_states.erase(g_rb_states.begin() + (int)i);
      break;
    }
  for (size_t i = 0; i < g_ip_states.size(); ++i)
    if (g_ip_states[i].hwnd == hwnd) {
      g_ip_states.erase(g_ip_states.begin() + (int)i);
      break;
    }
  for (size_t i = 0; i < g_lv_states.size(); ++i)
    if (g_lv_states[i].hwnd == hwnd) {
      g_lv_states.erase(g_lv_states.begin() + (int)i);
      break;
    }
  for (size_t i = 0; i < g_tv_states.size(); ++i)
    if (g_tv_states[i].hwnd == hwnd) {
      g_tv_states.erase(g_tv_states.begin() + (int)i);
      break;
    }
}

}  // extern "C++" slice 4b
}  // namespace ctl

// The control state proc. Also the GWL_WNDPROC value control windows are
// created with, so CallWindowProc(prev) from a guest replacement lands here.
i64 TRT_GUEST_ABI trt_comctl_control_proc(void* hwnd_v, u32 msg, u64 wp,
                                           i64 lp) {
  const u64 hwnd = (u64)(uintptr_t)hwnd_v;
  trt_window_info info;
  int k = ctl::K_NONE;
  if (trt_user32_window_info(hwnd, &info)) k = ctl::kind_of(info.class_name);
  if (k == ctl::K_NONE) return trt_DefWindowProcW(hwnd_v, msg, wp, lp);

  // ComboBoxEx/IPAddress window text is the edit text / dotted quad,
  // backed by their own records (paint reads the same store).
  if (msg == 0x000Cu && k == ctl::K_COMBOEX) {
    ctl::cbx_set_text(hwnd, (const u16*)(uintptr_t)lp);
    trt_SetWindowTextW(hwnd_v, (const u16*)(uintptr_t)lp);
    return 1;
  }
  if (msg == 0x000Cu && k == ctl::K_IPADDR) {
    if (!ctl::ip_set_text(hwnd, (const u16*)(uintptr_t)lp)) {
      log_line("comctl32: SysIPAddress32 WM_SETTEXT not a dotted quad "
               "-> 0, fields unchanged");
      return 0;
    }
    trt_SetWindowTextW(hwnd_v, (const u16*)(uintptr_t)lp);
    return 1;
  }
  if (msg == 0x000Du && k == ctl::K_COMBOEX)
    return ctl::cbx_get_text(hwnd, (u16*)(uintptr_t)lp, (int)wp);
  if (msg == 0x000Du && k == ctl::K_IPADDR)
    return ctl::ip_get_text(hwnd, (u16*)(uintptr_t)lp, (int)wp);
  if (msg == 0x000Eu && (k == ctl::K_COMBOEX || k == ctl::K_IPADDR)) {
    u16 tmp[64] = {};
    return k == ctl::K_COMBOEX ? ctl::cbx_get_text(hwnd, tmp, 64)
                               : ctl::ip_get_text(hwnd, tmp, 64);
  }
  // Window-text messages go through the user32 title record (the same
  // store GetWindowTextW reads), never a private copy that could drift.
  if (msg == 0x000Cu) {  // WM_SETTEXT
    trt_SetWindowTextW(hwnd_v, (const u16*)(uintptr_t)lp);
    return 1;
  }
  if (msg == 0x000Du) {  // WM_GETTEXT
    u16 title[64] = {};
    trt_GetWindowTextW(hwnd, title, 64);
    return ctl::write_u16(title, (u16*)(uintptr_t)lp, (int)wp);
  }
  if (msg == 0x000Eu) {  // WM_GETTEXTLENGTH
    u16 title[64] = {};
    return trt_GetWindowTextW(hwnd, title, 64);
  }
  if (msg == 0x0081u) return 1;  // WM_NCCREATE
  if (msg == 0x0001u || msg == 0x0002u) return 0;  // WM_CREATE/DESTROY
  if (msg == 0x000Fu) {  // WM_PAINT
    // Remainder kinds + ListView draw their real state; the slice-4a
    // kinds still draw nothing (no fake pixels).
    if (k == ctl::K_LISTVIEW || k == ctl::K_COMBOEX || k == ctl::K_REBAR ||
        k == ctl::K_IPADDR) {
      const u32 paint_style =
          (u32)trt_GetWindowLongPtrW(hwnd, -16 /*GWL_STYLE*/);
      ctl::paint_control(hwnd, k, paint_style, info);
    }
    return 0;
  }
  if (msg == 0x0014u) return 0;  // WM_ERASEBKGND: parent may erase

  u64 buddy_to_update = 0;
  i32 buddy_pos = 0;
  i64 result = 0;
  bool handled = true;
  ctl::defer defer_state;
  // Window style (LVS_OWNERDATA/view) read before g_mu: the gap TU slot
  // table has its own lock and must not be entered under ours.
  const u32 ctl_style =
      (k == ctl::K_LISTVIEW || k == ctl::K_TREEVIEW || k == ctl::K_COMBOEX ||
       k == ctl::K_REBAR || k == ctl::K_IPADDR)
          ? (u32)trt_GetWindowLongPtrW(hwnd, -16 /*GWL_STYLE*/)
          : 0;
  u64 notify_target = info.parent;
  {
    std::lock_guard<std::mutex> lk(ctl::g_mu);
    ctl::control* cp = ctl::get_locked(hwnd, k);
    if (!cp) return 0;
    ctl::control& c = *cp;
    if (c.notify) notify_target = c.notify;  // CCM_SETNOTIFYWINDOW
    const i32 lo16 = (i32)(i16)(lp & 0xFFFF);
    const i32 hi16 = (i32)(i16)((lp >> 16) & 0xFFFF);
    switch (msg) {
      // CCM_* common to all common controls
      case 0x2001: {  // CCM_SETBKCOLOR
        const u32 prev = c.bk_color;
        c.bk_color = (u32)wp;
        // Keep the LV/TV background store in sync with the common one.
        if (k == ctl::K_LISTVIEW)
          ctl::get_lv_locked(hwnd, ctl_style, true)->bk = (u32)wp;
        if (k == ctl::K_TREEVIEW)
          ctl::get_tv_locked(hwnd, true)->bk = (u32)wp;
        result = (i64)(i32)prev;
        break;
      }
      case 0x2005: c.unicode_fmt = wp ? 1 : 0; result = 1; break;
      case 0x2006: result = c.unicode_fmt; break;
      case 0x2007: { const u32 p = c.version; c.version = (u32)wp; result = p; break; }
      case 0x2008: result = c.version; break;
      case 0x2009: c.notify = wp; break;
      case 0x0030: c.font = wp; break;       // WM_SETFONT (store only)
      case 0x0031: result = (i64)c.font; break;  // WM_GETFONT
      default: handled = false; break;
    }
    if (!handled) {
      handled = true;
      if (k == ctl::K_PROGRESS) {
        switch (msg) {
          case 0x0401: {  // PBM_SETRANGE
            result = (i64)(u32)((u16)c.lo | ((u32)(u16)c.hi << 16));
            c.lo = lo16; c.hi = hi16; c.pos = ctl::clamp_pos(c, c.pos);
            break;
          }
          case 0x0406:  // PBM_SETRANGE32
            c.lo = (i32)wp; c.hi = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos);
            break;
          case 0x0402: {  // PBM_SETPOS
            const i32 prev = c.pos;
            c.pos = ctl::clamp_pos(c, (i32)wp);
            result = prev;
            break;
          }
          case 0x0403: {  // PBM_DELTAPOS
            const i32 prev = c.pos;
            c.pos = ctl::clamp_pos(c, c.pos + (i32)wp);
            result = prev;
            break;
          }
          case 0x0404: { const i32 p = c.step; c.step = (i32)wp; result = p; break; }
          case 0x0405: {  // PBM_STEPIT (wraps to lo past hi, like Windows)
            const i32 prev = c.pos;
            i32 next = c.pos + c.step;
            if (next > c.hi) next = c.lo + (next - c.hi);
            c.pos = ctl::clamp_pos(c, next);
            result = prev;
            break;
          }
          case 0x0407:  // PBM_GETRANGE
            if (lp) {
              i32* r = (i32*)(uintptr_t)lp;
              r[0] = c.lo; r[1] = c.hi;
            }
            result = wp ? c.lo : c.hi;
            break;
          case 0x0408: result = c.pos; break;  // PBM_GETPOS
          case 0x0409: { const u32 p = c.bar_color; c.bar_color = (u32)wp; result = (i64)(i32)p; break; }
          case 0x040A: c.marquee = wp ? 1 : 0; result = 1; break;  // PBM_SETMARQUEE (state only)
          case 0x040D: result = c.step; break;
          case 0x040E: result = (i64)(i32)c.bk_color; break;
          case 0x040F: result = (i64)(i32)c.bar_color; break;
          case 0x0410: { const u32 p = c.ctl_state; c.ctl_state = (u32)wp; result = p; break; }
          case 0x0411: result = c.ctl_state; break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_TRACKBAR) {
        switch (msg) {
          case 0x0400: result = c.pos; break;             // TBM_GETPOS
          case 0x0401: result = c.lo; break;
          case 0x0402: result = c.hi; break;
          case 0x0405: c.pos = ctl::clamp_pos(c, (i32)lp); break;  // TBM_SETPOS
          case 0x0406: c.lo = lo16; c.hi = hi16; c.pos = ctl::clamp_pos(c, c.pos); break;
          case 0x0407: c.lo = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos); break;
          case 0x0408: c.hi = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos); break;
          case 0x040A: c.sel_lo = lo16; c.sel_hi = hi16; break;  // TBM_SETSEL
          case 0x040B: c.sel_lo = (i32)lp; break;
          case 0x040C: c.sel_hi = (i32)lp; break;
          case 0x040E: result = 0; break;  // TBM_GETPTICS: no tic array stored
          case 0x040F: {  // TBM_GETTICPOS
            const i32 idx = (i32)wp;
            const i32 freq = c.tic_freq > 0 ? c.tic_freq : 1;
            result = (idx < 0 || c.lo + idx * freq > c.hi) ? -1 : c.lo + idx * freq;
            break;
          }
          case 0x0410: {  // TBM_GETNUMTICS
            const i32 freq = c.tic_freq > 0 ? c.tic_freq : 1;
            result = (c.hi >= c.lo) ? (c.hi - c.lo) / freq + 1 : 0;
            break;
          }
          case 0x0411: result = c.sel_lo; break;
          case 0x0412: result = c.sel_hi; break;
          case 0x0413: c.sel_lo = c.sel_hi = c.lo; break;  // TBM_CLEARSEL
          case 0x0414: c.tic_freq = (i32)wp; break;        // TBM_SETTICFREQ
          case 0x0415: { const i32 p = c.page; c.page = (i32)lp; result = p; break; }
          case 0x0416: result = c.page; break;
          case 0x0417: { const i32 p = c.line; c.line = (i32)lp; result = p; break; }
          case 0x0418: result = c.line; break;
          case 0x0419: case 0x041A:  // thumb/channel rect: no geometry drawn
            if (lp) memset((void*)(uintptr_t)lp, 0, 16);
            break;
          case 0x041B: c.thumb_len = (i32)wp; break;
          case 0x041C: result = c.thumb_len; break;
          case 0x041D: c.tooltips = wp; break;
          case 0x041E: result = (i64)c.tooltips; break;
          case 0x0420:  // TBM_SETBUDDY (wp TRUE = left buddy)
            if (wp) c.buddy_left = lp; else c.buddy = lp;
            result = lp;
            break;
          case 0x0421: result = (i64)(wp ? c.buddy_left : c.buddy); break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_UPDOWN) {
        switch (msg) {
          case 0x0465: c.lo = hi16; c.hi = lo16; c.pos = ctl::clamp_pos(c, c.pos); break;  // UDM_SETRANGE (upper in low word)
          case 0x0466: result = (i64)(u32)((u16)c.hi | ((u32)(u16)c.lo << 16)); break;    // UDM_GETRANGE
          case 0x046F: c.lo = (i32)wp; c.hi = (i32)lp; c.pos = ctl::clamp_pos(c, c.pos); break;  // SETRANGE32 (wp=lower)
          case 0x0470:  // UDM_GETRANGE32
            if (wp) *(i32*)(uintptr_t)wp = c.lo;
            if (lp) *(i32*)(uintptr_t)lp = c.hi;
            break;
          case 0x0467: case 0x0471: {  // UDM_SETPOS / SETPOS32
            const i32 prev = c.pos;
            c.pos = ctl::clamp_pos(c, (i32)lp);
            result = prev;
            buddy_to_update = c.buddy; buddy_pos = c.pos;
            break;
          }
          case 0x0468: result = (i64)(u32)(u16)c.pos; break;  // UDM_GETPOS
          case 0x0472: result = c.pos; break;                 // UDM_GETPOS32
          case 0x0469: { const u64 p = c.buddy; c.buddy = wp; result = (i64)p; break; }
          case 0x046A: result = (i64)c.buddy; break;
          case 0x046D: { const i32 p = c.line; c.line = (i32)wp; result = p; break; }  // UDM_SETBASE (stored in line)
          case 0x046E: result = c.line ? c.line : 10; break;                            // UDM_GETBASE
          default: handled = false; break;
        }
      } else if (k == ctl::K_STATUS) {
        const int part = (int)(wp & 0xFF);
        switch (msg) {
          case 0x0401: case 0x040B: {  // SB_SETTEXTA/W
            if (part >= 0 && part < 32) {
              if (msg == 0x040B) ctl::copy_u16(c.part_text[part], 48, (const u16*)(uintptr_t)lp);
              else ctl::copy_a(c.part_text[part], 48, (const char*)(uintptr_t)lp);
              if (part >= c.part_count) c.part_count = part + 1;
              result = 1;
            }
            break;
          }
          case 0x0402: case 0x040C: {  // SB_GETTEXTA/W
            if (part >= 0 && part < 32 && lp) {
              const int n = (msg == 0x040C)
                  ? ctl::write_u16(c.part_text[part], (u16*)(uintptr_t)lp, 48)
                  : ctl::write_a(c.part_text[part], (char*)(uintptr_t)lp, 48);
              result = n;
            }
            break;
          }
          case 0x0403: case 0x040D:  // SB_GETTEXTLENGTHA/W
            result = (part >= 0 && part < 32) ? ctl::u16_len(c.part_text[part]) : 0;
            break;
          case 0x0404: {  // SB_SETPARTS
            const int n = (int)wp;
            const i32* arr = (const i32*)(uintptr_t)lp;
            if (n > 0 && n <= 32 && arr) {
              for (int i = 0; i < n; ++i) c.parts[i] = arr[i];
              c.part_count = n;
              result = 1;
            }
            break;
          }
          case 0x0406: {  // SB_GETPARTS
            const int n = (int)wp;
            i32* arr = (i32*)(uintptr_t)lp;
            if (arr) for (int i = 0; i < n && i < c.part_count; ++i) arr[i] = c.parts[i];
            result = c.part_count;
            break;
          }
          case 0x0407:  // SB_GETBORDERS: no drawn borders
            if (lp) { i32* b = (i32*)(uintptr_t)lp; b[0] = b[1] = b[2] = 0; }
            result = 1;
            break;
          case 0x0408: c.min_height = (i32)wp; break;  // SB_SETMINHEIGHT
          case 0x0409: c.simple = wp ? 1 : 0; break;   // SB_SIMPLE
          case 0x040A:  // SB_GETRECT: no geometry drawn
            if (lp) memset((void*)(uintptr_t)lp, 0, 16);
            result = (part >= 0 && part < c.part_count) ? 1 : 0;
            break;
          case 0x040E: result = c.simple; break;       // SB_ISSIMPLE
          default: handled = false; break;
        }
      } else if (k == ctl::K_TAB || k == ctl::K_HEADER) {
        const bool header = (k == ctl::K_HEADER);
        if (header) {
          switch (msg) {
            case 0x1200: result = c.item_count; break;
            case 0x1201: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, true, false); break;
            case 0x120A: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, true, true); break;
            case 0x1202: result = ctl::item_delete(c, (int)wp); break;
            case 0x1203: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, true, false); break;
            case 0x120B: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, true, true); break;
            case 0x1204: case 0x120C: {  // HDM_SETITEMA/W = delete+insert at idx
              const int idx = (int)wp;
              if (idx >= 0 && idx < c.item_count) {
                const int saved = c.cursel;
                ctl::item_delete(c, idx);
                result = ctl::item_insert(c, idx, (const u8*)(uintptr_t)lp, true, msg == 0x120C) >= 0;
                c.cursel = saved;
              }
              break;
            }
            case 0x1208: { const u64 p = c.imagelist; c.imagelist = wp; result = (i64)p; break; }
            case 0x1209: result = (i64)c.imagelist; break;
            case 0x120F: result = (wp < (u64)c.item_count) ? (i64)wp : -1; break;  // ORDERTOINDEX (no reorder stored)
            case 0x1210: result = 0; break;  // CREATEDRAGIMAGE: no image, NULL is honest
            default: handled = false; break;
          }
        } else {
          switch (msg) {
            case 0x1302: result = (i64)c.imagelist; break;
            case 0x1303: { const u64 p = c.imagelist; c.imagelist = wp; result = (i64)p; break; }
            case 0x1304: result = c.item_count; break;
            case 0x1305: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, false, false); break;
            case 0x133C: result = ctl::item_get(c, (int)wp, (u8*)(uintptr_t)lp, false, true); break;
            case 0x1307: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, false, false); break;
            case 0x133E: result = ctl::item_insert(c, (int)wp, (const u8*)(uintptr_t)lp, false, true); break;
            case 0x1306: case 0x133D: {
              const int idx = (int)wp;
              if (idx >= 0 && idx < c.item_count) {
                const int saved = c.cursel;
                ctl::item_delete(c, idx);
                result = ctl::item_insert(c, idx, (const u8*)(uintptr_t)lp, false, msg == 0x133D) >= 0;
                c.cursel = saved;
              }
              break;
            }
            case 0x1308: result = ctl::item_delete(c, (int)wp); break;
            case 0x1309: c.item_count = 0; c.cursel = -1; result = 1; break;
            case 0x130B: result = c.cursel; break;  // TCM_GETCURSEL
            case 0x130C: {  // TCM_SETCURSEL (no TCN_SELCHANGE: programmatic)
              const int prev = c.cursel;
              if ((int)wp >= -1 && (int)wp < c.item_count) c.cursel = (int)wp;
              result = prev;
              break;
            }
            case 0x132C: result = c.item_count ? 1 : 0; break;  // GETROWCOUNT (single row stored)
            case 0x132D: result = (i64)c.tooltips; break;
            case 0x132E: c.tooltips = wp; break;
            case 0x132F: result = c.cursel; break;  // GETCURFOCUS mirrors selection
            case 0x1330: { const int p = c.cursel; if ((int)wp >= 0 && (int)wp < c.item_count) c.cursel = (int)wp; result = p; break; }
            case 0x1332: c.cursel = -1; break;      // DESELECTALL
            default: handled = false; break;
          }
        }
      } else if (k == ctl::K_TOOLTIP) {
        // TOOLINFO x64: cbSize@0 uFlags@4 hwnd@8 uId@16 rect@24 hinst@40
        // lpszText@48 lParam@56. LPSTR_TEXTCALLBACK == (void*)-1.
        const u8* ti = (const u8*)(uintptr_t)lp;
        switch (msg) {
          case 0x0401: c.tool_active = wp ? 1 : 0; break;  // TTM_ACTIVATE (never shown)
          case 0x0403:  // TTM_SETDELAYTIME (wp = TTDT_*)
            if (wp < 4) c.delay[wp] = (i32)lp;
            break;
          case 0x0415: result = (wp < 4) ? c.delay[wp] : 0; break;
          case 0x0404: case 0x0432: {  // TTM_ADDTOOLA/W
            if (!ti) break;
            const u64 th = *(const u64*)(ti + 8);
            const u64 uid = *(const u64*)(ti + 16);
            bool dup = false;
            for (int i = 0; i < 32; ++i)
              if (c.tools[i].used && c.tools[i].hwnd == th && c.tools[i].uid == uid) dup = true;
            if (dup) break;
            for (int i = 0; i < 32; ++i) {
              if (c.tools[i].used) continue;
              ctl::tool& t = c.tools[i];
              memset(&t, 0, sizeof(t));
              t.hwnd = th; t.uid = uid; t.used = 1;
              const void* txt = *(void* const*)(ti + 48);
              if (txt && txt != (const void*)-1) {
                if (msg == 0x0432) ctl::copy_u16(t.text, 48, (const u16*)txt);
                else ctl::copy_a(t.text, 48, (const char*)txt);
              }
              ++c.tool_count;
              result = 1;
              break;
            }
            break;
          }
          case 0x0405: case 0x0433: {  // TTM_DELTOOLA/W
            if (!ti) break;
            const u64 th = *(const u64*)(ti + 8);
            const u64 uid = *(const u64*)(ti + 16);
            for (int i = 0; i < 32; ++i)
              if (c.tools[i].used && c.tools[i].hwnd == th && c.tools[i].uid == uid) {
                c.tools[i].used = 0;
                --c.tool_count;
              }
            break;
          }
          case 0x040D: result = c.tool_count; break;  // TTM_GETTOOLCOUNT
          case 0x0413: c.tip_bk = (u32)wp; break;
          case 0x0414: c.tip_fg = (u32)wp; break;
          case 0x0416: result = (i64)(i32)c.tip_bk; break;
          case 0x0417: result = (i64)(i32)c.tip_fg; break;
          case 0x0418: { const i32 p = c.max_tip_width; c.max_tip_width = (i32)wp; result = p; break; }
          case 0x0419: result = c.max_tip_width; break;
          case 0x041C: case 0x041D: break;  // POP/UPDATE: nothing shown, nothing to pop
          default: handled = false; break;
        }
      } else if (k == ctl::K_SYSLINK) {
        // LITEM: mask@0 iLink@4 state@8 stateMask@12 szID[48]@16 szUrl[208]@112
        u8* li = (u8*)(uintptr_t)lp;
        switch (msg) {
          case 0x0700: result = 0; break;  // LM_HITTEST: no rendered link to hit
          case 0x0701: result = 0; break;  // LM_GETIDEALHEIGHT: no rendering
          case 0x0702:  // LM_SETITEM
            if (li) {
              const u32 mask = *(const u32*)li;
              if (mask & 0x1u) ctl::copy_u16(c.link_id, 48, (const u16*)(li + 16));   // LIF_ITEMID
              if (mask & 0x2u) c.link_state = *(const u32*)(li + 8);                    // LIF_STATE
              if (mask & 0x4u) ctl::copy_u16(c.link_url, 128, (const u16*)(li + 112));  // LIF_URL
              result = 1;
            }
            break;
          case 0x0703:  // LM_GETITEM
            if (li) {
              const u32 mask = *(const u32*)li;
              if (mask & 0x1u) ctl::write_u16(c.link_id, (u16*)(li + 16), 48);
              if (mask & 0x2u) *(u32*)(li + 8) = c.link_state;
              if (mask & 0x4u) ctl::write_u16(c.link_url, (u16*)(li + 112), 208);
              result = 1;
            }
            break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_TOOLBAR) {
        // TBBUTTON x64: iBitmap@0 idCommand@4 fsState@8 fsStyle@9 dwData@16 iString@24 (32 bytes)
        auto find_btn = [&](i32 id) -> ctl::button* {
          for (int i = 0; i < c.button_count; ++i)
            if (c.buttons[i].id == id) return &c.buttons[i];
          return nullptr;
        };
        switch (msg) {
          case 0x0413: {  // TB_ADDBITMAP: wp = count, returns first index
            result = c.bitmap_count;
            c.bitmap_count += (int)wp;
            break;
          }
          case 0x0414: case 0x0415: {  // TB_ADDBUTTONSA / INSERTBUTTONA
            const u8* arr = (const u8*)(uintptr_t)lp;
            const int n = (msg == 0x0414) ? (int)wp : 1;
            if (!arr || n <= 0) break;
            int at = (msg == 0x0415) ? (int)wp : c.button_count;
            if (at < 0) at = 0;
            if (at > c.button_count) at = c.button_count;
            if (c.button_count + n > 128) break;
            for (int i = c.button_count - 1; i >= at; --i) c.buttons[i + n] = c.buttons[i];
            for (int i = 0; i < n; ++i) {
              const u8* b = arr + (size_t)i * 32;
              ctl::button& dst = c.buttons[at + i];
              dst.bitmap = *(const i32*)(b + 0);
              dst.id = *(const i32*)(b + 4);
              dst.state = b[8];
              dst.style = b[9];
              dst.data = *(const i64*)(b + 16);
              dst.str = *(const i64*)(b + 24);
            }
            c.button_count += n;
            result = 1;
            break;
          }
          case 0x0416: {  // TB_DELETEBUTTON (wp = index)
            const int idx = (int)wp;
            if (idx >= 0 && idx < c.button_count) {
              for (int i = idx; i + 1 < c.button_count; ++i) c.buttons[i] = c.buttons[i + 1];
              --c.button_count;
              result = 1;
            }
            break;
          }
          case 0x0417: {  // TB_GETBUTTON (wp = index, lp = TBBUTTON*)
            const int idx = (int)wp;
            u8* b = (u8*)(uintptr_t)lp;
            if (b && idx >= 0 && idx < c.button_count) {
              memset(b, 0, 32);
              *(i32*)(b + 0) = c.buttons[idx].bitmap;
              *(i32*)(b + 4) = c.buttons[idx].id;
              b[8] = c.buttons[idx].state;
              b[9] = c.buttons[idx].style;
              *(i64*)(b + 16) = c.buttons[idx].data;
              *(i64*)(b + 24) = c.buttons[idx].str;
              result = 1;
            }
            break;
          }
          case 0x0418: result = c.button_count; break;  // TB_BUTTONCOUNT
          case 0x0419: {  // TB_COMMANDTOINDEX
            result = -1;
            for (int i = 0; i < c.button_count; ++i)
              if (c.buttons[i].id == (i32)wp) { result = i; break; }
            break;
          }
          case 0x0401: case 0x0402: case 0x0403: case 0x0404:
          case 0x0405: case 0x0406: {  // ENABLE/CHECK/PRESS/HIDE/INDET/MARK
            ctl::button* b = find_btn((i32)wp);
            if (b) {
              const u8 bit = msg == 0x0401 ? 0x04 : msg == 0x0402 ? 0x01 :
                             msg == 0x0403 ? 0x02 : msg == 0x0404 ? 0x08 :
                             msg == 0x0405 ? 0x10 : 0x20;
              if (lp) b->state |= bit; else b->state &= (u8)~bit;
              result = 1;
            }
            break;
          }
          case 0x0409: case 0x040A: case 0x040B: case 0x040C:
          case 0x040D: case 0x040E: {  // ISBUTTON*
            ctl::button* b = find_btn((i32)wp);
            if (b) {
              const u8 bit = msg == 0x0409 ? 0x04 : msg == 0x040A ? 0x01 :
                             msg == 0x040B ? 0x02 : msg == 0x040C ? 0x08 :
                             msg == 0x040D ? 0x10 : 0x20;
              result = (b->state & bit) ? 1 : 0;
            } else result = -1;
            break;
          }
          case 0x0411: {  // TB_SETSTATE
            ctl::button* b = find_btn((i32)wp);
            if (b) { b->state = (u8)lp; result = 1; }
            break;
          }
          case 0x0412: {  // TB_GETSTATE
            ctl::button* b = find_btn((i32)wp);
            result = b ? b->state : -1;
            break;
          }
          case 0x041E: break;  // TB_BUTTONSTRUCTSIZE: accepted, layout fixed x64
          case 0x041F: c.btn_cx = lo16; c.btn_cy = hi16; result = 1; break;
          case 0x0420: c.bmp_cx = lo16; c.bmp_cy = hi16; result = 1; break;
          case 0x0421: break;  // TB_AUTOSIZE: no geometry to resize
          case 0x0423: result = (i64)c.tooltips; break;
          case 0x0424: c.tooltips = wp; break;
          case 0x0425: c.notify = wp; break;  // TB_SETPARENT
          case 0x0427: c.rows = hi16; break;  // TB_SETROWS
          case 0x0428: result = c.rows; break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_DATETIME || k == ctl::K_MONTHCAL) {
        switch (msg) {
          case 0x1001:  // DTM_GETSYSTEMTIME / MCM_GETCURSEL
            if (lp) memcpy((void*)(uintptr_t)lp, c.sys_time, 16);
            result = 0;  // GDT_VALID
            break;
          case 0x1002:  // DTM_SETSYSTEMTIME (wp GDT_*) / MCM_SETCURSEL
            if (lp && (k == ctl::K_MONTHCAL || wp == 0)) {
              memcpy(c.sys_time, (const void*)(uintptr_t)lp, 16);
              result = 1;
            }
            break;
          case 0x1003:  // DTM_GETRANGE / MCM_GETMAXSELCOUNT
            if (k == ctl::K_MONTHCAL) { result = c.max_sel; break; }
            if (lp) {
              memcpy((void*)(uintptr_t)lp, c.range_lo, 16);
              memcpy((void*)(uintptr_t)(lp + 16), c.range_hi, 16);
            }
            result = c.range_flags;
            break;
          case 0x1004:  // DTM_SETRANGE / MCM_SETMAXSELCOUNT
            if (k == ctl::K_MONTHCAL) { c.max_sel = (i32)wp; result = 1; break; }
            if (lp) {
              if (wp & 1u) memcpy(c.range_lo, (const void*)(uintptr_t)lp, 16);        // GDTR_MIN
              if (wp & 2u) memcpy(c.range_hi, (const void*)(uintptr_t)(lp + 16), 16);  // GDTR_MAX
              c.range_flags = (u32)wp;
              result = 1;
            }
            break;
          case 0x1005:  // DTM_SETFORMATA
            if (k == ctl::K_DATETIME) {
              ctl::copy_a(c.fmt_text, 48, (const char*)(uintptr_t)lp);
              result = 1;
            } else handled = false;
            break;
          case 0x1032:  // DTM_SETFORMATW
            if (k == ctl::K_DATETIME) {
              ctl::copy_u16(c.fmt_text, 48, (const u16*)(uintptr_t)lp);
              result = 1;
            } else handled = false;
            break;
          case 0x1008:  // DTM_GETMONTHCAL: no child monthcal exists
            if (k == ctl::K_DATETIME) result = 0;
            else handled = false;
            break;
          case 0x100C:  // MCM_SETTODAY
            if (k == ctl::K_MONTHCAL && lp) {
              memcpy(c.range_lo, (const void*)(uintptr_t)lp, 16);
              result = 1;
            } else handled = false;
            break;
          case 0x100D:  // MCM_GETTODAY
            if (k == ctl::K_MONTHCAL && lp) {
              memcpy((void*)(uintptr_t)lp, c.range_lo, 16);
              result = 1;
            } else handled = false;
            break;
          case 0x100F:  // MCM_SETFIRSTDAYOFWEEK
            if (k == ctl::K_MONTHCAL) { c.first_day = (i32)wp; result = 1; }
            else handled = false;
            break;
          case 0x1010:  // MCM_GETFIRSTDAYOFWEEK
            if (k == ctl::K_MONTHCAL) result = c.first_day;
            else handled = false;
            break;
          case 0x1013:  // MCM_GETMONTHDELTA
            if (k == ctl::K_MONTHCAL) result = c.month_delta;
            else handled = false;
            break;
          case 0x1014:  // MCM_SETMONTHDELTA
            if (k == ctl::K_MONTHCAL) {
              const i32 p = c.month_delta;
              c.month_delta = (i32)wp;
              result = p;
            } else handled = false;
            break;
          default: handled = false; break;
        }
      } else if (k == ctl::K_HOTKEY) {
        switch (msg) {
          case 0x0401: c.hotkey = (u32)wp; break;        // HKM_SETHOTKEY
          case 0x0402: result = c.hotkey; break;         // HKM_GETHOTKEY
          case 0x0403: c.hotkey_rules = (u32)wp; break;  // HKM_SETRULES
          default: handled = false; break;
        }
      } else if (k == ctl::K_LISTVIEW) {
        handled = ctl::lv_handle(hwnd, ctl_style, info.cx, info.cy, msg, wp,
                                 lp, &result, &defer_state);
      } else if (k == ctl::K_TREEVIEW) {
        handled = ctl::tv_handle(hwnd, msg, wp, lp, &result, &defer_state);
      } else if (k == ctl::K_COMBOEX) {
        handled = ctl::cbx_handle(hwnd, ctl_style, msg, wp, lp,
                                  c.unicode_fmt != 0, &result, &defer_state);
      } else if (k == ctl::K_REBAR) {
        handled = ctl::rb_handle(hwnd, ctl_style, info.cx, msg, wp, lp,
                                 &result, &defer_state);
      } else if (k == ctl::K_IPADDR) {
        handled = ctl::ip_handle(hwnd, msg, wp, lp, &result, &defer_state);
      }
    }
  }
  // Deferred slice-4b work runs without g_mu: guest sort comparators may
  // SendMessage the control, and header-child creation dispatches
  // WM_CREATE back into this proc.
  if (defer_state.need_header) result = ctl::lv_ensure_header(hwnd);
  else if (defer_state.sync_header) ctl::lv_sync_header(hwnd);
  if (defer_state.type == 1)
    result = ctl::lv_sort(hwnd, defer_state.fn, defer_state.param,
                          defer_state.ex);
  else if (defer_state.type == 2)
    result = ctl::tv_sort_cb(hwnd, defer_state.node, defer_state.fn,
                             defer_state.param);
  // Queued WM_NOTIFY records go out now, outside g_mu.
  {
    const u64 target = defer_state.notify_target_override
                           ? defer_state.notify_target_override
                           : notify_target;
    for (auto& rec : defer_state.notifies)
      ctl::send_notify_to(target, hwnd, rec.buf);
  }
  if (defer_state.need_cbx_combo || defer_state.need_cbx_edit) {
    const bool edit = defer_state.need_cbx_edit;
    u16 wcls[16] = {};
    ctl::copy_a(wcls, 16, edit ? "Edit" : "ComboBox");
    void* child = trt_CreateWindowExW(
        0, wcls, nullptr, 0x40000000u | 0x10000000u, 0, 0,
        info.cx > 0 ? info.cx : 100, info.cy > 0 ? info.cy : 20,
        hwnd_v, (void*)(uintptr_t)(edit ? 1001 : 1000), nullptr, nullptr);
    if (child) {
      std::lock_guard<std::mutex> lk(ctl::g_mu);
      ctl::cbx_state& cs = *ctl::get_cbx_locked(hwnd, true);
      if (edit) cs.edit_child = (u64)(uintptr_t)child;
      else cs.combo_child = (u64)(uintptr_t)child;
    } else {
      log_line("comctl32: ComboBoxEx32 child control creation failed "
               "-> NULL");
    }
    result = (i64)(uintptr_t)child;
  }
  if (defer_state.cbx_edit_changed_query) {
    u16 text[256] = {};
    trt_GetWindowTextW(defer_state.cbx_edit_hwnd, text, 256);
    bool cb = false;
    const ctl::ustr edit_text = ctl::read_text(text, true, &cb);
    result = edit_text != defer_state.cbx_selected_text ? 1 : 0;
  }
  if (defer_state.ip_set_focus) trt_SetFocus(hwnd_v);
  if (buddy_to_update) {
    // UDM_SETPOS writes the buddy edit text on Windows; do the same
    // through the title record so GetWindowText on the buddy agrees.
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", buddy_pos);
    u16 wbuf[16] = {};
    ctl::copy_a(wbuf, 16, buf);
    trt_SetWindowTextW((void*)(uintptr_t)buddy_to_update, wbuf);
  }
  if (!handled) {
    if (msg >= 0x0400u) ctl::log_unhandled(k, msg);
    return trt_DefWindowProcW(hwnd_v, msg, wp, lp);
  }
  return result;
}

int trt_comctl_is_control_class(const u16* cls) {
  return ctl::kind_of(cls) != ctl::K_NONE ? 1 : 0;
}

namespace ctl {

struct chain_entry {
  void* proc;
  u64 id;
  u64 refdata;
  u64 seq;
};
struct frame {
  u64 hwnd;
  chain_entry entries[32];
  int count;
  int next;
  i64 base_proc;
  int kind;
};
thread_local frame g_frames[32];
thread_local int g_frame_depth = 0;

i64 base_dispatch(u64 hwnd, int k, u32 msg, u64 wp, i64 lp, i64 base_proc) {
  if (base_proc && base_proc != (i64)(uintptr_t)&trt_comctl_control_proc)
    return (i64)trt_call_guest((void*)(uintptr_t)base_proc, hwnd, msg, wp,
                                (u64)lp);
  if (k != K_NONE)
    return trt_comctl_control_proc((void*)(uintptr_t)hwnd, msg, wp, lp);
  return trt_DefWindowProcW((void*)(uintptr_t)hwnd, msg, wp, lp);
}

bool entry_still_installed(u64 hwnd, const chain_entry& e) {
  std::lock_guard<std::mutex> lk(g_mu);
  for (int i = 0; i < g_subclass_count; ++i)
    if (g_subclasses[i].used && (u64)(uintptr_t)g_subclasses[i].hwnd == hwnd &&
        g_subclasses[i].proc == e.proc && g_subclasses[i].id == e.id &&
        g_subclasses[i].seq == e.seq)
      return true;
  return false;
}

typedef i64 (TRT_GUEST_ABI * subclass_proc_t)(void*, u32, u64, i64, u64, u64);

i64 invoke_from(frame f, int idx, u32 msg, u64 wp, i64 lp) {
  while (idx < f.count) {
    const chain_entry e = f.entries[idx];
    if (!entry_still_installed(f.hwnd, e)) { ++idx; continue; }
    if (g_frame_depth >= 32) {
      log_line("comctl32: subclass dispatch nesting too deep -> base proc");
      break;
    }
    frame& fr = g_frames[g_frame_depth++];
    fr = f;
    fr.next = idx + 1;
    const i64 r = ((subclass_proc_t)e.proc)((void*)(uintptr_t)f.hwnd, msg, wp,
                                             lp, e.id, e.refdata);
    --g_frame_depth;
    return r;
  }
  return base_dispatch(f.hwnd, f.kind, msg, wp, lp, f.base_proc);
}

}  // namespace ctl

// Weak hook called by bridge_user32 dispatch() for every window message.
// Returns 1 when comctl owned the message (subclass chain and/or control
// class), 0 to let user32 run its normal guest-proc/DefWindowProc path.
int trt_comctl_dispatch(u64 hwnd, const u16* class_name, u32 msg, u64 wp,
                         i64 lp, i64 base_proc, i64* out) {
  const int k = ctl::kind_of(class_name);
  ctl::frame f;
  memset(&f, 0, sizeof(f));
  f.hwnd = hwnd;
  f.kind = k;
  f.base_proc = base_proc;
  {
    std::lock_guard<std::mutex> lk(ctl::g_mu);
    // Newest first: collect then sort by descending install sequence.
    for (int i = 0; i < g_subclass_count; ++i) {
      if (!g_subclasses[i].used ||
          (u64)(uintptr_t)g_subclasses[i].hwnd != hwnd)
        continue;
      if (f.count >= 32) {
        log_line("comctl32: subclass chain longer than 32, oldest skipped");
        break;
      }
      ctl::chain_entry& e = f.entries[f.count++];
      e.proc = g_subclasses[i].proc;
      e.id = g_subclasses[i].id;
      e.refdata = g_subclasses[i].refdata;
      e.seq = g_subclasses[i].seq;
    }
    for (int i = 0; i < f.count; ++i)
      for (int j = i + 1; j < f.count; ++j)
        if (f.entries[j].seq > f.entries[i].seq) {
          const ctl::chain_entry t = f.entries[i];
          f.entries[i] = f.entries[j];
          f.entries[j] = t;
        }
  }
  if (k == ctl::K_NONE && f.count == 0) return 0;
  *out = ctl::invoke_from(f, 0, msg, wp, lp);
  if (msg == 0x0082u) {  // WM_NCDESTROY: chain has seen it; now forget
    std::lock_guard<std::mutex> lk(ctl::g_mu);
    ctl::forget_locked(hwnd);
    for (int i = 0; i < g_subclass_count; ++i)
      if (g_subclasses[i].used &&
          (u64)(uintptr_t)g_subclasses[i].hwnd == hwnd)
        g_subclasses[i].used = 0;
  }
  return 1;
}

// ---- Create* helpers + DllGetVersion --------------------------------------
static void* create_control(const char* cls_a, u32 style, const u16* text,
                            int x, int y, int cx, int cy, void* parent,
                            void* menu, void* inst) {
  u16 wcls[32] = {};
  ctl::copy_a(wcls, 32, cls_a);
  return trt_CreateWindowExW(0, wcls, text, style, x, y, cx, cy, parent, menu,
                              inst, nullptr);
}

void* TRT_GUEST_ABI trt_CreateStatusWindowW(u32 style, const u16* text,
                                             void* parent, u32 id) {
  void* hwnd = create_control("msctls_statusbar32", style, text, 0, 0, 0, 0,
                               parent, (void*)(uintptr_t)id, nullptr);
  if (hwnd && text)
    trt_comctl_control_proc(hwnd, 0x040B, 0, (i64)(uintptr_t)text);
  return hwnd;
}
void* TRT_GUEST_ABI trt_CreateStatusWindowA(u32 style, const char* text,
                                             void* parent, u32 id) {
  u16 wtext[64] = {};
  ctl::copy_a(wtext, 64, text);
  return trt_CreateStatusWindowW(style, text ? wtext : nullptr, parent, id);
}

void* TRT_GUEST_ABI trt_CreateUpDownControl(u32 style, int x, int y, int cx,
                                             int cy, void* parent, int id,
                                             void* inst, void* buddy,
                                             int upper, int lower, int pos) {
  void* hwnd = create_control("msctls_updown32", style, nullptr, x, y, cx, cy,
                               parent, (void*)(uintptr_t)(i64)id, inst);
  if (!hwnd) return nullptr;
  if (buddy)
    trt_comctl_control_proc(hwnd, 0x0469, (u64)(uintptr_t)buddy, 0);
  trt_comctl_control_proc(hwnd, 0x046F, (u64)(i64)lower, (i64)upper);
  trt_comctl_control_proc(hwnd, 0x0471, 0, pos);
  return hwnd;
}

void* TRT_GUEST_ABI trt_CreateToolbarEx(void* parent, u32 style, u32 id,
                                         int n_bitmaps, void* inst,
                                         u64 bitmap_id, const void* buttons,
                                         int n_buttons, int dx_button,
                                         int dy_button, int dx_bitmap,
                                         int dy_bitmap, u32 struct_size) {
  (void)inst; (void)bitmap_id;
  if (buttons && n_buttons > 0 && struct_size != 0 && struct_size < 32) {
    log_line("comctl32: CreateToolbarEx structSize < sizeof(TBBUTTON) -> NULL");
    return nullptr;
  }
  void* hwnd = create_control("ToolbarWindow32", style, nullptr, 0, 0, 0, 0,
                               parent, (void*)(uintptr_t)id, inst);
  if (!hwnd) return nullptr;
  if (n_bitmaps > 0)
    trt_comctl_control_proc(hwnd, 0x0413, (u64)n_bitmaps, 0);
  if (buttons && n_buttons > 0)
    trt_comctl_control_proc(hwnd, 0x0414, (u64)n_buttons,
                             (i64)(uintptr_t)buttons);
  trt_comctl_control_proc(hwnd, 0x041F, 0,
                           (i64)(u32)((u16)dx_button | ((u32)(u16)dy_button << 16)));
  trt_comctl_control_proc(hwnd, 0x0420, 0,
                           (i64)(u32)((u16)dx_bitmap | ((u32)(u16)dy_bitmap << 16)));
  return hwnd;
}

i32 TRT_GUEST_ABI trt_DllGetVersion(void* info) {
  // DLLVERSIONINFO: cbSize@0 dwMajor@4 dwMinor@8 dwBuild@12 dwPlatformID@16
  if (!info || *(const u32*)info < 20) return (i32)0x80070057u;  // E_INVALIDARG
  u32* p = (u32*)info;
  p[1] = 6;  // v6 surface: SysLink/TaskDialog/state classes above
  p[2] = 0;
  p[3] = 0;
  p[4] = 2;  // DLLVER_PLATFORM_NT
  return 0;  // S_OK
}


// DefSubclassProc: advance the chain cursor for the innermost dispatch
// frame on this window; at the tail (or when called outside any subclass
// dispatch, where Windows calls the original wndproc) reach the base.
i64 TRT_GUEST_ABI trt_DefSubclassProc(void* hwnd, u32 msg, u64 wparam,
                                      u64 lparam) {
  const u64 hv = (u64)(uintptr_t)hwnd;
  for (int i = ctl::g_frame_depth - 1; i >= 0; --i) {
    if (ctl::g_frames[i].hwnd == hv) {
      const ctl::frame f = ctl::g_frames[i];
      return ctl::invoke_from(f, f.next, msg, wparam, (i64)lparam);
    }
  }
  trt_window_info info;
  const int k = trt_user32_window_info(hv, &info)
                    ? ctl::kind_of(info.class_name)
                    : ctl::K_NONE;
  const i64 base = trt_user32_window_proc(hv, nullptr);
  return ctl::base_dispatch(hv, k, msg, wparam, (i64)lparam, base);
}

int trt_bridge_register_comctl(void) {
  static const trt_named_fn k_comctl32_fns[] = {
      {"ImageList_GetIconSize", (void*)&trt_ImageList_GetIconSize},
      {"ImageList_Create", (void*)&trt_ImageList_Create},
      {"ImageList_Read", (void*)&trt_ImageList_Read},
      {"ImageList_Write", (void*)&trt_ImageList_Write},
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
      {"GetWindowSubclass", (void*)&trt_GetWindowSubclass},
      {"ImageList_AddIcon", (void*)&trt_ImageList_AddIcon},
      {"ImageList_Duplicate", (void*)&trt_ImageList_Duplicate},
      {"ImageList_Copy", (void*)&trt_ImageList_Copy},
      {"ImageList_GetImageRect", (void*)&trt_ImageList_GetImageRect},
      {"ImageList_GetFlags", (void*)&trt_ImageList_GetFlags},
      {"ImageList_SetFlags", (void*)&trt_ImageList_SetFlags},
      {"ImageList_SetOverlayImage", (void*)&trt_ImageList_SetOverlayImage},
      {"ImageList_GetDragImage", (void*)&trt_ImageList_GetDragImage},
      {"ImageList_DrawIndirect", (void*)&trt_ImageList_DrawIndirect},
      {"ImageList_Replace", (void*)&trt_ImageList_Replace},
      {"DPA_Create", (void*)&trt_DPA_Create},
      {"DPA_CreateEx", (void*)&trt_DPA_CreateEx},
      {"DPA_Destroy", (void*)&trt_DPA_Destroy},
      {"DPA_DestroyCallback", (void*)&trt_DPA_DestroyCallback},
      {"DPA_Grow", (void*)&trt_DPA_Grow},
      {"DPA_Clone", (void*)&trt_DPA_Clone},
      {"DPA_GetPtr", (void*)&trt_DPA_GetPtr},
      {"DPA_GetPtrIndex", (void*)&trt_DPA_GetPtrIndex},
      {"DPA_InsertPtr", (void*)&trt_DPA_InsertPtr},
      {"DPA_SetPtr", (void*)&trt_DPA_SetPtr},
      {"DPA_DeletePtr", (void*)&trt_DPA_DeletePtr},
      {"DPA_DeleteAllPtrs", (void*)&trt_DPA_DeleteAllPtrs},
      {"DPA_EnumCallback", (void*)&trt_DPA_EnumCallback},
      {"DPA_Sort", (void*)&trt_DPA_Sort},
      {"DPA_Search", (void*)&trt_DPA_Search},
      {"DSA_Create", (void*)&trt_DSA_Create},
      {"DSA_Destroy", (void*)&trt_DSA_Destroy},
      {"DSA_DestroyCallback", (void*)&trt_DSA_DestroyCallback},
      {"DSA_GetItem", (void*)&trt_DSA_GetItem},
      {"DSA_GetItemPtr", (void*)&trt_DSA_GetItemPtr},
      {"DSA_InsertItem", (void*)&trt_DSA_InsertItem},
      {"DSA_SetItem", (void*)&trt_DSA_SetItem},
      {"DSA_DeleteItem", (void*)&trt_DSA_DeleteItem},
      {"DSA_DeleteAllItems", (void*)&trt_DSA_DeleteAllItems},
      {"DSA_EnumCallback", (void*)&trt_DSA_EnumCallback},
      {"CreateStatusWindowA", (void*)&trt_CreateStatusWindowA},
      {"CreateStatusWindowW", (void*)&trt_CreateStatusWindowW},
      {"CreateUpDownControl", (void*)&trt_CreateUpDownControl},
      {"CreateToolbarEx", (void*)&trt_CreateToolbarEx},
      {"DllGetVersion", (void*)&trt_DllGetVersion},
      {"InitMUILanguage", (void*)&trt_InitMUILanguage},
      {"GetMUILanguage", (void*)&trt_GetMUILanguage},
  };
  trt_module_register("comctl32.dll", TRT_ROUTE_BUILTIN, k_comctl32_fns,
                      (int)(sizeof(k_comctl32_fns) / sizeof(k_comctl32_fns[0])));
  return 0;
}

} // extern "C"
