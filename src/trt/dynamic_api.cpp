// tiramisu/src/trt/dynamic_api.cpp
// Honest-fail thunking for unresolved imports (R1, 2026-12-22).
//
// Replaces the former "autonomous synthesis" blanket, which returned
// name-inferred SUCCESS for every unresolved import (pseudo-handles,
// SteamAPI_Init -> 1, a universal COM object whose QueryInterface
// answered S_OK for any IID, FMOD/EOS/NvAPI/ags success codes). That
// masked coverage, contradicted bridge_steam's auth-only policy, and
// pushed games into states no real Windows produces, crashing later
// with no named cause.
//
// Now the thunk returns the family's documented FAILURE (see
// trt_dynamic_honest_fail_return), the bind is logged once by name, and
// telemetry records mod!sym in missing_imports + last_events so the
// crash queue and the launch verdict see the real gap. Anti-cheat/DRM
// modules are named NOT SUPPORTED; nothing here shims or bypasses them.
//
// Deliberate exceptions (explicit, not silent):
//  - SteamAPI_RestartAppIfNecessary -> 0 ("no restart"): mirrors
//    bridge_steam's auth-only policy. It claims nothing about Steam
//    being present; the following SteamAPI_Init honestly fails, and a
//    DRM'd build then fails its own verification visibly.
//  - crs_start_handler -> 0 (false): documented "crash reporter
//    disabled" answer; no reporter is faked as running.
//  - Bink* (non-open) -> 0: unreachable in correct code once BinkOpen
//    has honestly returned NULL; 0 is the no-wait/no-op answer for the
//    frame-pacing calls that might still be reached.
//  - tbs.dll -> TBS_E_TPM_NOT_FOUND: already honest before R1, kept.
//  - stdcall arg-count deduction: ABI necessity, not success.
#include "dynamic_api.h"
#include "thunk.h"
#include "trt.h"

#include <stdio.h>
#include <string.h>
#include <mutex>
#include <string>
#include <unordered_set>

namespace {

std::mutex g_synth_mu;
std::unordered_set<std::string> g_synthesized_symbols;

bool has_prefix(const char* s, const char* prefix) {
  return strncmp(s, prefix, strlen(prefix)) == 0;
}

// Sign-extend a 32-bit failure code (HRESULT / NVAPI status) into the
// 64-bit return register so both eax and rax readers see the failure.
uint64_t fail32(int32_t v) { return (uint64_t)(int64_t)v; }

constexpr int32_t kENotImpl = (int32_t)0x80004001;  // E_NOTIMPL

bool ci_contains(const char* hay, const char* needle) {
  const size_t nlen = strlen(needle);
  if (!nlen) return false;
  for (const char* p = hay; *p; ++p) {
    size_t i = 0;
    while (i < nlen && p[i]) {
      char a = p[i], b = needle[i];
      if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
      if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
      if (a != b) break;
      ++i;
    }
    if (i == nlen) return true;
  }
  return false;
}

} // namespace

