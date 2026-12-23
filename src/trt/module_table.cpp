// tiramisu/src/trt/module_table.cpp
// Builtin module registry + routing policy.
//
// Routing classes (from xboxnative's console evidence, re-derived):
//   SYSTEM  — console ships the real DLL (d3d11, dxgi, ws2_32, bcrypt,
//             kernelbase, ole32...): host binds via LoadLibrary+GetProcAddress.
//   BUILTIN — Tiramisu implements it to Wine's observable semantics
//             (kernel32 core, user32 window/message layer on CoreWindow).
//   STUB    — exported, logs when called, returns 0: fail-visible, never
//             fail-silent. Every STUB hit in a log is roadmap work.
#include "trt.h"
#include "apiset.h"
#include "thunk.h"
#include "images.h"
#include "pe_exports.h"
#include "dynamic_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void* g_ucrt_open_osfhandle_fn = nullptr;
extern "C" void trt_set_ucrt_open_osfhandle(void* fn) {
  g_ucrt_open_osfhandle_fn = fn;
}

namespace {

char lower_ascii(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

bool name_eq(const char* a, const char* b) {
  if (!a || !b) return a == b;
  size_t i = 0;
  for (; a[i] && b[i]; ++i)
    if (lower_ascii(a[i]) != lower_ascii(b[i])) return false;
  return a[i] == b[i];  // both ended (b may be the shorter registered name)
}

bool starts_with_ci(const char* s, const char* pfx) {
  if (!s || !pfx) return false;
  for (size_t i = 0; pfx[i]; ++i) {
    if (!s[i] || lower_ascii(s[i]) != lower_ascii(pfx[i])) return false;
  }
  return true;
}

struct builtin_mod {
  char name[128];  // API Set contracts can exceed a legacy DLL basename.
  trt_route route;
  // the function table is OWNED by the module: several bridges add to the
  // same module (kernel32 gets memory, thread, system and core functions),
  // so registering must MERGE, not replace. Capacity 256: kernel32's merged
  // surface passed 156 (core 98 + mem 7 + sys 25 + thread 26) and the old
  // cap of 128 SILENTLY dropped the tail — games importing the dropped
  // tail (GetSystemTimeAsFileTime, EncodePointer, GetCommandLineW...) died
  // at bind with no named cause. OrTMM audit found it.
  trt_named_fn fns[2048];
  int fn_count;
};
// The table must hold every module a game might import: the defaults
// (70+) plus the builtin bridges. Overflow is a bug, not a shrug - it is
// logged, because a dropped registration means an unresolved import.
builtin_mod g_modules[384];
int g_module_count = 0;

// host-installed binding for SYSTEM-route modules (UWP: LoadLibraryW +
// GetProcAddress of the console's real DLLs). NULL => SYSTEM routes fail.
trt_system_load g_system_load = nullptr;
trt_system_module_load g_system_module_load = nullptr;

// alias routing: desktop DLL name -> the name that exists on the console.
// This is the #1 hidden boot-killer: a game importing vcruntime140.dll fails
// at LOAD time unless we route it to the console's vcruntime140_app.dll.
struct dll_alias { const char* guest_name; const char* system_name; };
const dll_alias k_dll_aliases[] = {
    {"vcruntime140.dll", "vcruntime140_app.dll"},
    {"vcruntime140_1.dll", "vcruntime140_1_app.dll"},
    {"msvcp140.dll", "msvcp140_app.dll"},
    {"msvcp140_1.dll", "msvcp140_1_app.dll"},
    {"msvcp140_2.dll", "msvcp140_2_app.dll"},
    {"msvcp140_atomic_wait.dll", "msvcp140_atomic_wait_app.dll"},
    {"msvcp140_codecvt_ids.dll", "msvcp140_codecvt_ids_app.dll"},
    {"concrt140.dll", "concrt140_app.dll"},
    {"vcomp140.dll", "vcomp140_app.dll"},
    // XInput on console = XINPUTUAP.dll (the SDK's xinput.lib imports it)
    {"xinput1_4.dll", "xinputuap.dll"},
    {"xinput1_3.dll", "xinputuap.dll"},
    {"xinput9_1_0.dll", "xinputuap.dll"},
    {"xinput1_2.dll", "xinputuap.dll"},
    {"xinput1_1.dll", "xinputuap.dll"},
    {"xapauthenticode.dll", "xapauthenticode.dll"},
    // shader compiler: real UWP component, same name
    {"d3dcompiler_47.dll", "d3dcompiler_47.dll"},
    {"d3dcompiler_46.dll", "d3dcompiler_47.dll"},
    {"d3dcompiler_45.dll", "d3dcompiler_47.dll"},
    {"d3dcompiler_44.dll", "d3dcompiler_47.dll"},
    {"d3dcompiler_43.dll", "d3dcompiler_47.dll"},
    {"d3dcompiler_42.dll", "d3dcompiler_47.dll"},
    {"d3dcompiler_41.dll", "d3dcompiler_47.dll"},
    {"d3dcompiler_40.dll", "d3dcompiler_47.dll"},
    // Debug CRT & Windows 10/11 MSIX umbrella DLL aliases
    {"vcruntime140d.dll", "vcruntime140_app.dll"},
    {"vcruntime140_1d.dll", "vcruntime140_1_app.dll"},
    {"msvcp140d.dll", "msvcp140_app.dll"},
    {"msvcp140_1d.dll", "msvcp140_1_app.dll"},
    {"msvcp140_2d.dll", "msvcp140_2_app.dll"},
    {"concrt140d.dll", "concrt140_app.dll"},
    {"vcomp140d.dll", "vcomp140_app.dll"},
    {"ucrtbased.dll", "ucrtbase.dll"},
    {"mincore.dll", "kernelbase.dll"},
    {"onecore.dll", "kernelbase.dll"},
    {"onecoreuap.dll", "kernelbase.dll"},
    {"windowsapp.dll", "kernelbase.dll"},
    // d3d9: bridged by bridge_d3d9 (BUILTIN overrides this default)
    {"d3d9.dll", nullptr},
    // steam api: named failure until M6 (no DRM bypass, ever)
    {"steam_api64.dll", nullptr},
    {"steam_api.dll", nullptr},
    {"steamclient64.dll", nullptr},
};

const char* dll_alias_lookup(const char* name);  // defined below (case-insens)

const char* canonical_core_module(const char* name) {
  if (name_eq(name, "kernel32legacy") || name_eq(name, "kernel32legacy.dll"))
    return "kernel32.dll";
  if (name_eq(name, "advapi32legacy") || name_eq(name, "advapi32legacy.dll"))
    return "advapi32.dll";
  if (name_eq(name, "ole32legacy") || name_eq(name, "ole32legacy.dll"))
    return "ole32.dll";
  if (name_eq(name, "user32legacy") || name_eq(name, "user32legacy.dll"))
    return "user32.dll";
  if (name_eq(name, "ws2_32legacy") || name_eq(name, "ws2_32legacy.dll"))
    return "ws2_32.dll";
  if (name_eq(name, "gdi32full") || name_eq(name, "gdi32full.dll"))
    return "gdi32.dll";
  if (name_eq(name, "icuin") || name_eq(name, "icuin.dll"))
    return "icu.dll";
  if (name_eq(name, "msvcr140") || name_eq(name, "msvcr140.dll"))
    return "ucrtbase.dll";
  return name;
}

int find_module(const char* name) {
  if (!name) return -1;
  name = canonical_core_module(name);
  for (int i = 0; i < g_module_count; ++i)
    if (name_eq(name, g_modules[i].name)) return i;
  // PE export forwarders omit ".dll" (e.g. "KERNELBASE.CreateFileW" -> "KERNELBASE").
  if (!strchr(name, '.') && !strchr(name, '\\') && !strchr(name, '/')) {
    char with_ext[64];
    if (snprintf(with_ext, sizeof(with_ext), "%s.dll", name) < (int)sizeof(with_ext)) {
      for (int i = 0; i < g_module_count; ++i)
        if (name_eq(with_ext, g_modules[i].name)) return i;
    }
  }
  return -1;
}

// ---- generated per-title shims --------------------------------------------
// titlebuild.py writes <game>/.tiramisu/shims.txt listing the DLLs whose
// imports could not be resolved for this title. Pre-registering them as STUB
// at first query means every unknown import binds to a fail-visible thunk
// BEFORE the loader walks the IAT, so a new game reaches its own code instead
// of dying at load. Never downgrades a real BUILTIN/SYSTEM route.
static char g_shims_dir[600] = "";
static void load_shims_if_needed() {
  const char* dir = trt_runtime_search_dir();
  if (!dir || !dir[0] || strcmp(dir, g_shims_dir) == 0) return;
  snprintf(g_shims_dir, sizeof(g_shims_dir), "%s", dir);
  const char sep = strchr(dir, '\\') ? '\\' : '/';
  char path[700];
  snprintf(path, sizeof(path), "%s%c.tiramisu%cshims.txt", dir, sep, sep);
  FILE* f = fopen(path, "r");
  if (!f) return;
  char line[192];
  while (fgets(line, sizeof(line), f)) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    char* name = line;
    while (*name == ' ' || *name == '\t') ++name;
    if (!*name || *name == '#') continue;
    // shims.txt is written as "module:bridge". The module table is keyed by
    // module name, so use the part before the colon; a bare module name is
    // accepted too. Without this, "d3d9.dll:bridge_d3d9" was registered as a
    // DLL literally named that, and the real module stayed unprotected.
    char* end = name;
    while (*end && *end != ':' && *end != ' ' && *end != '\t') ++end;
    *end = 0;
    if (!*name) continue;
    if (find_module(name) >= 0) continue;  // never override a real bridge
    trt_module_register(name, TRT_ROUTE_STUB, nullptr, 0);
    char msg[256];
    snprintf(msg, sizeof(msg),
             "trt: title shim registered %s (generated STUB, fail-visible)",
             name);
    trt_core_log(msg);
  }
  fclose(f);
}

// alias routing: desktop DLL name -> console system DLL name (case-insensitive)
const char* dll_alias_lookup(const char* name) {
  for (const dll_alias& a : k_dll_aliases) {
    size_t i = 0;
    for (; a.guest_name[i] && name[i]; ++i)
      if (lower_ascii(a.guest_name[i]) != lower_ascii(name[i])) break;
    if (a.guest_name[i] == 0 && name[i] == 0) return a.system_name;
  }
  return nullptr;
}

// Native DLL override: a game-shipped DLL (dxvk's d3d9.dll, cnc-ddraw,
// dgVoodoo, the VC runtime, ...) shadows Tiramisu's builtin bridge for that
// module — the same WINEDLLOVERRIDES=native idea Proton uses. This is how
// existing third-party implementations get wired in: drop the DLL next to
// the game's .exe and it is loaded instead of our bridge.
//
// Only API modules are overridable; core system modules (kernel32, ntdll,
// user32, ...) are NEVER shadowed because a fake would break the loader's
// own assumptions.
// Opt-in native C runtime: a title that ships a real ucrtbase.dll /
// vcruntime140*.dll (e.g. the Wine/Microsoft UCRT beside embedded CPython) gets
// it loaded instead of the synthesized fail-visible CRT thunks, but only when
// <game>/.tiramisu/native-crt exists or TRT_NATIVE_CRT=1. Default behaviour for
// every other title is unchanged.
static bool native_crt_enabled() {
  const char* e = getenv("TRT_NATIVE_CRT");
  if (e && e[0] == '1') return true;
  const char* dir = trt_runtime_search_dir();
  if (!dir || !dir[0]) return false;
  char path[700];
  snprintf(path, sizeof(path), "%s/.tiramisu/native-crt", dir);
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  fclose(f);
  return true;
}

static bool is_crt_module(const char* name) {
  return name_eq(name, "ucrtbase.dll") || name_eq(name, "vcruntime140.dll") ||
         name_eq(name, "vcruntime140_1.dll") ||
         starts_with_ci(name, "api-ms-win-crt-");
}

bool is_overridable_module(const char* name) {
  name = canonical_core_module(name);
  if (is_crt_module(name)) return native_crt_enabled();
  if (trt_apiset_is_contract(name)) return false;
  static const char* kNoOverride[] = {
      "kernel32.dll", "ntdll.dll", "user32.dll", "gdi32.dll",
      "advapi32.dll", "ole32.dll", "oleaut32.dll", "comctl32.dll",
      "shell32.dll", "shlwapi.dll", "ws2_32.dll", "crypt32.dll",
      "bcrypt.dll", "sechost.dll", "rpcrt4.dll", "kernelbase.dll",
      "ucrtbase.dll", "vcruntime140.dll", "vcruntime140_1.dll",
      "msvcp140.dll", "msvcp140_1.dll", "msvcp140_2.dll",
      "combase.dll", "dwrite.dll", "d2d1.dll", "d3d10.dll", "d3d12.dll",
      "dxgi.dll", "steam_api.dll", "steam_api64.dll", "steamclient64.dll",
      "amd_ags_x64.dll", "amd_ags_x86.dll",
  };
  for (const char* no : kNoOverride)
    if (name_eq(name, no)) return false;
  return true;
}

// Remember modules already reported as not-found / load-failed, so a
// missing DLL is logged once per process instead of once per imported
// symbol (try_native_override runs per symbol resolve).
static bool tno_note_reported(const char* module) {
  static char seen[32][128];
  static int seen_n = 0;
  for (int i = 0; i < seen_n; ++i)
    if (strcmp(seen[i], module) == 0) return false;
  if (seen_n < 32) {
    snprintf(seen[seen_n], sizeof(seen[seen_n]), "%s", module);
    ++seen_n;
  }
  return true;
}

// Try to load <search_dir>/<module> and resolve `symbol` from it. Returns
// nullptr when no native DLL exists or the symbol isn't exported.
void* try_native_override(const char* module, const char* symbol,
                          u16 ordinal) {
  if (!module || !is_overridable_module(module)) return nullptr;
  // CRT API-set contracts resolve to the shipped ucrtbase.dll.
  if (strncmp(module, "api-ms-win-crt-", 15) == 0) module = "ucrtbase.dll";
  char host[1024];
  bool resolved = false;
  if (trt_vfs_mod_overlay_count() > 0) {
    // When mod overlays are armed, check VFS Z:\<module> and D:\<module> first
    // so a mod DLL overriding a shipped game DLL takes precedence.
    const char drives[2] = {'Z', 'D'};
    for (int di = 0; di < 2; ++di) {
      u16 wguest[300] = {};
      wguest[0] = (u16)(unsigned char)drives[di];
      wguest[1] = ':';
      wguest[2] = '\\';
      size_t wi = 3;
      for (size_t mi = 0; module[mi] && wi + 5 < 300; ++mi) {
        wguest[wi++] = (u16)(unsigned char)module[mi];
      }
      wguest[wi] = 0;
      char vcand[1024] = {};
      if (trt_vfs_resolve_utf16(wguest, vcand, sizeof(vcand)) == 0 && vcand[0]) {
        int is_dir = 0;
        if (trt_vfs_stat(vcand, &is_dir, nullptr) == 0 && !is_dir) {
          snprintf(host, sizeof(host), "%s", vcand);
          resolved = true;
          break;
        }
      }
    }
  }
  if (!resolved && trt_runtime_find_dll(module, host, sizeof(host)) != 0) {
    bool found_via_vfs = false;
    // Also check VFS Z:\<module> and D:\<module> (covers stacked mod overlays)
    const char drives[2] = {'Z', 'D'};
    for (int di = 0; di < 2; ++di) {
      const char drv_c = drives[di];
      u16 wguest[300] = {};
      wguest[0] = (u16)(unsigned char)drv_c;
      wguest[1] = ':';
      wguest[2] = '\\';
      size_t wi = 3;
      for (size_t mi = 0; module[mi] && wi + 5 < 300; ++mi) {
        wguest[wi++] = (u16)(unsigned char)module[mi];
      }
      wguest[wi] = 0;
      char vcand[1024] = {};
      if (trt_vfs_resolve_utf16(wguest, vcand, sizeof(vcand)) == 0 && vcand[0]) {
        int is_dir = 0;
        if (trt_vfs_stat(vcand, &is_dir, nullptr) == 0 && !is_dir) {
          snprintf(host, sizeof(host), "%s", vcand);
          found_via_vfs = true;
          break;
        }
      }
    }
    if (!found_via_vfs) {
      const char* dir = trt_runtime_search_dir();
      if (!dir || !dir[0]) return nullptr;
      size_t dl = strlen(dir);
      while (dl > 0 && (dir[dl - 1] == '/' || dir[dl - 1] == '\\')) --dl;
      if (dl == 0) return nullptr;
      snprintf(host, sizeof(host), "%.*s/%s", (int)dl, dir, module);
      FILE* f = fopen(host, "rb");
      if (!f) {
        // Windows appends ".dll" only when the name has no extension;
        // appending unconditionally produced "mscorlib.dll.dll" probes
        // in telemetry failed_loads (The Forest).
        const char* mb = strrchr(module, '/');
        const char* mb2 = strrchr(module, '\\');
        if (mb2 && (!mb || mb2 > mb)) mb = mb2;
        mb = mb ? mb + 1 : module;
        if (!strchr(mb, '.')) {
          char with_ext[1030];
          if (snprintf(with_ext, sizeof(with_ext), "%s.dll", host) < (int)sizeof(with_ext)) {
            f = fopen(with_ext, "rb");
            if (f) {
              memcpy(host, with_ext, strlen(with_ext) + 1);
            }
          }
        }
      }
      if (!f) {
        // No native DLL on disk anywhere searched: log the module and
        // the exact path tried, instead of a silent nullptr.
        if (tno_note_reported(module)) {
          char line[1408];
          snprintf(line, sizeof(line),
                   "trt: try_native_override: \"%s\" not found on disk (tried \"%s\")",
                   module, host);
          trt_core_log(line);
        }
        return nullptr;
      }
      fclose(f);
    }
  }

  // already loaded? reuse the registry handle
  trt_image* img = trt_images_find(module);
  if (!img) {
    img = trt_load_pe(host, module, 1 /*run DllMain*/);
    if (!img) {
      if (tno_note_reported(module)) {
        char line[1408];
        snprintf(line, sizeof(line),
                 "trt: try_native_override: \"%s\" found at \"%s\" but load failed",
                 module, host);
        trt_core_log(line);
      }
      return nullptr;
    }
  }
  if (!img) return nullptr;
  return trt_pe_find_export(trt_runtime_backend(), trt_runtime_resolver(),
                            img, symbol, ordinal);
}

void* resolve_module_export(const char* module, const char* symbol,
                            u16 ordinal, bool allow_placeholder) {
  if (!module || (!symbol && !ordinal)) return nullptr;
  load_shims_if_needed();
  // Xbox UWP forwards some Win32 APIs via kernel32legacy.dll; route it onto
  // our handle-guarded kernel32 table so synthetic handles never leak to OS.
  module = canonical_core_module(module);
  // Intercept ucrtbase handle-adoption before OS ucrtbase passes synthetic
  // handles into kernelbase!GetFileType (STATUS_INVALID_HANDLE 0xc0000008).
  if (!ordinal && symbol && g_ucrt_open_osfhandle_fn &&
      (name_eq(module, "ucrtbase.dll") || name_eq(module, "ucrtbase") ||
       starts_with_ci(module, "api-ms-win-crt-")) &&
      strcmp(symbol, "_open_osfhandle") == 0) {
    return g_ucrt_open_osfhandle_fn;
  }

  // ---- native DLL override -------------------------------------------
  // A game-shipped DLL shadows our builtin bridge for overridable API
  // modules (dxvk's d3d9.dll, cnc-ddraw, dgVoodoo, ...). Proton's
  // WINEDLLOVERRIDES=native equivalent.
  if (void* fn = try_native_override(module, symbol, ordinal)) return fn;
  // Keep a guest-supplied VC10 runtime's state and allocator together.
  // An absent export on an already loaded provider must not bind to a
  // second provider with independently owned heap and initializer state.
  const bool vc10 = name_eq(module, "msvcr100.dll") || name_eq(module, "msvcr100");
  if (vc10 && trt_images_find("msvcr100.dll")) return nullptr;

  // Ordinal-only import (hint/name parse produced no symbol, e.g. OrTMM's
  // COMCTL32 bare hint/ord 380): synthesize the "#<ordinal>" name the
  // builtin tables register so a BUILTIN route can bind it.
  char ord_name[16];
  if (!symbol && ordinal) {
    snprintf(ord_name, sizeof(ord_name), "#%u", (unsigned)ordinal);
    symbol = ord_name;
  }

  // ---- API-set contracts --------------------------------------------
  // "api-ms-win-core-synch-l1-2-0.dll" is not a file on the console; it
  // is a contract name. Redirect it to the DLL that implements it, then
  // resolve normally. The contract name is also tried literally against
  // the console, because some OS images DO carry the schema.
  const char* target = module;
  const char* contract_target = trt_apiset_target(module);
  if (contract_target) {
    target = contract_target;
    char line[224];
    snprintf(line, sizeof(line), "trt: apiset %s -> %s", module, target);
    trt_core_log(line);
  }

  const int mi = find_module(target);
  if (mi < 0 || (!allow_placeholder && g_modules[mi].route == TRT_ROUTE_STUB)) {
    // A dynamic export probe can still find a native system implementation
    // even when the static binder registered a generated fallback.
    // unknown module: not a hard fail — try the console's real DLL by the
    // same name (dwrite, d2d1, xmcore, secs... exist as system components),
    // then known aliases. Failure stays NAMED in the log (not silent).
    if (g_system_load) {
      if (void* fn = g_system_load(target, symbol)) return fn;
      if (target != module)
        if (void* fn2 = g_system_load(module, symbol)) return fn2;
      if (const char* alias = dll_alias_lookup(target))
        if (void* fn3 = g_system_load(alias, symbol)) return fn3;
      if (const char* alias2 = dll_alias_lookup(module))
        if (void* fn4 = g_system_load(alias2, symbol)) return fn4;
    }
    return nullptr;  // loader names module!symbol in its error
  }
  const builtin_mod& m = g_modules[mi];
  switch (m.route) {
    case TRT_ROUTE_STUB: {
      // fail-visible: the call site names itself when it is reached
      char sym[128];
      if (symbol) snprintf(sym, sizeof(sym), "%s", symbol);
      else snprintf(sym, sizeof(sym), "#%u", (unsigned)ordinal);
      return trt_dynamic_synthesize_api(target, sym, ordinal);
    }
    case TRT_ROUTE_BUILTIN:
      if (symbol) {
        for (int i = 0; i < m.fn_count; ++i)
          if (strcmp(m.fns[i].name, symbol) == 0) return (void*)m.fns[i].fn;
        // Some SDK headers declare their exports inside C++ without
        // extern "C", so the import comes in MSVC-mangled:
        //   __imp_?CreateDXGIFactory2@@YAJAEBU_GUID@@PEAPEAX@Z
        // Fall back to the base name between '?' and the first '@@'.
        if (symbol[0] == '?') {
          const char* at = strstr(symbol, "@@");
          if (at && (size_t)(at - symbol) < 128) {
            char base[128];
            const size_t len = (size_t)(at - symbol - 1);
            memcpy(base, symbol + 1, len);
            base[len] = 0;
            for (int i = 0; i < m.fn_count; ++i)
              if (strcmp(m.fns[i].name, base) == 0) return (void*)m.fns[i].fn;
          }
        }
        // A partial CRT must not combine its allocator with a host DLL.
        // Other builtin bridges may still fall through to the system route.
        if (g_system_load && !vc10) {
          if (void* fn = g_system_load(target, symbol)) {
            // Log the fall-through (first 32): a symbol reaching the real
            // console DLL means the bridge lacks it — the _fseeki64 class
            // of gap. Rate-limited so import-heavy loads don't flood.
            static unsigned s_fallback_logged = 0;
            if (s_fallback_logged < 128) {
              ++s_fallback_logged;
              char fb[256];
              snprintf(fb, sizeof(fb), "modtrace: fallback %s!%s -> system (no bridge impl)",
                       target ? target : "?", symbol ? symbol : "?");
              trt_core_log(fb);
            }
            return fn;
          }
          if (target != module)
            if (void* fn2 = g_system_load(module, symbol)) return fn2;
          if (const char* alias = dll_alias_lookup(target))
            if (void* fn3 = g_system_load(alias, symbol)) return fn3;
        }
      }
      return nullptr;                       // named failure in loader log
    case TRT_ROUTE_SYSTEM:
      if (g_system_load) {
        if (void* fn = g_system_load(target, symbol)) return fn;
        if (target != module)
          if (void* fn2 = g_system_load(module, symbol)) return fn2;
        if (const char* alias = dll_alias_lookup(target))
          if (void* fn3 = g_system_load(alias, symbol)) return fn3;
      }
      if (symbol) {
        for (int i = 0; i < m.fn_count; ++i)
          if (strcmp(m.fns[i].name, symbol) == 0) return (void*)m.fns[i].fn;
      }
      return nullptr;
    default:
      return nullptr;
  }
}

void* resolve_through_table(void*, const char* module, const char* symbol, u16 ordinal) {
  return resolve_module_export(module, symbol, ordinal, true);
}

} // namespace

