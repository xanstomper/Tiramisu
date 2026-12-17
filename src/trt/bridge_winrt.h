// tiramisu/src/trt/bridge_winrt.h
// combase.dll (WinRT Ro* / HSTRING / COM base), dwrite.dll,
// uiautomationcore.dll, shcore.dll, version.dll, winhttp.dll BUILTIN bridge.
#ifndef TIRAMISU_BRIDGE_WINRT_H
#define TIRAMISU_BRIDGE_WINRT_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_winrt(void);

// During PE64 host provisioning, prefer the console's complete handle
// families when the AppContainer can open them. Offline routes stay intact.
void trt_bridge_use_native_https(void);

#ifdef __cplusplus
}
#endif

#endif
