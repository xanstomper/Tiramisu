// tiramisu/src/trt/bridge_hid.h
// HID (hid.dll) + SetupAPI (setupapi.dll) device-enumeration bridge.
// Ported from ~/gow-uwp/ref/xboxnative/xbox-test/uwph/hid/backend.c.
//
// Xbox Series X|S UWP exposes gamepads via Windows.Gaming.Input / XInput
// (bridged in bridge_xinput.cpp), not raw desktop HID device nodes.
// Engines (Unity, Godot, SDL2) enumerate raw HID controllers at boot via
// HidD_GetHidGuid -> SetupDiGetClassDevsW -> SetupDiEnumDeviceInterfaces ->
// SetupDiDestroyDeviceInfoList, and fall back to XInput when the HID device
// list is empty (ERROR_NO_MORE_ITEMS = 259).
#ifndef TIRAMISU_BRIDGE_HID_H
#define TIRAMISU_BRIDGE_HID_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_hid(void);

// CreateFileW hook (bridge_kernel32.cpp): returns 1 when `path` is a
// \\?\HID#... / \\.\HID#... device path (handled -- *handle_out is the
// device handle, or INVALID_HANDLE_VALUE with the last error set), 0 when
// the path is not HID-shaped at all.
int trt_hid_try_open(const unsigned short* path, void** handle_out);

// RawInput RIDI_PREPARSEDDATA support: the synthesized HID preparsed blob
// for one of bridge_hid's device slots (0 keyboard, 1 mouse, 2..5 pads).
u32 trt_hid_preparsed_blob_size(void);
int trt_hid_copy_preparsed_blob(u32 device_index, void* out);

#ifdef __cplusplus
}
#endif

#endif