// ---- implementation-class classification --------------------------------
// A module can be 100% bindable yet useless. These tables turn "registered"
// into "real / recorded / named-silent", so a per-title report can predict
// whether a game will actually work. Applied lazily on first query so it is
// independent of bridge registration order.
namespace {

struct impl_override {
  const char* module;
  const char* symbol; // nullptr = every symbol in the module
  trt_impl_class cls;
};

const impl_override k_impl_classes[] = {
    // D3D12 has a real command-list RECORDING surface; draws are not executed.
    {"d3d12.dll", nullptr, TRT_IMPL_RECORDED},
    // ...except root-signature serialization, which is REAL: the bridge parses
    // the guest's desc, validates it, emits a DXBC container that actually
    // carries the layout, and the two deserializers hand that layout back at
    // 1.0/1.1/1.2. These four were the top entries of the measured gap list.
    {"d3d12.dll", "D3D12SerializeRootSignature", TRT_IMPL_REAL},
    {"d3d12.dll", "D3D12SerializeVersionedRootSignature", TRT_IMPL_REAL},
    {"d3d12.dll", "D3D12CreateRootSignatureDeserializer", TRT_IMPL_REAL},
    {"d3d12.dll", "D3D12CreateVersionedRootSignatureDeserializer", TRT_IMPL_REAL},
    // Wwise, Bink, and Miles are fallback stubs, not real decoders. A
    // game-shipped native DLL is preferred by try_native_override(); these
    // entries describe the built-in bridge when that DLL is absent. Without
    // them the coverage report counted every stub symbol as REAL.
    {"AK::SoundEngine.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"AkSoundEngine.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"bink2w64.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"binkw64.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"bink2w32.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"bink2w64.dll", "BinkOpen", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkOpenWithOptions", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkOpenDirect", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkClose", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkDoFrame", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkNextFrame", TRT_IMPL_REAL},
    // Real frame pacing from the parsed header's fps (see bridge_bink.cpp).
    {"bink2w64.dll", "BinkWait", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkGoto", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkPause", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkShouldSkip", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkGetFrameNum", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetVolume", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetPan", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetMixBins", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetMixBinVolumes", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetSoundTrack", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetSpeakerVolumes", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetSoundOnOff", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetVideoOnOff", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetSoundSystem", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkOpenDirectSound", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkOpenXAudio2", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetMemory", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkSetIOSize", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkControlBackgroundIO", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkRegisterFrameBuffers", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkAllocateFrameBuffers", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkFreeFrameBuffers", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkStartAsyncThread", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkRequestStopAsyncThread", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkWaitStopAsyncThread", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkDoFrameAsyncMulti", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkDoFrameAsyncWait", TRT_IMPL_REAL},
    // BinkGetRealtime / BinkGetFrameBuffersInfo fill the SDK BINKREALTIME (56 B)
    // and BINKFRAMEBUFFERS (216 B, x64) structs from the parsed header.
    {"bink2w64.dll", "BinkGetRealtime", TRT_IMPL_REAL},
    {"bink2w64.dll", "BinkGetFrameBuffersInfo", TRT_IMPL_REAL},
    {"mss32.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"miles.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"mss64.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    // ...and the sample/stream surface inside that fallback is real: a handle
    // decodes WAV/MP3/Ogg (or raw PCM) and submits it to the mixer, keeps the
    // ring size, open buffer, user-data slots, per-channel levels and the EOB
    // callback, and reports them back. Only the calls with nothing underneath
    // them stay named-silent (no device latency probe, no 3D provider).
    {"mss32.dll", "_AIL_allocate_sample_handle@4", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_digital_latency@4", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_init_sample@8", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_load_sample_buffer@16", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_mem_alloc_lock_info@12", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_mem_free_lock@4", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_minimum_sample_buffer_size@12", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_register_EOB_callback@8", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_release_sample_handle@4", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_resume_sample@4", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_sample_buffer_available@4", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_sample_buffer_info@24", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_sample_user_data@8", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_set_sample_buffer_count@8", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_set_sample_channel_levels@20", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_set_sample_playback_rate@8", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_set_sample_user_data@12", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_set_sample_volume_pan@12", TRT_IMPL_REAL},
    {"mss32.dll", "_AIL_stop_sample@4", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_allocate_sample_handle", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_digital_latency", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_init_sample", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_load_sample_buffer", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_mem_alloc_lock_info", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_mem_free_lock", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_minimum_sample_buffer_size", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_register_EOB_callback", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_release_sample_handle", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_resume_sample", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_sample_buffer_available", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_sample_buffer_info", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_sample_user_data", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_set_sample_buffer_count", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_set_sample_channel_levels", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_set_sample_playback_rate", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_set_sample_user_data", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_set_sample_volume_pan", TRT_IMPL_REAL},
    {"mss64.dll", "AIL_stop_sample", TRT_IMPL_REAL},
    // Media Foundation hands out metadata + a clean EOS; no frames decode.
    {"mfplat.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"mfreadwrite.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    // ...but the four object-creation entry points are REAL: each returns a COM
    // object with a live IMFAttributes / IMFMediaBuffer / IMFSample vtable that
    // stores what the title sets and returns it unchanged (GUIDs, UINT32/64,
    // strings, blobs, buffer bytes and length, sample buffers and timestamps).
    // MFStartup is the real refcounted platform init those objects need.
    // MFSourceReader stays named-silent: it reports honest stream metadata and
    // a clean end-of-stream, but no frame is ever decoded.
    {"mfplat.dll", "MFStartup", TRT_IMPL_REAL},
    {"mfplat.dll", "MFCreateMediaType", TRT_IMPL_REAL},
    {"mfplat.dll", "MFCreateMemoryBuffer", TRT_IMPL_REAL},
    {"mfplat.dll", "MFCreateSample", TRT_IMPL_REAL},
    // The uncompressed-format stride is computed, not canned: the row rule and
    // the bottom-up sign convention are the ones mfplat documents/applies.
    {"mfplat.dll", "MFGetStrideForBitmapInfoHeader", TRT_IMPL_REAL},
    // ...as are the raw attribute store and the async result: each holds the
    // items/object it was given and answers them back (a MediaType is just
    // that store with a major type, so classifying one REAL and not the other
    // was the drift this file exists to prevent).
    {"mfplat.dll", "MFCreateAttributes", TRT_IMPL_REAL},
    {"mfplat.dll", "MFCreateAsyncResult", TRT_IMPL_REAL},
    // MFCreateFile opens the title's own file and hands back an IMFByteStream
    // over its bytes (Read/Seek/GetLength/IsEndOfStream/Close), and the source
    // resolver resolves a URL to that same stream. Neither needs a decoder.
    {"mfplat.dll", "MFCreateFile", TRT_IMPL_REAL},
    {"mfplat.dll", "MFCreateSourceResolver", TRT_IMPL_REAL},
    {"mfreadwrite.dll", "MFCreateSourceReaderFromURL", TRT_IMPL_REAL},
    {"mfreadwrite.dll", "MFCreateSourceReaderFromByteStream", TRT_IMPL_REAL},
    {"mfreadwrite.dll", "MFCreateSourceReaderFromMediaSource", TRT_IMPL_REAL},
    // .NET Framework and the Steam auth layer are honest surfaces only.
    // mscoree: CorExitProcess is REAL (clean guest quit); entry points stay
    // named-silent because there is no CLR on the console.
    {"mscoree.dll", "_CorExeMain", TRT_IMPL_NAMED_SILENT},
    {"mscoree.dll", "_CorDllMain", TRT_IMPL_NAMED_SILENT},
    {"mscoree.dll", "CorBindToRuntimeEx", TRT_IMPL_NAMED_SILENT},
    {"steam_api64.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"steam_api.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"steamclient64.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    // The lifecycle/callback entry points and the interface accessors that back
    // dedicated stateful vtables are REAL: SteamAPI_Init/Shutdown track the live state,
    // RunCallbacks dispatches to the registered CCallbackBase objects through
    // their own vtable slot 0, SteamApps/SteamUser/SteamFriends/SteamUtils/
    // SteamClient/SteamUserStats/SteamMatchmaking/SteamNetworking all operate
    // on live stateful subsystems (imported library, signed-in id, persona, stats &
    // achievements, lobby tables, P2P loopback sessions).
    {"steam_api64.dll", "SteamAPI_Init", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_Shutdown", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_RunCallbacks", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_RegisterCallback", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_UnregisterCallback", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_RegisterCallResult", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_UnregisterCallResult", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_RestartAppIfNecessary", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamApps", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamClient", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamFriends", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamMatchmaking", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamNetworking", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamUser", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamUserStats", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamUtils", TRT_IMPL_REAL},
    // The handles, the install path, the Breakpad app id/comment and the whole
    // dedicated-server role answer from live state (the client pipe/user, the
    // scanned Steam root, g_app_id, the kept comment, the game-server role's
    // own pipe/user/CSteamID/VAC flag), and g_pSteamClientGameServer is the
    // data export that role publishes.
    {"steam_api64.dll", "SteamAPI_GetHSteamPipe", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_GetHSteamUser", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_GetSteamInstallPath", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_InitSafe", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_IsSteamRunning", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_SetBreakpadAppID", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_SetMiniDumpComment", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_SetTryCatchCallbacks", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_UseBreakpadCrashHandler", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamAPI_WriteMiniDump", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_Init", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_InitSafe", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_Shutdown", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_RunCallbacks", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_GetSteamID", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_BSecure", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_GetHSteamPipe", TRT_IMPL_REAL},
    {"steam_api64.dll", "SteamGameServer_GetHSteamUser", TRT_IMPL_REAL},
    {"steam_api64.dll", "Steam_GetHSteamUserCurrent", TRT_IMPL_REAL},
    {"steam_api64.dll", "Steam_RegisterInterfaceFuncs", TRT_IMPL_REAL},
    {"steam_api64.dll", "Steam_RunCallbacks", TRT_IMPL_REAL},
    {"steam_api64.dll", "g_pSteamClientGameServer", TRT_IMPL_REAL},
    {"steamclient64.dll", "CreateInterface", TRT_IMPL_REAL},
    {"steamclient64.dll", "SteamClient", TRT_IMPL_REAL},
    // Shell icon extraction (ExtractIconExW/A, ExtractIconW/A) parses PE .rsrc
    // RT_GROUP_ICON directories into live user32 icon handles -> REAL.
    // waveOut is REAL: one output device backed by the host sink. waveIn is
    // REAL too now: one capture device that delivers real WAVEHDR completions
    // (silent unless the host installs a capture source), because
    // waveInGetNumDevs()==0 made titles disable voice capture outright.
    // midiOut is REAL: one virtual MIDI synthesizer device.
    // MIDI input still enumerates zero devices.
    {"winmm.dll", "midiInGetNumDevs", TRT_IMPL_NAMED_SILENT},
    // msacm32 is REAL: acm_codec.cpp decodes MS/IMA ADPCM, u-law and A-law and
    // performs PCM format conversion. Only tags it cannot decode fail visibly.
    // Whole honest-empty surfaces (source-confirmed: no video codecs, no
    // printers).
    {"msvfw32.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"winspool.drv", nullptr, TRT_IMPL_NAMED_SILENT},
    // DirectShow/DirectMusic/httpapi/websocket/rasapi32 honest
    // surfaces (bridge_honest_surfaces, R5/R6/R11): named failure
    // or truthful empty everywhere except the real error-text
    // formatters. sensapi is absent here on purpose: its probe
    // answers are REAL, which is the default class.
    {"quartz.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"quartz.dll", "AMGetErrorTextA", TRT_IMPL_REAL},
    {"quartz.dll", "AMGetErrorTextW", TRT_IMPL_REAL},
    {"devenum.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"strmiids.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"qcap.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"qedit.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"amstream.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"msdmo.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmusic.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmime.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmband.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmloader.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmstyle.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmscript.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmsynth.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"dmusic32.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"rasapi32.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"rasapi32.dll", "RasGetErrorStringA", TRT_IMPL_REAL},
    {"rasapi32.dll", "RasGetErrorStringW", TRT_IMPL_REAL},
    {"httpapi.dll", nullptr, TRT_IMPL_NAMED_SILENT},
    {"websocket.dll", nullptr, TRT_IMPL_NAMED_SILENT},
};

bool g_impl_applied = false;

// Explicit symbol-level entries (always module + symbol, never a default).
// Unlike the marks apply_impl_classes() writes into each function record, these
// are consulted directly, so they can say REAL about one symbol inside a module
// that is otherwise recording only.
trt_impl_class symbol_override_class(const char* module, const char* symbol, bool* found) {
  // mss32.dll and miles.dll register the identical AIL table, so one symbol
  // list describes both; classify the second spelling by the first.
  if (module && name_eq(module, "miles.dll")) module = "mss32.dll";
  // The four Bink DLL spellings register one identical table; classify them all
  // by the 64-bit name so a 32-bit title is not reported as a stub.
  if (module && (name_eq(module, "binkw64.dll") || name_eq(module, "bink2w32.dll") ||
                 name_eq(module, "binkw32.dll")))
    module = "bink2w64.dll";
  for (const impl_override& o : k_impl_classes) {
    if (o.symbol && name_eq(o.module, module) && strcmp(o.symbol, symbol) == 0) {
      if (found) *found = true;
      return o.cls;
    }
  }
  if (found) *found = false;
  return TRT_IMPL_REAL;
}

trt_impl_class module_default_class(const builtin_mod& m) {
  for (const impl_override& o : k_impl_classes) {
    if (!o.symbol && name_eq(o.module, m.name)) return o.cls;
  }
  return TRT_IMPL_REAL;
}

void apply_impl_classes() {
  if (g_impl_applied) return;
  g_impl_applied = true;
  for (const impl_override& o : k_impl_classes) {
    if (!o.symbol) continue; // module defaults are applied at query time
    const int mi = find_module(o.module);
    if (mi < 0) continue;
    builtin_mod& m = g_modules[mi];
    for (int i = 0; i < m.fn_count; ++i) {
      if (name_eq(m.fns[i].name, o.symbol)) m.fns[i].impl_class = o.cls;
    }
  }
}

} // namespace

extern "C" {

void trt_module_register(const char* name, trt_route route,
                          const trt_named_fn* fns, int fn_count) {
  // A new registration can replace or add symbols, so any already-applied
  // implementation classification is stale; re-apply on the next query.
  g_impl_applied = false;
  if (!name) return;
  if (strlen(name) >= sizeof(g_modules[0].name)) {
    trt_core_log("trt: module registry rejected an overlong module name");
    return;
  }
  // last registration wins: a bridge registering "kernel32.dll" after the
  // defaults must REPLACE the default entry, not shadow it (find_module
  // returns the first match).
  const int existing = find_module(name);
  builtin_mod* m = nullptr;
  if (existing >= 0) {
    m = &g_modules[existing];
    // merging into an existing BUILTIN module: keep what is there and add
    // the new functions; a function that already exists is REPLACED by the
    // newer registration (a test harness or a later bridge can override)
    // a BUILTIN registration UPGRADES a STUB module (steam_api64 was a stub
    // until the auth bridge replaced it); a STUB registration never
    // downgrades an existing BUILTIN
    if (route == TRT_ROUTE_STUB && m->route == TRT_ROUTE_BUILTIN) return;
    if ((m->route == TRT_ROUTE_BUILTIN || m->route == TRT_ROUTE_SYSTEM) &&
        m->route == route && fns) {
      for (int i = 0; i < fn_count; ++i) {
        bool replaced = false;
        for (int j = 0; j < m->fn_count; ++j) {
          if (strcmp(m->fns[j].name, fns[i].name) == 0) {
            m->fns[j] = fns[i];
            replaced = true;
            break;
          }
        }
        if (!replaced) {
          if (m->fn_count >= (int)(sizeof(m->fns) / sizeof(m->fns[0]))) {
            // fail-visible: a silently-dropped symbol is a boot death with
            // no named cause (the exact bug class the OrTMM audit caught)
            char line[192];
            snprintf(line, sizeof(line),
                     "trt: MODULE TABLE OVERFLOW - %s!%s NOT registered "
                     "(raise builtin_mod::fns capacity)",
                     name, fns[i].name);
            trt_core_log(line);
            continue;
          }
          m->fns[m->fn_count++] = fns[i];
        }
      }
      return;
    }
  } else {
    if (g_module_count >= (int)(sizeof(g_modules) / sizeof(g_modules[0]))) {
      char line[160];
      snprintf(line, sizeof(line),
               "trt: MODULE TABLE FULL - %s was NOT registered", name);
      trt_core_log(line);
      return;
    }
    m = &g_modules[g_module_count++];
  }
  memset(m, 0, sizeof(*m));
  strncpy(m->name, name, sizeof(m->name) - 1);
  m->route = route;
  const int cap = (int)(sizeof(m->fns) / sizeof(m->fns[0]));
  int copied = 0;
  for (; copied < fn_count && copied < cap; ++copied)
    m->fns[copied] = fns[copied];
  m->fn_count = copied;
  if (copied < fn_count) {
    char line[192];
    snprintf(line, sizeof(line),
             "trt: MODULE TABLE OVERFLOW - %s clipped %d/%d exports",
             name, copied, fn_count);
    trt_core_log(line);
  }
}

// ---- introspection (conformance suite) ------------------------------------
// The registry is the only complete list of what Tiramisu claims to implement.
// Enumerating it is what turns "we support a lot" into "here is every symbol we
// claim, and here is the one whose call would corrupt the stack".
int trt_module_export_count(void) {
  int n = 0;
  for (int i = 0; i < g_module_count; ++i) n += g_modules[i].fn_count;
  return n;
}

int trt_module_export_at(int index, char* module, int module_cap, char* symbol,
                         int symbol_cap, int* impl_class, int* route) {
  if (index < 0) return 0;
  int seen = 0;
  for (int i = 0; i < g_module_count; ++i) {
    const builtin_mod& m = g_modules[i];
    for (int j = 0; j < m.fn_count; ++j) {
      if (seen++ != index) continue;
      if (module && module_cap > 0) snprintf(module, (size_t)module_cap, "%s", m.name);
      if (symbol && symbol_cap > 0)
        snprintf(symbol, (size_t)symbol_cap, "%s", m.fns[j].name);
      if (impl_class) *impl_class = (int)m.fns[j].impl_class;
      if (route) *route = (int)m.route;
      return 1;
    }
  }
  return 0;
}

trt_route trt_module_route(const char* name) {
  load_shims_if_needed();
  return trt_module_catalog_route(name);
}

trt_route trt_module_catalog_route(const char* name) {
  int mi = find_module(name);
  if (mi < 0) {
    if (const char* tgt = trt_apiset_target(name)) mi = find_module(tgt);
  }
  return mi < 0 ? TRT_ROUTE_MISSING : g_modules[mi].route;
}

int trt_module_serviceable(const char* name) {
  if (!name) return 0;
  if (dll_alias_lookup(name)) return 1;
  trt_route r = trt_module_catalog_route(name);
  return (r == TRT_ROUTE_BUILTIN || r == TRT_ROUTE_SYSTEM) ? 1 : 0;
}

// ---- offline bind-simulation query (corpus dry-run) -----------------------
// Same lookup discipline as resolve_through_table: apiset redirect first,
// then the registered table. Returns nonzero iff a BUILTIN route can bind
// the NAMED symbol (or the route always binds: STUB thunk / SYSTEM host).
// Unknown module or unknown BUILTIN symbol -> 0: the caller decides via its
// SYSTEM whitelist / game-dir search, exactly like the live loader would.
int trt_module_query(const char* module, const char* symbol) {
  load_shims_if_needed();
  if (!module) return 0;
  const char* target = trt_apiset_target(module);
  if (!target) target = module;
  const int mi = find_module(target);
  if (mi < 0) return 0;
  const builtin_mod& m = g_modules[mi];
  if (m.route == TRT_ROUTE_STUB || m.route == TRT_ROUTE_SYSTEM) return 1;
  if (m.route != TRT_ROUTE_BUILTIN || !symbol) return 0;
  for (int i = 0; i < m.fn_count; ++i)
    if (strcmp(m.fns[i].name, symbol) == 0) return 1;
  // MSVC-mangled imports: match the base name between '?' and '@@'
  // (same fallback resolve_through_table applies)
  if (symbol[0] == '?') {
    const char* at = strstr(symbol, "@@");
    if (at && (size_t)(at - symbol) < 128) {
      const size_t len = (size_t)(at - symbol - 1);
      char base[128];
      memcpy(base, symbol + 1, len);
      base[len] = 0;
      for (int i = 0; i < m.fn_count; ++i)
        if (strcmp(m.fns[i].name, base) == 0) return 1;
    }
  }
  return 0;
}

int trt_module_query_ordinal(const char* module, u16 ordinal) {
  load_shims_if_needed();
  if (!module || !ordinal) return 0;
  const char* target = trt_apiset_target(module);
  if (!target) target = module;
  const int mi = find_module(target);
  if (mi < 0) return 0;
  const builtin_mod& m = g_modules[mi];
  if (m.route == TRT_ROUTE_STUB || m.route == TRT_ROUTE_SYSTEM) return 1;
  if (m.route != TRT_ROUTE_BUILTIN) return 0;
  // ordinal-only BUILTIN binds iff the table registered "#<ordinal>"
  char ord_name[16];
  snprintf(ord_name, sizeof(ord_name), "#%u", (unsigned)ordinal);
  for (int i = 0; i < m.fn_count; ++i)
    if (strcmp(m.fns[i].name, ord_name) == 0) return 1;
  return 0;
}

void* trt_module_system_fallback(const char* module, const char* symbol) {
  load_shims_if_needed();
  if (!module || !symbol) return nullptr;
  const char* target = trt_apiset_target(module);
  if (!target) target = module;
  auto lookup_in = [&](const char* mod_name) -> void* {
    const int mi = find_module(mod_name);
    if (mi < 0) return nullptr;
    const builtin_mod& m = g_modules[mi];
    if (m.route != TRT_ROUTE_SYSTEM) return nullptr;
    for (int i = 0; i < m.fn_count; ++i)
      if (strcmp(m.fns[i].name, symbol) == 0) return (void*)m.fns[i].fn;
    return nullptr;
  };
  if (void* fn = lookup_in(target)) return fn;
  if (const char* alias = dll_alias_lookup(target)) {
    if (void* fn2 = lookup_in(alias)) return fn2;
  }
  return nullptr;
}

void trt_set_system_loader(trt_system_load fn) { g_system_load = fn; }

void trt_set_system_module_loader(trt_system_module_load fn) { g_system_module_load = fn; }

bool trt_has_system_runtime(const char* module, bool allow_load) {
  if (!g_system_module_load || !starts_with_ci(module, "msvcp140")) return false;
  const char* alias = dll_alias_lookup(module);
  return alias && (g_system_module_load(module, allow_load) || g_system_module_load(alias, allow_load));
}

void* trt_resolve_system_export(const char* module, const char* symbol, u16 ordinal) {
  if (!g_system_load || !module) return nullptr;
  char ordinal_name[16];
  if (!symbol && ordinal) {
    snprintf(ordinal_name, sizeof(ordinal_name), "#%u", unsigned(ordinal));
    symbol = ordinal_name;
  }
  return symbol ? g_system_load(module, symbol) : nullptr;
}

void trt_resolver_default(trt_resolver* out) {
  out->user = nullptr;
  out->resolve = &resolve_through_table;
}

// exported so the guest-image resolver (images.cpp) can fall back to the
// module table for system modules
void* trt_resolve_module(void* user, const char* module, const char* symbol,
                         u16 ordinal) {
  return resolve_through_table(user, module, symbol, ordinal);
}

void* trt_resolve_export(const char* module, const char* symbol, u16 ordinal) {
  return resolve_module_export(module, symbol, ordinal, false);
}

const char* trt_module_find_by_fn(const void* fn) {
  if (!fn) return nullptr;
  if (fn == g_ucrt_open_osfhandle_fn) return "ucrtbase.dll";
  for (int pass = 0; pass < 2; ++pass) {
    for (int i = 0; i < g_module_count; ++i) {
      const builtin_mod& m = g_modules[i];
      if (pass == 0 && m.route != TRT_ROUTE_BUILTIN) continue;
      if (pass == 1 && m.route == TRT_ROUTE_BUILTIN) continue;
      for (int j = 0; j < m.fn_count; ++j) {
        if ((const void*)m.fns[j].fn == fn) return m.name;
      }
    }
  }
  return nullptr;
}

// stub entry point: one shared address; host-side logging wraps real call
// observation later (v0: presence in the IAT is itself logged per module)
void trt_stub_thunk(void) {}

int trt_module_mark_impl(const char* module, const char* symbol,
                         trt_impl_class cls) {
  if (!module || !symbol) return 0;
  const int mi = find_module(module);
  if (mi < 0) return 0;
  builtin_mod& m = g_modules[mi];
  for (int i = 0; i < m.fn_count; ++i) {
    if (strcmp(m.fns[i].name, symbol) == 0) {
      m.fns[i].impl_class = (unsigned char)cls;
      return 1;
    }
  }
  return 0;
}

int trt_symbol_class(const char* module, const char* symbol, int* cls_out) {
  if (!module || !symbol) return 0;
  apply_impl_classes();
  const char* target = trt_apiset_target(module);
  if (!target) target = module;
  const int mi = find_module(target);
  if (mi < 0) return 0;
  const builtin_mod& m = g_modules[mi];
  int cls = TRT_IMPL_REAL;
  if (m.route == TRT_ROUTE_STUB) {
    cls = TRT_IMPL_NAMED_SILENT;
  } else if (m.route == TRT_ROUTE_BUILTIN) {
    cls = module_default_class(m);
    bool registered = false;
    for (int i = 0; i < m.fn_count; ++i) {
      if (strcmp(m.fns[i].name, symbol) == 0) {
        if (m.fns[i].impl_class != TRT_IMPL_REAL)
          cls = m.fns[i].impl_class;
        registered = true;
        break;
      }
    }
    if (!registered && name_eq(m.name, "msvcr100.dll")) return 0;
  }
  // An explicit symbol-level entry is a stronger statement than the module
  // default, and the only way to call one symbol REAL while its module records.
  bool named = false;
  const trt_impl_class named_cls = symbol_override_class(target, symbol, &named);
  if (named) cls = named_cls;
  if (cls_out) *cls_out = cls;
  return 1;
}

// ---------------------------------------------------------------------------
// Module coverage for real PC games.
//
// A shipped game imports far more than kernel32/user32. Every name it
// imports must resolve to SOMETHING at load time or the game never starts:
//   - SYSTEM: the console ships the real DLL (host binds it by name)
//   - BUILTIN: we implement it (kernel32 core, user32 window layer)
//   - STUB: not implemented here; binds to a fail-visible thunk so the
//           game still boots and the log names the missing piece
// Registration never overwrites a module the bridges already registered.
namespace {

struct mod_default { const char* name; trt_route route; };

const mod_default k_defaults[] = {
    // ---- graphics / presentation (console ships these) ----
    {"d3d11.dll", TRT_ROUTE_SYSTEM},
    // Xbox UWP ships D3D12 (UWP app model; DirectStorage sits on it).
    // Provenance: Xbox UWP D3D12 is exposed through the API set schema and
    // LoadLibrary("d3d12.dll") resolves in the AppContainer.
    {"d3d12.dll", TRT_ROUTE_SYSTEM},
    {"d3d12core.dll", TRT_ROUTE_SYSTEM},
    // DirectStorage: games normally SHIP dstorage.dll/dstoragecore.dll in
    // their own directory (the Go Next corpus does); the console also
    // carries them, so route SYSTEM as fallback when the game does not
    // bring its own copy.
    {"dstorage.dll", TRT_ROUTE_SYSTEM},
    {"dstoragecore.dll", TRT_ROUTE_SYSTEM},
    {"dxgi.dll", TRT_ROUTE_SYSTEM},
    {"d3dcompiler_47.dll", TRT_ROUTE_SYSTEM},
    {"d3dcompiler_46.dll", TRT_ROUTE_SYSTEM},
    {"d3dcompiler_43.dll", TRT_ROUTE_SYSTEM},
    {"dcomp.dll", TRT_ROUTE_SYSTEM},
    {"d2d1.dll", TRT_ROUTE_SYSTEM},
    {"dwrite.dll", TRT_ROUTE_SYSTEM},
    // gdi32: no SYSTEM route — console LoadLibrary("gdi32.dll") fails in an
    // AppContainer (desktop-shell DLL), so a fake SYSTEM bind would HIDE
    // the gap. bridge_gdi registers it BUILTIN; this default is BUILTIN too
    // so the route is honest even before boot.
    {"gdi32.dll", TRT_ROUTE_BUILTIN},
    {"comctl32.dll", TRT_ROUTE_BUILTIN},  // M?: common-controls acceptance
    {"dwmapi.dll", TRT_ROUTE_SYSTEM},
    // UIAutomationCore: UnityPlayer imports the Uia* accessibility surface;
    // console has no UIA — STUB binds fail-visible, calls name themselves
    {"uiautomationcore.dll", TRT_ROUTE_STUB},
    {"uxtheme.dll", TRT_ROUTE_BUILTIN},
    {"msimg32.dll", TRT_ROUTE_BUILTIN},
    {"vulkan-1.dll", TRT_ROUTE_BUILTIN},
    {"comdlg32.dll", TRT_ROUTE_BUILTIN},
    {"oleacc.dll", TRT_ROUTE_BUILTIN},

    // ---- COM / OLE / WinRT ----
    {"ole32.dll", TRT_ROUTE_BUILTIN},  // M7: COM boot (bridge_ole)
    {"oleaut32.dll", TRT_ROUTE_BUILTIN},  // M7: BSTR/variant (bridge_ole)
    {"combase.dll", TRT_ROUTE_SYSTEM},

    // ---- core runtime / CRT ----
    {"ucrtbase.dll", TRT_ROUTE_SYSTEM},
    {"api-ms-win-crt-runtime-l1-1-0.dll", TRT_ROUTE_SYSTEM},
    {"ntdll.dll", TRT_ROUTE_SYSTEM},

    // ---- networking ----
    {"ws2_32.dll", TRT_ROUTE_SYSTEM},
    {"wldap32.dll", TRT_ROUTE_SYSTEM},
    {"mswsock.dll", TRT_ROUTE_BUILTIN},
    {"winhttp.dll", TRT_ROUTE_BUILTIN},
    {"wininet.dll", TRT_ROUTE_BUILTIN},   // STAGE 5: WinINet not available to
                                          // UWP — honest-runtime bridge
    {"dnsapi.dll", TRT_ROUTE_BUILTIN},
    {"iphlpapi.dll", TRT_ROUTE_BUILTIN},  // STAGE 5: honest no-data bridge
    {"netapi32.dll", TRT_ROUTE_BUILTIN},
    {"mpr.dll", TRT_ROUTE_BUILTIN},
    {"dhcpcsvc.dll", TRT_ROUTE_BUILTIN},
    {"normaliz.dll", TRT_ROUTE_BUILTIN},
    // wldap32: sekiro.exe imports 16 LDAP ordinals by number (ldap_init,
    // ldap_search_s, ldap_simple_bind_s, ldap_first_entry, ...); no LDAP
    // server exists on a console, so STUB binds them fail-visible instead
    // of killing the load. Any call names itself in the log.
    {"wldap32.dll", TRT_ROUTE_STUB},
    // sensapi/rasapi32/httpapi/websocket honest surfaces (R11):
    // sensapi answers from a real probe; the rest fail named.
    {"sensapi.dll", TRT_ROUTE_BUILTIN},
    {"rasapi32.dll", TRT_ROUTE_BUILTIN},
    {"httpapi.dll", TRT_ROUTE_BUILTIN},
    {"websocket.dll", TRT_ROUTE_BUILTIN},

    // ---- crypto / security / services ----
    {"bcrypt.dll", TRT_ROUTE_SYSTEM},
    {"ncrypt.dll", TRT_ROUTE_BUILTIN},
    {"crypt32.dll", TRT_ROUTE_BUILTIN},   // STAGE 5: no cert store on console
                                          // — honest-fail bridge
    {"cryptui.dll", TRT_ROUTE_BUILTIN},
    {"secur32.dll", TRT_ROUTE_BUILTIN},
    {"sechost.dll", TRT_ROUTE_BUILTIN},
    {"sspicli.dll", TRT_ROUTE_BUILTIN},
    {"wintrust.dll", TRT_ROUTE_BUILTIN},
    {"credui.dll", TRT_ROUTE_BUILTIN},

    // ---- shell / env / misc ----
    {"shlwapi.dll", TRT_ROUTE_BUILTIN},  // M7: Path* helpers (bridge_shlwapi)
    {"shell32.dll", TRT_ROUTE_BUILTIN},  // M7: SHGetFolderPath (bridge_shell)
    {"shfolder.dll", TRT_ROUTE_BUILTIN},  // M7: shim onto SHGetFolderPath
    {"shcore.dll", TRT_ROUTE_SYSTEM},
    {"version.dll", TRT_ROUTE_SYSTEM},
    {"propsys.dll", TRT_ROUTE_BUILTIN},
    {"userenv.dll", TRT_ROUTE_BUILTIN},
    {"psapi.dll", TRT_ROUTE_BUILTIN},     // STAGE 5: real guest module list
                                          // from the image registry
    {"hid.dll", TRT_ROUTE_SYSTEM},
    {"setupapi.dll", TRT_ROUTE_SYSTEM},
    {"avrt.dll", TRT_ROUTE_SYSTEM},
    {"icuuc.dll", TRT_ROUTE_BUILTIN},     // run82: system ICU ustring
    {"icu.dll", TRT_ROUTE_BUILTIN},       // run82: same ustring surface
    {"imm32.dll", TRT_ROUTE_BUILTIN},     // STAGE 5: no IME on console —
                                          // honest no-IME bridge
    {"usp10.dll", TRT_ROUTE_BUILTIN},
    {"wtsapi32.dll", TRT_ROUTE_BUILTIN},
    {"dbghelp.dll", TRT_ROUTE_BUILTIN},   // STAGE 5: symbol records + real
                                          // text crash-report bridge
    {"dbgcore.dll", TRT_ROUTE_BUILTIN},   // STAGE 5: dump engine (same surface)
    {"dxcore.dll", TRT_ROUTE_BUILTIN},
    {"directxmath.dll", TRT_ROUTE_BUILTIN},
    {"tbs.dll", TRT_ROUTE_BUILTIN},

    // ---- input: XInput (console = XINPUTUAP) ----
    {"xinput1_4.dll", TRT_ROUTE_SYSTEM},

    // ---- no console equivalent: fail-visible work items ----
    // (d3d9/d3d9core default to STUB here; trt_bridge_boot upgrades them
    // to the BUILTIN D3D9->D3D11 bridge)
    {"d3d9.dll", TRT_ROUTE_STUB},
    {"d3d9core.dll", TRT_ROUTE_STUB},
    {"d3d8.dll", TRT_ROUTE_BUILTIN},     // M7: D3D8 -> same backend hooks
    {"openal32.dll", TRT_ROUTE_BUILTIN}, // M7: OpenAL 1.1 -> console sink
    {"dsound.dll", TRT_ROUTE_BUILTIN},   // M6: DirectSound -> console sink
    {"ddraw.dll", TRT_ROUTE_BUILTIN},    // M6: DirectDraw -> backend present
    {"opengl32.dll", TRT_ROUTE_BUILTIN}, // OpenGL 1.x-4.x -> GLSL->HLSL -> D3D11
    {"glu32.dll", TRT_ROUTE_STUB},
    {"ktmw32.dll", TRT_ROUTE_STUB},
    {"dinput8.dll", TRT_ROUTE_STUB},     // console input = XInput
    {"dinput.dll", TRT_ROUTE_STUB},
    {"gameinput.dll", TRT_ROUTE_STUB},   // GDK input
    {"advapi32.dll", TRT_ROUTE_STUB},    // M4: registry (HKLM/HKCU hive)
    {"authz.dll", TRT_ROUTE_BUILTIN},    // authorization context / access check (Qt/ElyPrismLauncher)
    {"msacm32.dll", TRT_ROUTE_BUILTIN},  // M6: codec probes (PCM only)
    {"msvfw32.dll", TRT_ROUTE_BUILTIN},  // M6: no AVI codecs (skip logos)
    {"winspool.drv", TRT_ROUTE_BUILTIN}, // M6: no printers
    {"d3dx9_43.dll", TRT_ROUTE_BUILTIN}, // M6: D3DX math/textures/sprites
    {"d3dx9_40.dll", TRT_ROUTE_BUILTIN},
    {"d3dx9_36.dll", TRT_ROUTE_BUILTIN},
    {"d3dx9_34.dll", TRT_ROUTE_BUILTIN},
    {"d3dx9_32.dll", TRT_ROUTE_BUILTIN},
    {"d3dx9_30.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_43.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_42.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_41.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_40.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_39.dll", TRT_ROUTE_BUILTIN},
    {"d3dxof.dll", TRT_ROUTE_BUILTIN},
    {"mmdevapi.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_38.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_37.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_36.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_35.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_34.dll", TRT_ROUTE_BUILTIN},
    {"d3dx10_33.dll", TRT_ROUTE_BUILTIN},
    {"d3dx11_43.dll", TRT_ROUTE_BUILTIN},
    {"d3dx11_47.dll", TRT_ROUTE_BUILTIN},
    // steam: registered BUILTIN by bridge_steam (auth-only, no DRM bypass);
    // this STUB entry is the fallback if the bridge never registered
    {"steam_api64.dll", TRT_ROUTE_STUB},
    {"steam_api.dll", TRT_ROUTE_STUB},
    {"steamclient64.dll", TRT_ROUTE_STUB},
    // Media Foundation + DXVA (overridden BUILTIN by bridge_mf)
    {"mfplat.dll", TRT_ROUTE_BUILTIN},
    {"mfreadwrite.dll", TRT_ROUTE_BUILTIN},
    {"mf.dll", TRT_ROUTE_BUILTIN},
    {"mfuuid.dll", TRT_ROUTE_BUILTIN},
    {"evr.dll", TRT_ROUTE_BUILTIN},
    {"dxva2.dll", TRT_ROUTE_BUILTIN},
    // DirectShow + DirectMusic honest-fail surfaces
    // (bridge_honest_surfaces, R5/R6): BUILTIN so imports bind
    // and CoCreateInstance fails named, never synthesized.
    {"quartz.dll", TRT_ROUTE_BUILTIN},
    {"devenum.dll", TRT_ROUTE_BUILTIN},
    {"strmiids.dll", TRT_ROUTE_BUILTIN},
    {"qcap.dll", TRT_ROUTE_BUILTIN},
    {"qedit.dll", TRT_ROUTE_BUILTIN},
    {"amstream.dll", TRT_ROUTE_BUILTIN},
    {"msdmo.dll", TRT_ROUTE_BUILTIN},
    {"dmusic.dll", TRT_ROUTE_BUILTIN},
    {"dmime.dll", TRT_ROUTE_BUILTIN},
    {"dmband.dll", TRT_ROUTE_BUILTIN},
    {"dmloader.dll", TRT_ROUTE_BUILTIN},
    {"dmstyle.dll", TRT_ROUTE_BUILTIN},
    {"dmscript.dll", TRT_ROUTE_BUILTIN},
    {"dmsynth.dll", TRT_ROUTE_BUILTIN},
    {"dmusic32.dll", TRT_ROUTE_BUILTIN},
    // Legacy XAudio2/X3DAudio/XAPOFX (overridden BUILTIN by bridge_audio)
    {"xaudio2_7.dll", TRT_ROUTE_BUILTIN},
    {"xaudio2_6.dll", TRT_ROUTE_BUILTIN},
    {"xaudio2_5.dll", TRT_ROUTE_BUILTIN},
    {"xaudio2_4.dll", TRT_ROUTE_BUILTIN},
    {"xaudio2_3.dll", TRT_ROUTE_BUILTIN},
    {"xaudio2_2.dll", TRT_ROUTE_BUILTIN},
    {"xaudio2_1.dll", TRT_ROUTE_BUILTIN},
    {"xaudio2_0.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_7.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_6.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_5.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_4.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_3.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_2.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_1.dll", TRT_ROUTE_BUILTIN},
    {"x3daudio1_0.dll", TRT_ROUTE_BUILTIN},
    {"xapofx1_5.dll", TRT_ROUTE_BUILTIN},
    // M7 Phase 1: mscoree.dll is the .NET CLR shim (_CorExeMain/_CorDllMain)
    // — the ONLY import of Celeste.exe, Steamworks.NET.dll, and the pure-IL
    // XNA assemblies. There is NO CLR host yet (that is the Phase 4 program:
    // emulate the 32-bit CLR, or a 64-bit Mono host + XNA substitution).
    // STUB here is the honest route, not a claim that .NET works: the bind
    // lets 32-bit .NET images MAP load-only, and any call to _CorExeMain
    // traps fail-visible (the Phase 2 dispatcher logs it) instead of the
    // load dying on an import the loader cannot satisfy. When Phase 4 lands
    // a real mscoree bridge, it registers BUILTIN and overrides this.
    {"mscoree.dll", TRT_ROUTE_STUB},
    // Power / Telemetry / WER / Session (overridden BUILTIN by bridge_sys_extras)
    {"powrprof.dll", TRT_ROUTE_BUILTIN},
    {"pdh.dll", TRT_ROUTE_BUILTIN},
    {"wer.dll", TRT_ROUTE_BUILTIN},
};

} // namespace

// Defined in bridge_user32.cpp; posts the guest's clean exit (WM_QUIT path).
extern "C" void trt_bridge_post_quit(int code);

static void TRT_STDCALL mscoree_CorExitProcess(int code) {
  trt_core_log("mscoree: CorExitProcess -> clean guest quit (no CLR on console)");
  trt_bridge_post_quit(code);
}

// _CorDllMain(HMODULE, DWORD fdwReason, LPVOID lpReserved) -> BOOL
//
// The entry stub of a managed DLL. There is no CLR in the guest, so the
// assembly's module initializer (.cctor) cannot run: DLL_PROCESS_ATTACH is
// answered FALSE (the honest "not initialised") with the module named in the
// log. Detach/thread notifications have no work to fail, so they answer TRUE.
//
// The BOOL is the point: this used to land on a void function, so the value the
// guest read in EAX was whatever the last log call happened to leave there —
// a managed DLL's load "succeeded" or failed by accident.
static const char* dllmain_reason_name(unsigned long reason) {
  switch (reason) {
    case 0: return "DLL_PROCESS_DETACH";
    case 1: return "DLL_PROCESS_ATTACH";
    case 2: return "DLL_THREAD_ATTACH";
    case 3: return "DLL_THREAD_DETACH";
    default: return "UNKNOWN";
  }
}

static void utf16_to_ascii_preview(const u16* src, char* dst, size_t cap) {
  if (!dst || cap == 0) return;
  if (!src || !src[0]) {
    snprintf(dst, cap, "(null)");
    return;
  }
  size_t out = 0;
  for (size_t i = 0; src[i] && out + 1 < cap; ++i) {
    const u16 c = src[i];
    dst[out++] = (c >= 0x20u && c < 0x7Fu) ? (char)c : '?';
  }
  dst[out] = 0;
}

static int TRT_STDCALL mscoree_CorDllMain(void* handle, unsigned long reason,
                                          void* reserved) {
  (void)reserved;
  const bool attach = (reason == 1 /* DLL_PROCESS_ATTACH */);
  const char* name = nullptr;
  if (trt_images_by_handle(handle)) name = trt_images_name(handle);
  char line[360];
  snprintf(line, sizeof(line),
           "mscoree: _CorDllMain(%s, %s/%lu) -> %s: managed assembly, "
           "no CLR in the guest (module initializer not run)",
           name ? name : "?", dllmain_reason_name(reason), reason,
           attach ? "FALSE" : "TRUE");
  trt_core_log(line);
  return attach ? 0 : 1;
}

// _CorExeMain() — the entry stub of a managed .exe. Reaching it means the
// image got to the native loader instead of trt_mono_run, which cannot work:
// its code is IL. Post a clean quit instead of returning into an undefined
// continuation (the stub is a `jmp [IAT]` with no return path).
static void TRT_STDCALL mscoree_CorExeMain() {
  trt_core_log("mscoree: _CorExeMain reached the native loader (managed exe "
               "was not routed to Mono) -> clean guest quit");
  trt_bridge_post_quit(0);
}

// CorBindToRuntimeEx(pwszVersion, pwszBuildFlavor, startupFlags, rclsid,
//                    riid, ppv) -> HRESULT
// Matches the 6-argument stdcall ABI in gen_abi_arity.inc: clears *ppv and
// returns CLR_E_SHIM_RUNTIME (0x80131700) deterministically instead of leaving
// garbage in EAX or unbalancing a 32-bit stdcall stack.
static u32 TRT_STDCALL mscoree_CorBindToRuntimeEx(const u16* version,
                                                  const u16* flavor,
                                                  u32 startup_flags,
                                                  const void* rclsid,
                                                  const void* riid,
                                                  void** ppv) {
  (void)rclsid;
  (void)riid;
  if (ppv) *ppv = nullptr;
  char ver_buf[64];
  char flav_buf[32];
  utf16_to_ascii_preview(version, ver_buf, sizeof(ver_buf));
  utf16_to_ascii_preview(flavor, flav_buf, sizeof(flav_buf));
  char line[256];
  snprintf(line, sizeof(line),
           "mscoree: CorBindToRuntimeEx(version=%s, flavor=%s, flags=0x%x) -> "
           "CLR_E_SHIM_RUNTIME (0x80131700; no CLR in the AppContainer)",
           ver_buf, flav_buf, startup_flags);
  trt_core_log(line);
  return 0x80131700u;  // CLR_E_SHIM_RUNTIME
}

void trt_modules_register_defaults(void) {
  for (size_t i = 0; i < sizeof(k_defaults) / sizeof(k_defaults[0]); ++i) {
    if (find_module(k_defaults[i].name) >= 0) continue;  // bridge wins
    trt_module_register(k_defaults[i].name, k_defaults[i].route, nullptr, 0);
  }

  // Real mscoree shim (replaces the default STUB). There is no CLR on the
  // console, so managed ENTRY is named-fail — but managed EXIT must be clean:
  // the captured Go Next failed boot ended at STUB mscoree!CorExitProcess.
  // Unity IL2CPP and other managed hosts call CorExitProcess on shutdown;
  // posting the guest quit there turns that failure into a clean EXIT.
  static const trt_named_fn k_mscoree_fns[] = {
      {"CorExitProcess", (void*)&mscoree_CorExitProcess},
      {"_CorExeMain", (void*)&mscoree_CorExeMain},
      {"_CorDllMain", (void*)&mscoree_CorDllMain},
      {"CorBindToRuntimeEx", (void*)&mscoree_CorBindToRuntimeEx},
  };
  trt_module_register("mscoree.dll", TRT_ROUTE_BUILTIN, k_mscoree_fns,
                      (int)(sizeof(k_mscoree_fns) / sizeof(k_mscoree_fns[0])));
}

} // extern "C"
