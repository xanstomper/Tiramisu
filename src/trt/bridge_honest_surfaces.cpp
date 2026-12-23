// tiramisu/src/trt/bridge_honest_surfaces.cpp
// DirectShow / DirectMusic / sensapi / rasapi32 / httpapi / websocket
// honest surfaces (see bridge_honest_surfaces.h).
//
// Failure-code discipline, per API family:
//   CoCreateInstance(CLSID_*)     REGDB_E_CLASSNOTREG, out nulled, class named
//   DllGetClassObject             CLASS_E_CLASSNOTAVAILABLE, out nulled
//   DllCanUnloadNow               S_FALSE (a builtin never unloads)
//   DllRegister/Unregister/Install E_NOTIMPL (nothing is registered)
//   DMOEnum / DMORegister         E_NOTIMPL, out nulled
//   DMOGetName/Types/Unregister   REGDB_E_CLASSNOTREG (no DMO classes exist)
//   DirectMusicCreate             REGDB_E_CLASSNOTREG, out nulled
//   sensapi                       real TCP probe (wininet's), never constant
//   RasDial/Validate/CountryInfo  ERROR_NOT_SUPPORTED
//   RasHangUp/GetConnectStatus/
//     GetProjectionInfo           ERROR_INVALID_HANDLE (no handle can exist)
//   RasEnum*                      success, zero entries (truthful empty)
//   RasGetEntryProperties         ERROR_CANNOT_FIND_PHONEBOOK_ENTRY
//   HttpInitialize/Create*/Send/
//     Receive/Set*/Query*         ERROR_NOT_SUPPORTED, outs nulled/zeroed
//   HttpClose*/Cancel/Wait        ERROR_INVALID_HANDLE / ERROR_INVALID_PARAMETER
//   WebSocket*                    E_NOTIMPL, create outs nulled
//
// Every first failure logs one plain-words line naming the family and the
// entry point, so telemetry/log readers see the cause, not a bare code.
#include "bridge_honest_surfaces.h"
#include "bridge_ole.h"
#include "net_http.h"
#include "thunk.h"
#include "trt.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

extern "C" void TRT_STDCALL trt_SetLastError(u32 e);

namespace {

// ---- HRESULT / Win32 error constants (documented values) ----
constexpr i32 k_s_false = 1;
constexpr i32 k_e_notimpl = static_cast<i32>(0x80004001u);
constexpr i32 k_e_invalidarg = static_cast<i32>(0x80070057u);
constexpr i32 k_class_e_classnotavailable = static_cast<i32>(0x80040111u);
constexpr i32 k_regdb_e_classnotreg = static_cast<i32>(0x80040154u);

constexpr u32 k_error_invalid_handle = 6;
constexpr u32 k_error_not_supported = 50;
constexpr u32 k_error_invalid_parameter = 87;
constexpr u32 k_error_buffer_too_small = 603;  // RAS ERROR_BUFFER_TOO_SMALL
constexpr u32 k_error_cannot_find_phonebook_entry = 623;
constexpr u32 k_error_host_unreachable = 1232;

// Log each (family, entry point) once: enum/probe calls can repeat every
// frame in a title that polls, and the first line already names the cause.
std::mutex g_logged_mu;
std::vector<std::string> g_logged;

void log_once(const char* family, const char* what, const char* verdict) {
  const std::string key = std::string(family) + "!" + what;
  {
    std::lock_guard<std::mutex> lk(g_logged_mu);
    for (const std::string& seen : g_logged)
      if (seen == key) return;
    g_logged.push_back(key);
  }
  char line[256];
  snprintf(line, sizeof(line), "trt: %s %s -> %s", family, what, verdict);
  trt_core_log(line);
}

i32 hr_fail(const char* family, const char* what, i32 hr,
            const char* verdict) {
  log_once(family, what, verdict);
  return hr;
}

u32 err_fail(const char* family, const char* what, u32 error,
             const char* verdict) {
  log_once(family, what, verdict);
  return error;
}

// ---- COM in-process server surface shared by the DirectShow and
// DirectMusic DLLs. The family name is the only difference, so each
// family gets its own thin wrappers below and the log stays truthful
// about which subsystem the title asked for. ----
i32 dll_can_unload_now() {
  // S_FALSE: "do not unload me". A builtin bridge is never unloaded, and
  // S_OK would invite the guest to treat the module as gone.
  return k_s_false;
}

i32 dll_get_class_object(const char* family, const void* clsid,
                         const void* iid, void** out) {
  if (!clsid || !iid || !out) return k_e_invalidarg;
  *out = nullptr;
  return hr_fail(family, "DllGetClassObject", k_class_e_classnotavailable,
                 "CLASS_E_CLASSNOTAVAILABLE (no COM classes are "
                 "implemented here)");
}

i32 dll_register_server(const char* family, const char* what) {
  return hr_fail(family, what, k_e_notimpl,
                 "E_NOTIMPL (nothing is registered; the classes do not "
                 "exist here)");
}

}  // namespace

