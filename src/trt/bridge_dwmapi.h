// tiramisu/src/trt/bridge_dwmapi.h
//
// dwmapi.dll bridge: DwmGetWindowAttribute / DwmSetWindowAttribute plus
// the six D3D-era helpers UnityPlayer also imports.
//
// Single source of truth for the dwmapi.dll module. trt_bridge_register_
// dwmapi() registers the whole table as TRT_ROUTE_BUILTIN exactly once.
// bridge_d3d.cpp no longer registers dwmapi.dll, so there is no second
// registration and no order-dependent replacement after provisioning
// (b04-t21's TRT_ROUTE_SYSTEM registration replaced the BUILTIN module and
// dropped the six D3D exports to NULL).
#ifndef TIRAMISU_BRIDGE_DWMAPI_H
#define TIRAMISU_BRIDGE_DWMAPI_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Real Windows 11 DWMWINDOWATTRIBUTE ids (dwmapi.h). The classic set is
// 1..17 and 20; 33..36 are the Win11 corner/border/caption/text colors.
// These are the header values, not a 0-based renumbering: 9 is
// EXTENDED_FRAME_BOUNDS (get-only RECT), 12 is EXCLUDED_FROM_PEEK
// (set-only BOOL), 20 is USE_IMMERSIVE_DARK_MODE (set-only BOOL), and
// 33..36 are WINDOW_CORNER_PREFERENCE / BORDER_COLOR / CAPTION_COLOR /
// TEXT_COLOR (all set-only).
typedef enum DWMWINDOWATTRIBUTE {
  DWMWA_NCRENDERING_ENABLED = 1,
  DWMWA_NCRENDERING_POLICY = 2,
  DWMWA_TRANSITIONS_FORCEDISABLED = 3,
  DWMWA_ALLOW_NCPAINT = 4,
  DWMWA_CAPTION_BUTTON_BOUNDS = 5,
  DWMWA_NONCLIENT_RTL_LAYOUT = 6,
  DWMWA_FORCE_ICONIC_REPRESENTATION = 7,
  DWMWA_FLIP3D_POLICY = 8,
  DWMWA_EXTENDED_FRAME_BOUNDS = 9,
  DWMWA_HAS_ICONIC_BITMAP = 10,
  DWMWA_DISALLOW_PEEK = 11,
  DWMWA_EXCLUDED_FROM_PEEK = 12,
  DWMWA_CLOAK = 13,
  DWMWA_CLOAKED = 14,
  DWMWA_FREEZE_REPRESENTATION = 15,
  DWMWA_PASSIVE_UPDATE_MODE = 16,
  DWMWA_USE_HOSTBACKDROPBRUSH = 17,
  DWMWA_USE_IMMERSIVE_DARK_MODE = 20,
  DWMWA_WINDOW_CORNER_PREFERENCE = 33,
  DWMWA_BORDER_COLOR = 34,
  DWMWA_CAPTION_COLOR = 35,
  DWMWA_TEXT_COLOR = 36,
  DWMWA_VISIBLE_FRAME_BORDER_THICKNESS = 37,
  DWMWA_SYSTEMBACKDROP_TYPE = 38,
} DWMWINDOWATTRIBUTE;

i32 TRT_GUEST_ABI DwmGetWindowAttribute(u64 hwnd, u32 attr, void* out, u32 cap);
i32 TRT_GUEST_ABI DwmSetWindowAttribute(u64 hwnd, u32 attr, const void* value,
                                        u32 cap);
i32 TRT_GUEST_ABI DwmGetColorizationColor(u32* color, int* opaque);
i32 TRT_GUEST_ABI DwmEnableBlurBehindWindow(u64 hwnd, const void* blur);
i32 TRT_GUEST_ABI DwmFlush(void);
i32 TRT_GUEST_ABI DwmIsCompositionEnabled(int* enabled);
i32 TRT_GUEST_ABI DwmExtendFrameIntoClientArea(u64 hwnd, const void* margins);
i32 TRT_GUEST_ABI DwmDefWindowProc(u64 hwnd, u32 msg, u64 wparam, i64 lparam,
                                  i64* result);

// Registers dwmapi.dll as TRT_ROUTE_BUILTIN with all eight exports. Safe to
// call more than once (BUILTIN+BUILTIN merges, replacing same-named symbols).
int trt_bridge_register_dwmapi(void);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_BRIDGE_DWMAPI_H