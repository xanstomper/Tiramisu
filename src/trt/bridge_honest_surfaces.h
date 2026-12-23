// tiramisu/src/trt/bridge_honest_surfaces.h
// Honest surfaces for the absent families the Wine coverage matrix
// (2026-12-22, R5/R6/R11) ranked as game-relevant gaps:
//
//   R5 DirectShow  quartz / devenum / strmiids / qcap / qedit /
//                  amstream / msdmo
//   R6 DirectMusic dmusic / dmime / dmband / dmloader / dmstyle /
//                  dmscript / dmsynth / dmusic32
//   R11 network    sensapi / rasapi32 / httpapi / websocket
//
// None of these is implemented. There is no filter graph, no DirectMusic
// synth, no dial-up/VPN stack, no HTTP server, and no Win32 WebSocket
// client here, and none is simulated. The exports exist so a title that
// imports one of these DLLs binds and then fails visibly with a named,
// documented failure (REGDB_E_CLASSNOTREG / CLASS_E_CLASSNOTAVAILABLE /
// E_NOTIMPL / ERROR_NOT_SUPPORTED / ERROR_INVALID_HANDLE, out-pointers
// nulled) instead of the dynamic synthesizer's fake success, which sent
// games into states no real Windows produces. A title that checks the
// HRESULT takes its documented no-DirectShow / no-DirectMusic fallback
// (skip the cutscene, run silent), exactly as on a PC without them.
//
// The two exceptions are real: sensapi answers connectivity from the
// same live TCP probe wininet uses (never a constant "online"), and the
// error-text formatters (AMGetErrorText, RasGetErrorString) really
// format. RAS enumeration answers truthful-empty: there are no RAS
// connections, phonebook entries, or devices to enumerate.
//
// CoCreateInstance for the well-known DirectShow/DirectMusic CLSIDs is
// registered as a named personality whose factory returns
// REGDB_E_CLASSNOTREG and logs the class name, so the log says
// "DirectShow FilterGraph" instead of a bare GUID. The launch preflight
// names both families in its notes (engine_synthesizer.cpp) before
// first launch; they are notes, not blockers, because titles commonly
// continue without cutscene video or a DirectMusic score.
#ifndef TIRAMISU_BRIDGE_HONEST_SURFACES_H
#define TIRAMISU_BRIDGE_HONEST_SURFACES_H

#ifdef __cplusplus
extern "C" {
#endif

int trt_bridge_register_honest_surfaces(void);

#ifdef __cplusplus
}
#endif

#endif