extern "C" {

// ---- DirectShow COM server exports (quartz/devenum/qcap/qedit/amstream) ----
i32 TRT_GUEST_ABI trt_hs_dshow_DllCanUnloadNow(void) {
  return dll_can_unload_now();
}
i32 TRT_GUEST_ABI trt_hs_dshow_DllGetClassObject(const void* clsid,
                                                 const void* iid, void** out) {
  return dll_get_class_object("DirectShow", clsid, iid, out);
}
i32 TRT_GUEST_ABI trt_hs_dshow_DllRegisterServer(void) {
  return dll_register_server("DirectShow", "DllRegisterServer");
}
i32 TRT_GUEST_ABI trt_hs_dshow_DllUnregisterServer(void) {
  return dll_register_server("DirectShow", "DllUnregisterServer");
}
i32 TRT_GUEST_ABI trt_hs_dshow_DllInstall(int install, const u16* cmdline) {
  (void)install;
  (void)cmdline;
  return dll_register_server("DirectShow", "DllInstall");
}

// AMGetErrorTextA/W (quartz): really formats. The text is generic (the
// HRESULT in hex, named as a DirectShow error) rather than Microsoft's
// string table, which is not reproduced here; the return is the number
// of characters copied, not counting the NUL, as documented.
u32 TRT_GUEST_ABI trt_hs_AMGetErrorTextA(i32 hr, char* buf, u32 max_len) {
  if (!buf || max_len == 0) return 0;
  char text[64];
  snprintf(text, sizeof(text), "DirectShow error 0x%08X",
           static_cast<unsigned>(hr));
  const u32 len = static_cast<u32>(strlen(text));
  const u32 copy = len < max_len - 1 ? len : max_len - 1;
  memcpy(buf, text, copy);
  buf[copy] = '\0';
  return copy;
}
u32 TRT_GUEST_ABI trt_hs_AMGetErrorTextW(i32 hr, u16* buf, u32 max_len) {
  if (!buf || max_len == 0) return 0;
  char text[64];
  snprintf(text, sizeof(text), "DirectShow error 0x%08X",
           static_cast<unsigned>(hr));
  const u32 len = static_cast<u32>(strlen(text));
  const u32 copy = len < max_len - 1 ? len : max_len - 1;
  for (u32 i = 0; i < copy; ++i) buf[i] = static_cast<u16>(text[i]);
  buf[copy] = 0;
  return copy;
}

// ---- msdmo.dll: DirectX Media Objects. No DMO classes exist here. ----
i32 TRT_GUEST_ABI trt_hs_DMOEnum(const void* category, u32 flags,
                                 u32 in_count, const void* in_types,
                                 u32 out_count, const void* out_types,
                                 void** enum_out) {
  (void)category;
  (void)flags;
  (void)in_count;
  (void)in_types;
  (void)out_count;
  (void)out_types;
  if (enum_out) *enum_out = nullptr;
  return hr_fail("DirectShow", "DMOEnum", k_e_notimpl,
                 "E_NOTIMPL (no DirectX Media Objects exist here)");
}
i32 TRT_GUEST_ABI trt_hs_DMOGetName(const void* clsid, u16* name) {
  (void)clsid;
  if (name) name[0] = 0;
  return hr_fail("DirectShow", "DMOGetName", k_regdb_e_classnotreg,
                 "REGDB_E_CLASSNOTREG (no DirectX Media Objects exist "
                 "here)");
}
i32 TRT_GUEST_ABI trt_hs_DMOGetTypes(const void* clsid, u32 in_requested,
                                     u32* in_supplied, void* in_types,
                                     u32 out_requested, u32* out_supplied,
                                     void* out_types) {
  (void)clsid;
  (void)in_requested;
  (void)in_types;
  (void)out_requested;
  (void)out_types;
  if (in_supplied) *in_supplied = 0;
  if (out_supplied) *out_supplied = 0;
  return hr_fail("DirectShow", "DMOGetTypes", k_regdb_e_classnotreg,
                 "REGDB_E_CLASSNOTREG (no DirectX Media Objects exist "
                 "here)");
}
i32 TRT_GUEST_ABI trt_hs_DMORegister(const u16* name, const void* clsid,
                                     const void* category, u32 flags,
                                     u32 in_count, const void* in_types,
                                     u32 out_count, const void* out_types) {
  (void)name;
  (void)clsid;
  (void)category;
  (void)flags;
  (void)in_count;
  (void)in_types;
  (void)out_count;
  (void)out_types;
  return hr_fail("DirectShow", "DMORegister", k_e_notimpl,
                 "E_NOTIMPL (DMO registration is not supported here)");
}
i32 TRT_GUEST_ABI trt_hs_DMOUnregister(const void* clsid,
                                       const void* category) {
  (void)clsid;
  (void)category;
  return hr_fail("DirectShow", "DMOUnregister", k_regdb_e_classnotreg,
                 "REGDB_E_CLASSNOTREG (no DirectX Media Objects exist "
                 "here)");
}

// ---- DirectMusic COM server exports (dmusic/dmime/dmband/dmloader/
// dmstyle/dmscript/dmsynth/dmusic32) ----
i32 TRT_GUEST_ABI trt_hs_dmusic_DllCanUnloadNow(void) {
  return dll_can_unload_now();
}
i32 TRT_GUEST_ABI trt_hs_dmusic_DllGetClassObject(const void* clsid,
                                                  const void* iid,
                                                  void** out) {
  return dll_get_class_object("DirectMusic", clsid, iid, out);
}
i32 TRT_GUEST_ABI trt_hs_dmusic_DllRegisterServer(void) {
  return dll_register_server("DirectMusic", "DllRegisterServer");
}
i32 TRT_GUEST_ABI trt_hs_dmusic_DllUnregisterServer(void) {
  return dll_register_server("DirectMusic", "DllUnregisterServer");
}
i32 TRT_GUEST_ABI trt_hs_dmusic_DllInstall(int install, const u16* cmdline) {
  (void)install;
  (void)cmdline;
  return dll_register_server("DirectMusic", "DllInstall");
}

// DirectMusicCreate (dmusic.dll, the pre-COM entry point): the same
// honest failure CoCreateInstance(CLSID_DirectMusic) gives.
i32 TRT_GUEST_ABI trt_hs_DirectMusicCreate(const void* guid, void** out,
                                           void* outer) {
  (void)guid;
  (void)outer;
  if (out) *out = nullptr;
  return hr_fail("DirectMusic", "DirectMusicCreate", k_regdb_e_classnotreg,
                 "REGDB_E_CLASSNOTREG (DirectMusic is not supported "
                 "here; the title runs silent)");
}

}  // extern "C"