extern "C" {

int trt_dynamic_is_not_supported_module(const char* module) {
  if (!module) return 0;
  // Anti-cheat and DRM/copy-protection: NOT SUPPORTED plainly. Detection
  // only, for the bind log / telemetry / verdict wording.
  static const char* const k_not_supported[] = {
      "easyanticheat", "beclient", "battleye", "vanguard", "ricochet",
      "xigncode", "gameguard", "nprotect", "punkbuster", "fairfight",
      "denuvo", "themida", "vmprotect", "securom", "starforce",
      "enigma", "arxan",
  };
  for (const char* name : k_not_supported)
    if (ci_contains(module, name)) return 1;
  return 0;
}

uint64_t trt_dynamic_honest_fail_return(const char* module, const char* symbol) {
  if (!symbol) return 0;
  if (symbol[0] == '#') return 0;  // ordinal: NULL/FALSE, never success

  // TPM Base Services: already honest before R1.
  if ((module && strcmp(module, "tbs.dll") == 0) ||
      has_prefix(symbol, "Tbsi_") || has_prefix(symbol, "Tbsip_")) {
    return 0x80284001u;  // TBS_E_TPM_NOT_FOUND
  }

  // Crash-reporter disable answer (see header exceptions). Before the
  // generic crash-reporter failure below.
  if (strcmp(symbol, "crs_start_handler") == 0) return 0;

  // --- Steamworks: auth-only policy; never fake a live client. ---
  if (strcmp(symbol, "SteamAPI_InitFlat") == 0)
    return 1;  // k_ESteamAPIInitResult_FailedGeneric
  if (strcmp(symbol, "SteamAPI_Init") == 0 ||
      strcmp(symbol, "SteamAPI_InitEx") == 0 ||
      strcmp(symbol, "SteamAPI_InitSafe") == 0 ||
      has_prefix(symbol, "SteamAPI_IsSteamRunning"))
    return 0;  // false: no Steam client here
  if (has_prefix(symbol, "SteamAPI_RestartAppIfNecessary"))
    return 0;  // exception, see file header: Init fails next, honestly
  if (has_prefix(symbol, "SteamAPI_") || has_prefix(symbol, "SteamInternal_") ||
      has_prefix(symbol, "SteamAppList") || has_prefix(symbol, "SteamApps") ||
      has_prefix(symbol, "SteamFriends") || has_prefix(symbol, "SteamUtils") ||
      has_prefix(symbol, "SteamUser") || has_prefix(symbol, "SteamRemoteStorage") ||
      has_prefix(symbol, "SteamScreenshots") || has_prefix(symbol, "SteamMatchmaking") ||
      has_prefix(symbol, "SteamNetworking") || has_prefix(symbol, "SteamHTTP") ||
      has_prefix(symbol, "SteamController") || has_prefix(symbol, "SteamUGC") ||
      has_prefix(symbol, "SteamInput") || has_prefix(symbol, "SteamGameServer") ||
      has_prefix(symbol, "SteamInventory") || has_prefix(symbol, "SteamParties"))
    return 0;  // NULL interface / invalid handle / false

  // --- Audio/video middleware: documented failure codes. ---
  if (has_prefix(symbol, "FMOD_")) return 64;   // FMOD_ERR_UNSUPPORTED
  if (has_prefix(symbol, "Ak") || has_prefix(symbol, "AK::"))
    return 2;                                   // AK_Fail (AK_Success=1)
  if (has_prefix(symbol, "BinkOpen")) return 0; // NULL handle: no decoder
  if (has_prefix(symbol, "Bink")) return 0;     // unreachable, see header

  // --- Online / GPU-vendor middleware. ---
  if (has_prefix(symbol, "EOS_Platform_Create") ||
      has_prefix(symbol, "EOS_Platform_Get"))
    return 0;                                   // NULL platform/interface
  if (has_prefix(symbol, "EOS_")) return 17;    // EOS_NotConfigured
  if (has_prefix(symbol, "Discord")) return 1;  // DiscordResult_ServiceUnavailable
  if (strstr(symbol, "QueryInterface") && has_prefix(symbol, "NvAPI"))
    return 0;                                   // NULL function pointer
  if (has_prefix(symbol, "NvAPI_Initialize"))
    return fail32(-160);                        // NVAPI_NVIDIA_NOT_FOUND
  if (has_prefix(symbol, "NvAPI_"))
    return fail32(-178);                        // NVAPI_API_NOT_INITIALIZED
  // AGSReturnCode: AGS_SUCCESS is 0, so every AGS entry point (including
  // agsGetVersion) fails with AGS_FAILURE (1), never a fake success.
  if (has_prefix(symbol, "ags")) return 1;
  if (has_prefix(symbol, "GFSDK_")) return 1;   // nonzero GFSDK failure
  if (has_prefix(symbol, "Crashpad_") || has_prefix(symbol, "Breakpad_") ||
      has_prefix(symbol, "sentry_"))
    return 1;                                   // reporter not running

  // --- Win32 handle creators: NULL, or INVALID_HANDLE_VALUE where that
  // is the documented failure (CreateFile/FindFirstFile/GetStdHandle). ---
  if (has_prefix(symbol, "CreateFile") || has_prefix(symbol, "FindFirst") ||
      has_prefix(symbol, "GetStdHandle"))
    return fail32(-1);                          // INVALID_HANDLE_VALUE
  // HRESULT-returning creators reached through a Create* name.
  if (strstr(symbol, "DXGI") || strstr(symbol, "D3D"))
    return fail32(kENotImpl);
  if (has_prefix(symbol, "CoTaskMem")) return 0;  // NULL allocation
  if (has_prefix(symbol, "Create") || has_prefix(symbol, "Open") ||
      has_prefix(symbol, "LoadLibrary") || has_prefix(symbol, "GetModuleHandle") ||
      has_prefix(symbol, "GetProcAddress") || has_prefix(symbol, "BeginPaint") ||
      has_prefix(symbol, "VirtualAlloc") || has_prefix(symbol, "HeapAlloc") ||
      has_prefix(symbol, "GlobalAlloc") || has_prefix(symbol, "LocalAlloc"))
    return 0;                                   // NULL handle/pointer

  // --- Status-code families. ---
  if (has_prefix(symbol, "Reg")) return 50;     // ERROR_NOT_SUPPORTED
  if (has_prefix(symbol, "WSAStartup")) return 10093;  // WSANOTINITIALISED
  if (has_prefix(symbol, "WSA") || has_prefix(symbol, "Wsa"))
    return fail32(-1);                          // SOCKET_ERROR
  if (has_prefix(symbol, "Co") || has_prefix(symbol, "D3D") ||
      has_prefix(symbol, "DXGI") || has_prefix(symbol, "XAudio") ||
      has_prefix(symbol, "MF") || has_prefix(symbol, "Direct"))
    return fail32(kENotImpl);                   // HRESULT failure, visible

  // Everything else (BOOL setters/queries, counts, versions, metrics,
  // VirtualQuery, unknown symbols): FALSE / NULL / 0. A caller that
  // checks gets the truth; no success value is ever invented.
  return 0;
}

uint64_t trt_dynamic_deduce_return_val(const char* module, const char* symbol) {
  return trt_dynamic_honest_fail_return(module, symbol);
}

int trt_dynamic_deduce_arg_count(const char* module, const char* symbol) {
  (void)module;
  if (!symbol) return 0;
  if (symbol[0] == '#') return 4;

  if (strncmp(symbol, "Close", 5) == 0 ||
      strncmp(symbol, "Free", 4) == 0 ||
      strncmp(symbol, "GetModuleHandle", 15) == 0 ||
      strncmp(symbol, "LoadLibraryA", 12) == 0 ||
      strncmp(symbol, "LoadLibraryW", 12) == 0 ||
      strncmp(symbol, "SetEvent", 8) == 0 ||
      strncmp(symbol, "ResetEvent", 10) == 0) {
    return 1;
  }

  if (strncmp(symbol, "GetProcAddress", 14) == 0 ||
      strncmp(symbol, "WaitForSingleObject", 19) == 0 ||
      strncmp(symbol, "SetWindowText", 13) == 0 ||
      strncmp(symbol, "ShowWindow", 10) == 0 ||
      strncmp(symbol, "FindClose", 9) == 0) {
    return 2;
  }

  if (strncmp(symbol, "LoadLibraryEx", 13) == 0) {
    return 3;
  }

  if (strncmp(symbol, "PostMessage", 11) == 0 ||
      strncmp(symbol, "SendMessage", 11) == 0) {
    return 4;
  }

  if (strncmp(symbol, "PeekMessage", 11) == 0 ||
      strncmp(symbol, "ReadFile", 8) == 0 ||
      strncmp(symbol, "WriteFile", 9) == 0) {
    return 5;
  }

  if (strncmp(symbol, "CreateFile", 10) == 0) {
    return 7;
  }

  if (strncmp(symbol, "CreateWindowEx", 14) == 0) {
    return 12;
  }
  if (strncmp(symbol, "CreateWindow", 12) == 0) {
    return 11;
  }

  return 4;
}

int trt_dynamic_is_synthesized(const char* module, const char* symbol) {
  if (!module || !symbol) return 0;
  std::string key = std::string(module) + "!" + symbol;
  std::lock_guard<std::mutex> lk(g_synth_mu);
  return g_synthesized_symbols.count(key) ? 1 : 0;
}

void trt_dynamic_reset(void) {
  std::lock_guard<std::mutex> lk(g_synth_mu);
  g_synthesized_symbols.clear();
}

static bool ci_equal(const char* a, const char* b) {
  while (*a && *b) {
    char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
    char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == *b;
}

int trt_dynamic_is_engine_entrypoint(const char* module, const char* symbol) {
  if (!module || !symbol) return 0;
  if (strcmp(symbol, "UnityMain") != 0 && strcmp(symbol, "UnityMain2") != 0) return 0;
  const char* base = module;
  for (const char* p = module; *p; ++p) {
    if (*p == '/' || *p == '\\') base = p + 1;
  }
  return (ci_equal(base, "unityplayer.dll") || ci_equal(base, "unityplayer")) ? 1 : 0;
}

void* trt_dynamic_synthesize_api(const char* module, const char* symbol, uint16_t ordinal) {
  // Single choke point for every caller (PE64 imports, PE64/PE32 delay
  // imports, module-table stub routes, x86 traps): never hand back a
  // thunked UnityMain. The loader then fails the import by name.
  if (trt_dynamic_is_engine_entrypoint(module, symbol)) {
    char log_buf[256];
    snprintf(log_buf, sizeof(log_buf),
             "trt: FAIL IMPORT (unresolvable symbol): %s!%s",
             module, symbol);
    trt_core_log(log_buf);
    return nullptr;
  }
  const char* mod_name = module ? module : "unknown.dll";
  char ord_buf[32];
  const char* sym_name = symbol;
  if (!sym_name) {
    snprintf(ord_buf, sizeof(ord_buf), "#%u", (unsigned)ordinal);
    sym_name = ord_buf;
  }

  std::string full_key = std::string(mod_name) + "!" + sym_name;
  uint64_t ret_val = trt_dynamic_honest_fail_return(mod_name, sym_name);

  bool first_time = false;
  {
    std::lock_guard<std::mutex> lk(g_synth_mu);
    if (g_synthesized_symbols.find(full_key) == g_synthesized_symbols.end()) {
      g_synthesized_symbols.insert(full_key);
      first_time = true;
    }
  }

  if (first_time) {
    // Telemetry parses this line into missing_imports + last_events
    // (imp:/honestfail: mod!sym); keep the format stable.
    char log_buf[448];
    snprintf(log_buf, sizeof(log_buf),
             "trt: [HONEST-FAIL] unresolved import %s!%s -> honest-fail thunk (ret=0x%llx)%s",
             mod_name, sym_name, (unsigned long long)ret_val,
             trt_dynamic_is_not_supported_module(mod_name)
                 ? " NOT SUPPORTED (anti-cheat/DRM module)"
                 : "");
    trt_core_log(log_buf);
  }

  return trt_thunk_make_ext(trt_core_backend(), "HONESTFAIL", mod_name, sym_name, ret_val);
}

} // extern "C"
