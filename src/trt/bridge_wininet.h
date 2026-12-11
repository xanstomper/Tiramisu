// tiramisu/src/trt/bridge_wininet.h
// WinINet for the guest (bridge_wininet.cpp).
//
// WinINet is documented NOT available to UWP — a game importing wininet.dll
// would DIE AT LOAD on the TV if we let the console decide. This bridge
// binds every import and implements REAL HTTP over the bridge socket
// functions (see src/trt/net_http.cpp): InternetOpen/Connect, HttpOpenRequest,
// HttpSendRequest, InternetReadFile, InternetOpenUrl, InternetCrackUrl and
// friends all do genuine network I/O. HTTPS returns 12057
// (ERROR_INTERNET_SECURE_FAILURE) — no TLS channel is wired — and FTP/Gopher
// return 12029 honestly. Never silent-success with fake data.
#ifndef TIRAMISU_BRIDGE_WININET_H
#define TIRAMISU_BRIDGE_WININET_H

#include "trt.h"

#ifdef __cplusplus
extern "C" {
#endif

// Register wininet.dll as BUILTIN.
int trt_bridge_register_wininet(void);

#ifdef __cplusplus
}
#endif

#endif