namespace {

// ---- Named CoCreateInstance personalities ----
// Registering a factory that fails is what makes the failure named: the
// ole bridge logs "personality N" and our factory logs the class in
// plain words, instead of the bare-GUID REGDB_E_CLASSNOTREG an
// unregistered CLSID gets. The HRESULT is the same either way; no
// object is ever handed out.
struct named_class {
  const char* family;  // "DirectShow" / "DirectMusic"
  const char* name;    // "FilterGraph", "DirectMusicPerformance", ...
  const char* fate;    // what the title loses, in plain words
  u8 clsid[16];        // GUID memory order (Data1/2/3 little-endian)
  std::atomic<bool> logged{false};
};

int named_class_factory(const void* iid, void** out, void* user) {
  (void)iid;
  if (out) *out = nullptr;
  auto* cls = static_cast<named_class*>(user);
  if (cls && !cls->logged.exchange(true)) {
    char line[256];
    snprintf(line, sizeof(line),
             "trt: %s CoCreateInstance(CLSID_%s) -> REGDB_E_CLASSNOTREG "
             "(%s)",
             cls->family, cls->name, cls->fate);
    trt_core_log(line);
  }
  return k_regdb_e_classnotreg;
}

// CLSIDs in GUID memory order. DirectShow set: the classes a cutscene
// title actually creates (graph, capture builder, device enumerator,
// filter mapper, VMR9, null renderer).
named_class g_directshow_classes[] = {
    {"DirectShow", "FilterGraph",
     "DirectShow filter graphs are not supported here; cutscene video "
     "must be skipped",
     {0xB3, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11, 0x9F, 0x53, 0x00,
      0x20, 0xAF, 0x0B, 0xA7, 0x70}},
    {"DirectShow", "FilterGraphNoThread",
     "DirectShow filter graphs are not supported here; cutscene video "
     "must be skipped",
     {0xB4, 0xEB, 0x36, 0xE4, 0x4F, 0x52, 0xCE, 0x11, 0x9F, 0x53, 0x00,
      0x20, 0xAF, 0x0B, 0xA7, 0x70}},
    {"DirectShow", "CaptureGraphBuilder2",
     "DirectShow capture graphs are not supported here",
     {0xE1, 0xB6, 0x87, 0xBF, 0x27, 0x8C, 0xD0, 0x11, 0xB3, 0xF0, 0x00,
      0xA0, 0xC9, 0x11, 0xCE, 0x86}},
    {"DirectShow", "SystemDeviceEnum",
     "DirectShow device enumeration is not supported here",
     {0x10, 0x5D, 0xBE, 0x62, 0xEB, 0x60, 0xD0, 0x11, 0xBD, 0x3B, 0x00,
      0xA0, 0xC9, 0x11, 0xCE, 0x86}},
    {"DirectShow", "FilterMapper2",
     "DirectShow filter enumeration is not supported here",
     {0x00, 0x22, 0xA4, 0xCD, 0x88, 0xBD, 0xD0, 0x11, 0xBD, 0x4E, 0x00,
      0xA0, 0xC9, 0x11, 0xCE, 0x86}},
    {"DirectShow", "VideoMixingRenderer9",
     "the DirectShow Video Mixing Renderer is not supported here",
     {0xF3, 0xAB, 0xB4, 0x51, 0x8F, 0x74, 0x3B, 0x4B, 0xA2, 0x76, 0xC8,
      0x28, 0x33, 0x0E, 0x92, 0x6A}},
    {"DirectShow", "NullRenderer",
     "DirectShow filter graphs are not supported here",
     {0xA4, 0x00, 0xF4, 0xC1, 0x08, 0x3F, 0xD3, 0x11, 0x9F, 0x0B, 0x00,
      0x60, 0x08, 0x03, 0x9E, 0x37}},
};

// DirectMusic set: performance/loader/segment are the entry classes;
// the rest are the objects a score title creates directly.
named_class g_directmusic_classes[] = {
    {"DirectMusic", "DirectMusic",
     "DirectMusic is not supported here; the title runs silent",
     {0x80, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicPerformance",
     "DirectMusic is not supported here; the title runs silent",
     {0x81, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicSegment",
     "DirectMusic is not supported here; the title runs silent",
     {0x82, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicSegmentState",
     "DirectMusic is not supported here; the title runs silent",
     {0x83, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicGraph",
     "DirectMusic is not supported here; the title runs silent",
     {0x84, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicStyle",
     "DirectMusic is not supported here; the title runs silent",
     {0x8A, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicChordMap",
     "DirectMusic is not supported here; the title runs silent",
     {0x8F, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicComposer",
     "DirectMusic is not supported here; the title runs silent",
     {0x90, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicLoader",
     "DirectMusic is not supported here; the title runs silent",
     {0x92, 0x28, 0xAC, 0xD2, 0x9B, 0xB3, 0xD1, 0x11, 0x87, 0x04, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xBD}},
    {"DirectMusic", "DirectMusicBand",
     "DirectMusic is not supported here; the title runs silent",
     {0x00, 0x9E, 0xBA, 0x79, 0xEE, 0xB6, 0xD1, 0x11, 0x86, 0xBE, 0x00,
      0xC0, 0x4F, 0xBF, 0x8F, 0xEF}},
    {"DirectMusic", "DirectMusicContainer",
     "DirectMusic is not supported here; the title runs silent",
     {0x80, 0xE3, 0x01, 0x93, 0x22, 0x1F, 0xD3, 0x11, 0x82, 0x26, 0xD2,
      0xFA, 0x76, 0x25, 0x5D, 0x47}},
    {"DirectMusic", "DirectMusicSong",
     "DirectMusic is not supported here; the title runs silent",
     {0xA5, 0xF0, 0xD5, 0xAE, 0x72, 0xD9, 0x3D, 0x48, 0xA3, 0x84, 0x64,
      0x9D, 0xFE, 0xB9, 0xC1, 0x81}},
    {"DirectMusic", "DirectMusicScript",
     "DirectMusic is not supported here; the title runs silent",
     {0x13, 0x50, 0x0B, 0x81, 0x8D, 0xE8, 0xD2, 0x11, 0x8B, 0xC1, 0x00,
      0x60, 0x08, 0x93, 0xB1, 0xB6}},
    {"DirectMusic", "DirectMusicAudioPathConfig",
     "DirectMusic is not supported here; the title runs silent",
     {0xA0, 0x9C, 0x0B, 0xEE, 0x1E, 0xA8, 0xD3, 0x11, 0x9B, 0xD1, 0x00,
      0x80, 0xC7, 0x15, 0x0A, 0x74}},
    {"DirectMusic", "DirectMusicSynthSink",
     "DirectMusic is not supported here; the title runs silent",
     {0xE3, 0x7C, 0xC1, 0xAE, 0x14, 0xA5, 0xD1, 0x11, 0xAF, 0xA6, 0x00,
      0xAA, 0x00, 0x24, 0xD8, 0xB6}},
    {"DirectMusic", "DirectMusicSection",
     "DirectMusic is not supported here; the title runs silent",
     {0x41, 0x72, 0x03, 0x3F, 0x4E, 0x41, 0xD1, 0x11, 0xA7, 0xCE, 0x00,
      0xA0, 0xC9, 0x13, 0xF7, 0x3C}},
    {"DirectMusic", "DirectMusicTemplate",
     "DirectMusic is not supported here; the title runs silent",
     {0x65, 0xCC, 0x0B, 0xD3, 0xE8, 0x60, 0xD1, 0x11, 0xA7, 0xCE, 0x00,
      0xA0, 0xC9, 0x13, 0xF7, 0x3C}},
};

void register_named_classes() {
  for (named_class& cls : g_directshow_classes)
    trt_ole_register_class(cls.clsid, &named_class_factory, &cls);
  for (named_class& cls : g_directmusic_classes)
    trt_ole_register_class(cls.clsid, &named_class_factory, &cls);
}

}  // namespace

extern "C" {

// ---- sensapi.dll: System Event Notification Service connectivity ----
// Real answer, same probe wininet's InternetGetConnectedState uses: a
// TCP connect to a public DNS server with a 1s timeout. Never a
// constant. NETWORK_ALIVE_LAN is the only flag this console can
// truthfully report (no dial-up WAN, no AOL).
int TRT_GUEST_ABI trt_hs_IsNetworkAlive(u32* flags) {
  if (!flags) {
    trt_SetLastError(k_error_invalid_parameter);
    return 0;
  }
  const int up = trt_net_probe("8.8.8.8", 53, 1000);
  *flags = up ? 0x00000001u /* NETWORK_ALIVE_LAN */ : 0;
  if (!up)
    log_once("sensapi", "IsNetworkAlive",
             "FALSE (live TCP probe failed; no network path)");
  trt_SetLastError(0);
  return up ? 1 : 0;
}

namespace {

// Extract the host from a destination that may be a bare host name/IP
// or a URL. Returns false when nothing host-like remains.
bool destination_host(const char* dest, char* host, size_t host_cap) {
  if (!dest || !*dest) return false;
  const char* p = dest;
  const char* scheme = strstr(p, "://");
  if (scheme) p = scheme + 3;
  size_t n = 0;
  while (p[n] && p[n] != '/' && p[n] != ':' && p[n] != '?' && p[n] != '#') {
    if (n + 1 >= host_cap) return false;
    host[n] = p[n];
    ++n;
  }
  host[n] = '\0';
  return n > 0;
}

// QOCINFO { DWORD dwSize; DWORD dwFlags; DWORD dwInSpeed; DWORD
// dwOutSpeed; } — speeds are left at the caller's values on success
// only when we know them, which we do not: they are zeroed (unknown),
// never invented bandwidth.
int destination_reachable(const char* host, void* qoc) {
  char clean[256];
  if (!destination_host(host, clean, sizeof(clean))) {
    trt_SetLastError(k_error_invalid_parameter);
    return 0;
  }
  // A real connection attempt to the named destination. HTTP/HTTPS
  // ports are the reachable-service ports a game destination serves;
  // a host that accepts neither is reported unreachable, not assumed.
  const int up = trt_net_probe(clean, 443, 1000) ||
                 trt_net_probe(clean, 80, 1000);
  if (qoc) {
    u32* fields = static_cast<u32*>(qoc);
    // dwSize (fields[0]) is the caller's; only fill what fits in it.
    if (fields[0] >= 8) fields[1] = up ? 0x00000001u : 0;
    if (fields[0] >= 12) fields[2] = 0;
    if (fields[0] >= 16) fields[3] = 0;
  }
  if (!up) {
    log_once("sensapi", "IsDestinationReachable",
             "FALSE (live TCP probe to the destination failed)");
    trt_SetLastError(k_error_host_unreachable);
    return 0;
  }
  trt_SetLastError(0);
  return 1;
}

}  // namespace

int TRT_GUEST_ABI trt_hs_IsDestinationReachableA(const char* dest,
                                                void* qoc) {
  return destination_reachable(dest, qoc);
}
int TRT_GUEST_ABI trt_hs_IsDestinationReachableW(const u16* dest, void* qoc) {
  if (!dest) {
    trt_SetLastError(k_error_invalid_parameter);
    return 0;
  }
  char narrow[512];
  size_t n = 0;
  while (dest[n] && n + 1 < sizeof(narrow)) {
    narrow[n] = dest[n] < 0x80 ? static_cast<char>(dest[n]) : '?';
    ++n;
  }
  narrow[n] = '\0';
  return destination_reachable(narrow, qoc);
}

// ---- rasapi32.dll: Remote Access Service (dial-up/VPN) ----
// There is no RAS stack, phonebook, or modem here. Enumeration is
// truthful-empty (zero connections/entries/devices); anything that
// would dial or act on a connection fails named. Return values are
// RAS/Win32 error codes, as documented.
namespace {

u32 ras_enum_empty(const char* what, u32* cb, u32* count) {
  if (!cb || !count) return k_error_invalid_parameter;
  *count = 0;
  *cb = 0;  // zero entries need zero bytes
  log_once("rasapi32", what,
           "success with zero entries (no RAS connections, phonebook "
           "entries, or devices exist here)");
  return 0;
}

u32 ras_dial(const char* what, void** conn_out) {
  if (conn_out) *conn_out = nullptr;
  return err_fail("rasapi32", what, k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no dial-up/VPN stack exists "
                  "here)");
}

u32 ras_invalid_handle(const char* what) {
  return err_fail("rasapi32", what, k_error_invalid_handle,
                  "ERROR_INVALID_HANDLE (no RAS connection can exist "
                  "here)");
}

}  // namespace

u32 TRT_GUEST_ABI trt_hs_RasDialA(const void* extensions,
                                  const char* phonebook, void* params,
                                  u32 notifier_type, void* notifier,
                                  void** conn_out) {
  (void)extensions;
  (void)phonebook;
  (void)params;
  (void)notifier_type;
  (void)notifier;
  return ras_dial("RasDialA", conn_out);
}
u32 TRT_GUEST_ABI trt_hs_RasDialW(const void* extensions,
                                  const u16* phonebook, void* params,
                                  u32 notifier_type, void* notifier,
                                  void** conn_out) {
  (void)extensions;
  (void)phonebook;
  (void)params;
  (void)notifier_type;
  (void)notifier;
  return ras_dial("RasDialW", conn_out);
}
u32 TRT_GUEST_ABI trt_hs_RasEnumConnectionsA(void* conns, u32* cb,
                                             u32* count) {
  (void)conns;
  return ras_enum_empty("RasEnumConnectionsA", cb, count);
}
u32 TRT_GUEST_ABI trt_hs_RasEnumConnectionsW(void* conns, u32* cb,
                                             u32* count) {
  (void)conns;
  return ras_enum_empty("RasEnumConnectionsW", cb, count);
}
u32 TRT_GUEST_ABI trt_hs_RasEnumEntriesA(void* reserved,
                                         const char* phonebook, void* entries,
                                         u32* cb, u32* count) {
  (void)reserved;
  (void)phonebook;
  (void)entries;
  return ras_enum_empty("RasEnumEntriesA", cb, count);
}
u32 TRT_GUEST_ABI trt_hs_RasEnumEntriesW(void* reserved,
                                         const u16* phonebook, void* entries,
                                         u32* cb, u32* count) {
  (void)reserved;
  (void)phonebook;
  (void)entries;
  return ras_enum_empty("RasEnumEntriesW", cb, count);
}
u32 TRT_GUEST_ABI trt_hs_RasEnumDevicesA(void* devices, u32* cb,
                                         u32* count) {
  (void)devices;
  return ras_enum_empty("RasEnumDevicesA", cb, count);
}
u32 TRT_GUEST_ABI trt_hs_RasEnumDevicesW(void* devices, u32* cb,
                                         u32* count) {
  (void)devices;
  return ras_enum_empty("RasEnumDevicesW", cb, count);
}
u32 TRT_GUEST_ABI trt_hs_RasGetConnectStatusA(void* conn, void* status) {
  (void)conn;
  (void)status;
  return ras_invalid_handle("RasGetConnectStatusA");
}
u32 TRT_GUEST_ABI trt_hs_RasGetConnectStatusW(void* conn, void* status) {
  (void)conn;
  (void)status;
  return ras_invalid_handle("RasGetConnectStatusW");
}
u32 TRT_GUEST_ABI trt_hs_RasHangUpA(void* conn) {
  (void)conn;
  return ras_invalid_handle("RasHangUpA");
}
u32 TRT_GUEST_ABI trt_hs_RasHangUpW(void* conn) {
  (void)conn;
  return ras_invalid_handle("RasHangUpW");
}
u32 TRT_GUEST_ABI trt_hs_RasGetProjectionInfoA(void* conn, u32 projection,
                                               void* buf, u32* cb) {
  (void)conn;
  (void)projection;
  (void)buf;
  if (cb) *cb = 0;
  return ras_invalid_handle("RasGetProjectionInfoA");
}
u32 TRT_GUEST_ABI trt_hs_RasGetProjectionInfoW(void* conn, u32 projection,
                                               void* buf, u32* cb) {
  (void)conn;
  (void)projection;
  (void)buf;
  if (cb) *cb = 0;
  return ras_invalid_handle("RasGetProjectionInfoW");
}
u32 TRT_GUEST_ABI trt_hs_RasGetEntryPropertiesA(const char* phonebook,
                                                const char* entry, void* props,
                                                u32* cb_props,
                                                void* device_info,
                                                u32* cb_device_info) {
  (void)phonebook;
  (void)entry;
  (void)props;
  (void)device_info;
  if (cb_props) *cb_props = 0;
  if (cb_device_info) *cb_device_info = 0;
  return err_fail("rasapi32", "RasGetEntryPropertiesA",
                  k_error_cannot_find_phonebook_entry,
                  "ERROR_CANNOT_FIND_PHONEBOOK_ENTRY (no RAS phonebook "
                  "exists here)");
}
u32 TRT_GUEST_ABI trt_hs_RasGetEntryPropertiesW(const u16* phonebook,
                                                const u16* entry, void* props,
                                                u32* cb_props,
                                                void* device_info,
                                                u32* cb_device_info) {
  (void)phonebook;
  (void)entry;
  (void)props;
  (void)device_info;
  if (cb_props) *cb_props = 0;
  if (cb_device_info) *cb_device_info = 0;
  return err_fail("rasapi32", "RasGetEntryPropertiesW",
                  k_error_cannot_find_phonebook_entry,
                  "ERROR_CANNOT_FIND_PHONEBOOK_ENTRY (no RAS phonebook "
                  "exists here)");
}
u32 TRT_GUEST_ABI trt_hs_RasValidateEntryNameA(const char* phonebook,
                                               const char* entry) {
  (void)phonebook;
  (void)entry;
  return err_fail("rasapi32", "RasValidateEntryNameA",
                  k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS phonebook exists here)");
}
u32 TRT_GUEST_ABI trt_hs_RasValidateEntryNameW(const u16* phonebook,
                                               const u16* entry) {
  (void)phonebook;
  (void)entry;
  return err_fail("rasapi32", "RasValidateEntryNameW",
                  k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS phonebook exists here)");
}
u32 TRT_GUEST_ABI trt_hs_RasGetCountryInfoA(void* info, u32* cb) {
  (void)info;
  if (cb) *cb = 0;
  return err_fail("rasapi32", "RasGetCountryInfoA", k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS stack exists here)");
}
u32 TRT_GUEST_ABI trt_hs_RasGetCountryInfoW(void* info, u32* cb) {
  (void)info;
  if (cb) *cb = 0;
  return err_fail("rasapi32", "RasGetCountryInfoW", k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no RAS stack exists here)");
}

// RasGetErrorStringA/W: really formats (generic text with the code,
// not Microsoft's string table). ERROR_BUFFER_TOO_SMALL when the
// buffer cannot hold the whole string, as documented.
namespace {

void ras_error_text(u32 error, char* text, size_t cap) {
  const char* known = nullptr;
  switch (error) {
    case k_error_not_supported: known = "not supported"; break;
    case k_error_invalid_handle: known = "invalid handle"; break;
    case k_error_invalid_parameter: known = "invalid parameter"; break;
    case k_error_cannot_find_phonebook_entry:
      known = "cannot find phonebook entry";
      break;
    default: break;
  }
  if (known)
    snprintf(text, cap, "RAS error %u (%s)", error, known);
  else
    snprintf(text, cap, "RAS error %u", error);
}

}  // namespace

u32 TRT_GUEST_ABI trt_hs_RasGetErrorStringA(u32 error, char* buf, u32 size) {
  if (!buf || size == 0) return k_error_invalid_parameter;
  char text[96];
  ras_error_text(error, text, sizeof(text));
  const u32 need = static_cast<u32>(strlen(text)) + 1;
  if (size < need) return k_error_buffer_too_small;
  memcpy(buf, text, need);
  return 0;
}
u32 TRT_GUEST_ABI trt_hs_RasGetErrorStringW(u32 error, u16* buf, u32 size) {
  if (!buf || size == 0) return k_error_invalid_parameter;
  char text[96];
  ras_error_text(error, text, sizeof(text));
  const u32 need = static_cast<u32>(strlen(text)) + 1;
  if (size < need) return k_error_buffer_too_small;
  for (u32 i = 0; i < need; ++i) buf[i] = static_cast<u16>(text[i]);
  return 0;
}

}  // extern "C"

namespace {

// ---- httpapi.dll: HTTP Server API ----
// No HTTP server exists in Dev Mode and none is simulated: a title
// that wants to self-host gets ERROR_NOT_SUPPORTED at HttpInitialize
// (the documented first call) instead of a fake request queue that
// never receives anything. ID/handle-based close/cancel calls answer
// ERROR_INVALID_HANDLE / ERROR_INVALID_PARAMETER because no such
// object can exist. HTTPAPI_VERSION is a 4-byte struct passed by
// value (one x86 slot); the *_ID types are u64 (two x86 slots, wide
// mask in x86_bridge.cpp).
u32 http_not_supported(const char* what) {
  return err_fail("httpapi", what, k_error_not_supported,
                  "ERROR_NOT_SUPPORTED (no HTTP server exists here)");
}
u32 http_invalid_handle(const char* what) {
  return err_fail("httpapi", what, k_error_invalid_handle,
                  "ERROR_INVALID_HANDLE (no HTTP request queue can "
                  "exist here)");
}
u32 http_invalid_parameter(const char* what) {
  return err_fail("httpapi", what, k_error_invalid_parameter,
                  "ERROR_INVALID_PARAMETER (no HTTP server session or "
                  "URL group can exist here)");
}
void* invalid_handle_value() {
  return reinterpret_cast<void*>(static_cast<uintptr_t>(~0ull));
}

}  // namespace

extern "C" {

u32 TRT_GUEST_ABI trt_hs_HttpInitialize(u32 version, u32 flags,
                                        void* reserved) {
  (void)version;
  (void)flags;
  (void)reserved;
  return http_not_supported("HttpInitialize");
}
u32 TRT_GUEST_ABI trt_hs_HttpTerminate(u32 flags, void* reserved) {
  (void)flags;
  (void)reserved;
  return http_not_supported("HttpTerminate");
}
u32 TRT_GUEST_ABI trt_hs_HttpCreateHttpHandle(void** handle_out,
                                              u32 reserved) {
  (void)reserved;
  if (handle_out) *handle_out = invalid_handle_value();
  return http_not_supported("HttpCreateHttpHandle");
}
u32 TRT_GUEST_ABI trt_hs_HttpCreateRequestQueue(u32 version, const u16* name,
                                                void* security, u32 flags,
                                                void** handle_out) {
  (void)version;
  (void)name;
  (void)security;
  (void)flags;
  if (handle_out) *handle_out = invalid_handle_value();
  return http_not_supported("HttpCreateRequestQueue");
}
u32 TRT_GUEST_ABI trt_hs_HttpCloseRequestQueue(void* handle) {
  (void)handle;
  return http_invalid_handle("HttpCloseRequestQueue");
}
u32 TRT_GUEST_ABI trt_hs_HttpCreateServerSession(u32 version, u64* id_out,
                                                 u32 reserved) {
  (void)version;
  (void)reserved;
  if (id_out) *id_out = 0;
  return http_not_supported("HttpCreateServerSession");
}
u32 TRT_GUEST_ABI trt_hs_HttpCloseServerSession(u64 id) {
  (void)id;
  return http_invalid_parameter("HttpCloseServerSession");
}
u32 TRT_GUEST_ABI trt_hs_HttpCreateUrlGroup(u64 session_id, u64* id_out,
                                            u32 reserved) {
  (void)session_id;
  (void)reserved;
  if (id_out) *id_out = 0;
  return http_not_supported("HttpCreateUrlGroup");
}
u32 TRT_GUEST_ABI trt_hs_HttpCloseUrlGroup(u64 id) {
  (void)id;
  return http_invalid_parameter("HttpCloseUrlGroup");
}
u32 TRT_GUEST_ABI trt_hs_HttpAddUrlToUrlGroup(u64 group_id, const u16* url,
                                              u64 context, u32 reserved) {
  (void)group_id;
  (void)url;
  (void)context;
  (void)reserved;
  return http_invalid_parameter("HttpAddUrlToUrlGroup");
}
u32 TRT_GUEST_ABI trt_hs_HttpRemoveUrlFromUrlGroup(u64 group_id,
                                                   const u16* url, u32 flags) {
  (void)group_id;
  (void)url;
  (void)flags;
  return http_invalid_parameter("HttpRemoveUrlFromUrlGroup");
}
u32 TRT_GUEST_ABI trt_hs_HttpReceiveHttpRequest(void* queue, u64 request_id,
                                                u32 flags, void* request,
                                                u32 size, u32* bytes_out,
                                                void* overlapped) {
  (void)queue;
  (void)request_id;
  (void)flags;
  (void)request;
  (void)size;
  (void)overlapped;
  if (bytes_out) *bytes_out = 0;
  return http_not_supported("HttpReceiveHttpRequest");
}
u32 TRT_GUEST_ABI trt_hs_HttpSendHttpResponse(void* queue, u64 request_id,
                                              u32 flags, void* response,
                                              void* cache_policy,
                                              u32* bytes_out, void* reserved1,
                                              u32 reserved2, void* overlapped,
                                              void* log_data) {
  (void)queue;
  (void)request_id;
  (void)flags;
  (void)response;
  (void)cache_policy;
  (void)reserved1;
  (void)reserved2;
  (void)overlapped;
  (void)log_data;
  if (bytes_out) *bytes_out = 0;
  return http_not_supported("HttpSendHttpResponse");
}
u32 TRT_GUEST_ABI trt_hs_HttpCancelHttpRequest(void* queue, u64 request_id,
                                               void* overlapped) {
  (void)queue;
  (void)request_id;
  (void)overlapped;
  return http_invalid_handle("HttpCancelHttpRequest");
}
u32 TRT_GUEST_ABI trt_hs_HttpWaitForDisconnect(void* queue, u64 connection_id,
                                               void* overlapped) {
  (void)queue;
  (void)connection_id;
  (void)overlapped;
  return http_invalid_handle("HttpWaitForDisconnect");
}
u32 TRT_GUEST_ABI trt_hs_HttpSetUrlGroupProperty(u64 group_id, u32 property,
                                                 void* info, u32 length) {
  (void)group_id;
  (void)property;
  (void)info;
  (void)length;
  return http_invalid_parameter("HttpSetUrlGroupProperty");
}
u32 TRT_GUEST_ABI trt_hs_HttpQueryUrlGroupProperty(u64 group_id, u32 property,
                                                   void* info, u32 length,
                                                   u32* return_length) {
  (void)group_id;
  (void)property;
  (void)info;
  (void)length;
  if (return_length) *return_length = 0;
  return http_invalid_parameter("HttpQueryUrlGroupProperty");
}
u32 TRT_GUEST_ABI trt_hs_HttpSetServerSessionProperty(u64 session_id,
                                                      u32 property, void* info,
                                                      u32 length) {
  (void)session_id;
  (void)property;
  (void)info;
  (void)length;
  return http_invalid_parameter("HttpSetServerSessionProperty");
}
u32 TRT_GUEST_ABI trt_hs_HttpQueryServerSessionProperty(u64 session_id,
                                                        u32 property,
                                                        void* info, u32 length,
                                                        u32* return_length) {
  (void)session_id;
  (void)property;
  (void)info;
  (void)length;
  if (return_length) *return_length = 0;
  return http_invalid_parameter("HttpQueryServerSessionProperty");
}
u32 TRT_GUEST_ABI trt_hs_HttpSetRequestQueueProperty(void* queue, u32 property,
                                                     void* info, u32 length) {
  (void)queue;
  (void)property;
  (void)info;
  (void)length;
  return http_invalid_handle("HttpSetRequestQueueProperty");
}
u32 TRT_GUEST_ABI trt_hs_HttpQueryRequestQueueProperty(void* queue,
                                                       u32 property, void* info,
                                                       u32 length,
                                                       u32* return_length) {
  (void)queue;
  (void)property;
  (void)info;
  (void)length;
  if (return_length) *return_length = 0;
  return http_invalid_handle("HttpQueryRequestQueueProperty");
}

// ---- websocket.dll: Win32 WebSocket API ----
// Distinct from WinHTTP WebSocket (present in bridge_winhttp). No
// client/server handle is created and no handshake is faked: every
// entry point returns E_NOTIMPL named. A real client over the WinHTTP
// framing is a follow-up, not this surface.
namespace {

i32 websocket_not_supported(const char* what) {
  return hr_fail("websocket", what, k_e_notimpl,
                 "E_NOTIMPL (the Win32 WebSocket API is not supported "
                 "here)");
}

}  // namespace

i32 TRT_GUEST_ABI trt_hs_WebSocketCreateClientHandle(void* properties,
                                                     u32 property_count,
                                                     void** handle_out) {
  (void)properties;
  (void)property_count;
  if (handle_out) *handle_out = nullptr;
  return websocket_not_supported("WebSocketCreateClientHandle");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketCreateServerHandle(void* properties,
                                                     u32 property_count,
                                                     void** handle_out) {
  (void)properties;
  (void)property_count;
  if (handle_out) *handle_out = nullptr;
  return websocket_not_supported("WebSocketCreateServerHandle");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketBeginClientHandshake(
    void* handle, void* additional_headers, u32 additional_header_count,
    void* initial_headers, u32 initial_header_count, void* properties,
    u32 property_count) {
  (void)handle;
  (void)additional_headers;
  (void)additional_header_count;
  (void)initial_headers;
  (void)initial_header_count;
  (void)properties;
  (void)property_count;
  return websocket_not_supported("WebSocketBeginClientHandshake");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketEndClientHandshake(
    void* handle, u32 status_code, void* additional_headers,
    u32 additional_header_count, void* selected_extensions,
    u32 selected_extension_count, void* properties, u32 property_count) {
  (void)handle;
  (void)status_code;
  (void)additional_headers;
  (void)additional_header_count;
  (void)selected_extensions;
  (void)selected_extension_count;
  (void)properties;
  (void)property_count;
  return websocket_not_supported("WebSocketEndClientHandshake");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketBeginServerHandshake(
    void* handle, void* subprotocols, u32 subprotocol_count, void* extensions,
    u32 extension_count, void* headers, u32 header_count) {
  (void)handle;
  (void)subprotocols;
  (void)subprotocol_count;
  (void)extensions;
  (void)extension_count;
  (void)headers;
  (void)header_count;
  return websocket_not_supported("WebSocketBeginServerHandshake");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketEndServerHandshake(void* handle) {
  (void)handle;
  return websocket_not_supported("WebSocketEndServerHandshake");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketSend(void* handle, u32 buffer_type,
                                       void* buffer, void* async_context) {
  (void)handle;
  (void)buffer_type;
  (void)buffer;
  (void)async_context;
  return websocket_not_supported("WebSocketSend");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketReceive(void* handle, u32 buffer_type,
                                          void* buffer, void* async_context) {
  (void)handle;
  (void)buffer_type;
  (void)buffer;
  (void)async_context;
  return websocket_not_supported("WebSocketReceive");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketGetAction(void* handle, u32 queue,
                                            void* buffer,
                                            u32* data_transferred,
                                            u32* buffer_type, u32* action,
                                            void** action_context) {
  (void)handle;
  (void)queue;
  (void)buffer;
  if (data_transferred) *data_transferred = 0;
  if (buffer_type) *buffer_type = 0;
  if (action) *action = 0;
  if (action_context) *action_context = nullptr;
  return websocket_not_supported("WebSocketGetAction");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketCompleteAction(void* handle,
                                                 void* action_context,
                                                 u32 bytes_transferred) {
  (void)handle;
  (void)action_context;
  (void)bytes_transferred;
  return websocket_not_supported("WebSocketCompleteAction");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketAbortHandle(void* handle) {
  (void)handle;
  return websocket_not_supported("WebSocketAbortHandle");
}
i32 TRT_GUEST_ABI trt_hs_WebSocketDeleteHandle(void* handle) {
  (void)handle;
  return websocket_not_supported("WebSocketDeleteHandle");
}

// ---- registration ----
namespace {

constexpr unsigned char k_named = TRT_IMPL_NAMED_SILENT;
constexpr unsigned char k_real = TRT_IMPL_REAL;

#define HS_NAMED(name, fn) {name, (void*)&fn, k_named}
#define HS_REAL(name, fn) {name, (void*)&fn, k_real}
#define HS_COUNT(table) (int)(sizeof(table) / sizeof(table[0]))

const trt_named_fn k_dshow_server[] = {
    HS_NAMED("DllCanUnloadNow", trt_hs_dshow_DllCanUnloadNow),
    HS_NAMED("DllGetClassObject", trt_hs_dshow_DllGetClassObject),
    HS_NAMED("DllRegisterServer", trt_hs_dshow_DllRegisterServer),
    HS_NAMED("DllUnregisterServer", trt_hs_dshow_DllUnregisterServer),
    HS_NAMED("DllInstall", trt_hs_dshow_DllInstall),
};

const trt_named_fn k_quartz[] = {
    HS_NAMED("DllCanUnloadNow", trt_hs_dshow_DllCanUnloadNow),
    HS_NAMED("DllGetClassObject", trt_hs_dshow_DllGetClassObject),
    HS_NAMED("DllRegisterServer", trt_hs_dshow_DllRegisterServer),
    HS_NAMED("DllUnregisterServer", trt_hs_dshow_DllUnregisterServer),
    HS_NAMED("DllInstall", trt_hs_dshow_DllInstall),
    HS_REAL("AMGetErrorTextA", trt_hs_AMGetErrorTextA),
    HS_REAL("AMGetErrorTextW", trt_hs_AMGetErrorTextW),
};

const trt_named_fn k_msdmo[] = {
    HS_NAMED("DllCanUnloadNow", trt_hs_dshow_DllCanUnloadNow),
    HS_NAMED("DllGetClassObject", trt_hs_dshow_DllGetClassObject),
    HS_NAMED("DllRegisterServer", trt_hs_dshow_DllRegisterServer),
    HS_NAMED("DllUnregisterServer", trt_hs_dshow_DllUnregisterServer),
    HS_NAMED("DllInstall", trt_hs_dshow_DllInstall),
    HS_NAMED("DMOEnum", trt_hs_DMOEnum),
    HS_NAMED("DMOGetName", trt_hs_DMOGetName),
    HS_NAMED("DMOGetTypes", trt_hs_DMOGetTypes),
    HS_NAMED("DMORegister", trt_hs_DMORegister),
    HS_NAMED("DMOUnregister", trt_hs_DMOUnregister),
};

const trt_named_fn k_dmusic_server[] = {
    HS_NAMED("DllCanUnloadNow", trt_hs_dmusic_DllCanUnloadNow),
    HS_NAMED("DllGetClassObject", trt_hs_dmusic_DllGetClassObject),
    HS_NAMED("DllRegisterServer", trt_hs_dmusic_DllRegisterServer),
    HS_NAMED("DllUnregisterServer", trt_hs_dmusic_DllUnregisterServer),
    HS_NAMED("DllInstall", trt_hs_dmusic_DllInstall),
};

const trt_named_fn k_dmusic[] = {
    HS_NAMED("DllCanUnloadNow", trt_hs_dmusic_DllCanUnloadNow),
    HS_NAMED("DllGetClassObject", trt_hs_dmusic_DllGetClassObject),
    HS_NAMED("DllRegisterServer", trt_hs_dmusic_DllRegisterServer),
    HS_NAMED("DllUnregisterServer", trt_hs_dmusic_DllUnregisterServer),
    HS_NAMED("DllInstall", trt_hs_dmusic_DllInstall),
    HS_NAMED("DirectMusicCreate", trt_hs_DirectMusicCreate),
};

const trt_named_fn k_sensapi[] = {
    HS_REAL("IsNetworkAlive", trt_hs_IsNetworkAlive),
    HS_REAL("IsDestinationReachableA", trt_hs_IsDestinationReachableA),
    HS_REAL("IsDestinationReachableW", trt_hs_IsDestinationReachableW),
};

const trt_named_fn k_rasapi32[] = {
    HS_NAMED("RasDialA", trt_hs_RasDialA),
    HS_NAMED("RasDialW", trt_hs_RasDialW),
    HS_NAMED("RasEnumConnectionsA", trt_hs_RasEnumConnectionsA),
    HS_NAMED("RasEnumConnectionsW", trt_hs_RasEnumConnectionsW),
    HS_NAMED("RasEnumEntriesA", trt_hs_RasEnumEntriesA),
    HS_NAMED("RasEnumEntriesW", trt_hs_RasEnumEntriesW),
    HS_NAMED("RasEnumDevicesA", trt_hs_RasEnumDevicesA),
    HS_NAMED("RasEnumDevicesW", trt_hs_RasEnumDevicesW),
    HS_NAMED("RasGetConnectStatusA", trt_hs_RasGetConnectStatusA),
    HS_NAMED("RasGetConnectStatusW", trt_hs_RasGetConnectStatusW),
    HS_NAMED("RasHangUpA", trt_hs_RasHangUpA),
    HS_NAMED("RasHangUpW", trt_hs_RasHangUpW),
    HS_NAMED("RasGetProjectionInfoA", trt_hs_RasGetProjectionInfoA),
    HS_NAMED("RasGetProjectionInfoW", trt_hs_RasGetProjectionInfoW),
    HS_NAMED("RasGetEntryPropertiesA", trt_hs_RasGetEntryPropertiesA),
    HS_NAMED("RasGetEntryPropertiesW", trt_hs_RasGetEntryPropertiesW),
    HS_NAMED("RasValidateEntryNameA", trt_hs_RasValidateEntryNameA),
    HS_NAMED("RasValidateEntryNameW", trt_hs_RasValidateEntryNameW),
    HS_NAMED("RasGetCountryInfoA", trt_hs_RasGetCountryInfoA),
    HS_NAMED("RasGetCountryInfoW", trt_hs_RasGetCountryInfoW),
    HS_REAL("RasGetErrorStringA", trt_hs_RasGetErrorStringA),
    HS_REAL("RasGetErrorStringW", trt_hs_RasGetErrorStringW),
};

const trt_named_fn k_httpapi[] = {
    HS_NAMED("HttpInitialize", trt_hs_HttpInitialize),
    HS_NAMED("HttpTerminate", trt_hs_HttpTerminate),
    HS_NAMED("HttpCreateHttpHandle", trt_hs_HttpCreateHttpHandle),
    HS_NAMED("HttpCreateRequestQueue", trt_hs_HttpCreateRequestQueue),
    HS_NAMED("HttpCloseRequestQueue", trt_hs_HttpCloseRequestQueue),
    HS_NAMED("HttpCreateServerSession", trt_hs_HttpCreateServerSession),
    HS_NAMED("HttpCloseServerSession", trt_hs_HttpCloseServerSession),
    HS_NAMED("HttpCreateUrlGroup", trt_hs_HttpCreateUrlGroup),
    HS_NAMED("HttpCloseUrlGroup", trt_hs_HttpCloseUrlGroup),
    HS_NAMED("HttpAddUrlToUrlGroup", trt_hs_HttpAddUrlToUrlGroup),
    HS_NAMED("HttpRemoveUrlFromUrlGroup", trt_hs_HttpRemoveUrlFromUrlGroup),
    HS_NAMED("HttpReceiveHttpRequest", trt_hs_HttpReceiveHttpRequest),
    HS_NAMED("HttpSendHttpResponse", trt_hs_HttpSendHttpResponse),
    HS_NAMED("HttpCancelHttpRequest", trt_hs_HttpCancelHttpRequest),
    HS_NAMED("HttpWaitForDisconnect", trt_hs_HttpWaitForDisconnect),
    HS_NAMED("HttpSetUrlGroupProperty", trt_hs_HttpSetUrlGroupProperty),
    HS_NAMED("HttpQueryUrlGroupProperty", trt_hs_HttpQueryUrlGroupProperty),
    HS_NAMED("HttpSetServerSessionProperty",
             trt_hs_HttpSetServerSessionProperty),
    HS_NAMED("HttpQueryServerSessionProperty",
             trt_hs_HttpQueryServerSessionProperty),
    HS_NAMED("HttpSetRequestQueueProperty",
             trt_hs_HttpSetRequestQueueProperty),
    HS_NAMED("HttpQueryRequestQueueProperty",
             trt_hs_HttpQueryRequestQueueProperty),
};

const trt_named_fn k_websocket[] = {
    HS_NAMED("WebSocketCreateClientHandle",
             trt_hs_WebSocketCreateClientHandle),
    HS_NAMED("WebSocketCreateServerHandle",
             trt_hs_WebSocketCreateServerHandle),
    HS_NAMED("WebSocketBeginClientHandshake",
             trt_hs_WebSocketBeginClientHandshake),
    HS_NAMED("WebSocketEndClientHandshake",
             trt_hs_WebSocketEndClientHandshake),
    HS_NAMED("WebSocketBeginServerHandshake",
             trt_hs_WebSocketBeginServerHandshake),
    HS_NAMED("WebSocketEndServerHandshake",
             trt_hs_WebSocketEndServerHandshake),
    HS_NAMED("WebSocketSend", trt_hs_WebSocketSend),
    HS_NAMED("WebSocketReceive", trt_hs_WebSocketReceive),
    HS_NAMED("WebSocketGetAction", trt_hs_WebSocketGetAction),
    HS_NAMED("WebSocketCompleteAction", trt_hs_WebSocketCompleteAction),
    HS_NAMED("WebSocketAbortHandle", trt_hs_WebSocketAbortHandle),
    HS_NAMED("WebSocketDeleteHandle", trt_hs_WebSocketDeleteHandle),
};

#undef HS_NAMED
#undef HS_REAL

}  // namespace

int trt_bridge_register_honest_surfaces(void) {
  // DirectShow (R5). strmiids is a GUID data module: registered empty,
  // like mfuuid, so the route and the preflight naming know it.
  trt_module_register("quartz.dll", TRT_ROUTE_BUILTIN, k_quartz,
                      HS_COUNT(k_quartz));
  trt_module_register("devenum.dll", TRT_ROUTE_BUILTIN, k_dshow_server,
                      HS_COUNT(k_dshow_server));
  trt_module_register("strmiids.dll", TRT_ROUTE_BUILTIN, nullptr, 0);
  trt_module_register("qcap.dll", TRT_ROUTE_BUILTIN, k_dshow_server,
                      HS_COUNT(k_dshow_server));
  trt_module_register("qedit.dll", TRT_ROUTE_BUILTIN, k_dshow_server,
                      HS_COUNT(k_dshow_server));
  trt_module_register("amstream.dll", TRT_ROUTE_BUILTIN, k_dshow_server,
                      HS_COUNT(k_dshow_server));
  trt_module_register("msdmo.dll", TRT_ROUTE_BUILTIN, k_msdmo,
                      HS_COUNT(k_msdmo));

  // DirectMusic (R6).
  trt_module_register("dmusic.dll", TRT_ROUTE_BUILTIN, k_dmusic,
                      HS_COUNT(k_dmusic));
  trt_module_register("dmime.dll", TRT_ROUTE_BUILTIN, k_dmusic_server,
                      HS_COUNT(k_dmusic_server));
  trt_module_register("dmband.dll", TRT_ROUTE_BUILTIN, k_dmusic_server,
                      HS_COUNT(k_dmusic_server));
  trt_module_register("dmloader.dll", TRT_ROUTE_BUILTIN, k_dmusic_server,
                      HS_COUNT(k_dmusic_server));
  trt_module_register("dmstyle.dll", TRT_ROUTE_BUILTIN, k_dmusic_server,
                      HS_COUNT(k_dmusic_server));
  trt_module_register("dmscript.dll", TRT_ROUTE_BUILTIN, k_dmusic_server,
                      HS_COUNT(k_dmusic_server));
  trt_module_register("dmsynth.dll", TRT_ROUTE_BUILTIN, k_dmusic_server,
                      HS_COUNT(k_dmusic_server));
  trt_module_register("dmusic32.dll", TRT_ROUTE_BUILTIN, k_dmusic_server,
                      HS_COUNT(k_dmusic_server));

  // Small network probes (R11).
  trt_module_register("sensapi.dll", TRT_ROUTE_BUILTIN, k_sensapi,
                      HS_COUNT(k_sensapi));
  trt_module_register("rasapi32.dll", TRT_ROUTE_BUILTIN, k_rasapi32,
                      HS_COUNT(k_rasapi32));
  trt_module_register("httpapi.dll", TRT_ROUTE_BUILTIN, k_httpapi,
                      HS_COUNT(k_httpapi));
  trt_module_register("websocket.dll", TRT_ROUTE_BUILTIN, k_websocket,
                      HS_COUNT(k_websocket));

  register_named_classes();
  return 0;
}

#undef HS_COUNT

}  // extern "C"
