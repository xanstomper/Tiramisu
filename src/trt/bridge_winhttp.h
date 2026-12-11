// tiramisu/src/trt/bridge_winhttp.h
// WinHTTP bridge (winhttp.dll). See bridge_winhttp.cpp.
#ifndef TIRAMISU_BRIDGE_WINHTTP_H
#define TIRAMISU_BRIDGE_WINHTTP_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_winhttp(void);

#ifdef __cplusplus
}
#endif

#endif  // TIRAMISU_BRIDGE_WINHTTP_H
