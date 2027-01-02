// tiramisu/src/trt/mono_host.cpp
// Mono embedding for managed (.NET) games — Path B (Celeste).
// See mono_host.h for the contract. The Linux path below embeds via a
// dlopen'd libmono-2.0; the Windows/UWP path embeds the statically
// linked Mono built by third_party/mono-uwp (same 6.8.0.105 runtime,
// interpreter mode forced — the AppContainer blocks JIT code
// generation). Main is entered via mono_jit_exec — the same entry the mono
// CLI uses — because it sets the entry assembly: invoking Main by hand
// via mono_runtime_invoke leaves Assembly.GetEntryAssembly() NULL, and
// Celeste's Engine static constructor dereferences it (NRE in
// Monocle.Engine..cctor). The AppDomain base directory is set to the
// game's directory so content and relative paths resolve like the CLI.
//
// FNA PLATFORM: before Main runs, trt_mono_run applies
// cfg->fna_platform as environment variables (the FNA dispatch reads
// them in its static constructor) and registers the Tiramisu backend's
// native internal calls (fna_platform.cpp) with the runtime, so the
// backend's ProgramInit finds its native bridge.
#include "mono_host.h"

#include "fna_platform.h"
#include "trt_trace.h"
#include "bridge_fmod_studio.h"  // trt_fmod_studio_pcm_cache_bytes (watchdog memory line)
#include "bridge_steam.h"  // trt_steam_resolve_appid (AppID before guest entry)

#include <cstdint>
#include <cstdlib>  // malloc/free for the heap probe
#include <cstdio>
#include <csignal>  // SIGABRT handler (.126 diagnostic)
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <io.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

namespace {

// ---- logging + last error (platform-independent) ----
void (*g_log)(const char* line) = nullptr;

void mono_log(const char* line) {
  if (g_log) {
    g_log(line);
  } else {
    std::fprintf(stderr, "mono: %s\n", line);
  }
}

char g_last_error[512] = "";

int fail(const char* detail) {
  std::snprintf(g_last_error, sizeof(g_last_error), "%s", detail);
  char line[600];
  std::snprintf(line, sizeof(line), "FAIL %s", detail);
  mono_log(line);
  return TRT_ERR_MONO;
}

// ---- PE parsing helpers (platform-independent) ----
// Shared mod assembly search dir builder for UWP and Linux Mono hosts.
static std::vector<std::string> g_mono_mod_search_dirs;

// FNA/XNA substitute assembly dirs (highest priority first). Filled from
// cfg->assemblies_path + the game dir (+ the packaged <install>/fna on UWP).
// Used by the managed preload hook to remap XNA/MonoGame references to the
// FNA substitutes instead of only searching the game directory.
static std::vector<std::string> g_fna_assembly_dirs;

bool mono_file_readable(const std::string& p) {
#ifdef _WIN32
  const DWORD a = GetFileAttributesA(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st{};
  return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool mono_dir_exists(const std::string& p) {
#ifdef _WIN32
  const DWORD a = GetFileAttributesA(p.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
  struct stat st{};
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

void build_mono_mod_search_dirs(const trt_mono_config* cfg,
                                std::string* joined_out,
                                char sep_char) {
  g_mono_mod_search_dirs.clear();
  if (!cfg || !cfg->mod_dirs || cfg->mod_dir_count <= 0) return;
  static const char* const k_sub[] = {
    "", "/BepInEx/core", "/BepInEx/plugins", "/MelonLoader", "/Mods", "/Mods/bin"
  };
  for (int i = 0; i < cfg->mod_dir_count; ++i) {
    if (!cfg->mod_dirs[i] || !cfg->mod_dirs[i][0]) continue;
    std::string base = cfg->mod_dirs[i];
    for (const char* s : k_sub) {
      std::string d = base + s;
      for (char& ch : d) {
#ifdef _WIN32
        if (ch == '/') ch = '\\';
#else
        if (ch == '\\') ch = '/';
#endif
      }
      if (!mono_dir_exists(d)) continue;
      bool dup = false;
      for (const auto& ex : g_mono_mod_search_dirs) {
        if (ex == d) { dup = true; break; }
      }
      if (!dup) {
        if (joined_out) {
          if (!joined_out->empty()) joined_out->push_back(sep_char);
          *joined_out += d;
        }
        g_mono_mod_search_dirs.push_back(std::move(d));
      }
    }
  }
}

// ---- managed assembly remap (platform-independent) ----
// XNA 4.0 and MonoGame titles reference different assembly names, but FNA
// implements the same Microsoft.Xna.Framework namespaces in one core
// assembly (built as Microsoft.Xna.Framework.dll). A title that references
// MonoGame.Framework (or FNA) would otherwise fail to bind because the
// substitute is named Microsoft.Xna.Framework. The preload hook maps those
// names before the default search, so one FNA build serves both families:
//   Celeste / Fez / Axiom Verge / Rogue Legacy   -> Microsoft.Xna.Framework
//   TowerFall / Owlboy (MonoGame)                -> MonoGame.Framework
// Only names that are exact aliases are mapped; the XNA sub-assemblies
// (.Graphics, .Game, .Input.Touch, ...) keep their normal names.
std::string managed_simple_name(const char* nm) {
  if (!nm || !*nm) return std::string();
  std::string s = nm;
  const size_t slash = s.find_last_of("/\\");
  if (slash != std::string::npos) s.erase(0, slash + 1);
  if (s.size() > 4) {
    const std::string ext = s.substr(s.size() - 4);
    if ((ext == ".dll" || ext == ".DLL" || ext == ".exe" || ext == ".EXE" ||
         ext == ".Dll" || ext == ".Exe")) {
      s.erase(s.size() - 4);
    }
  }
  return s;
}

bool managed_name_equals(const std::string& simple, const char* wanted) {
  if (!wanted) return false;
  const std::string w = managed_simple_name(wanted);
  if (simple.size() != w.size()) return false;
  for (size_t i = 0; i < simple.size(); ++i) {
    char a = simple[i], b = w[i];
    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
    if (a != b) return false;
  }
  return true;
}

const char* managed_assembly_alias(const char* requested) {
  const std::string simple = managed_simple_name(requested);
  if (simple.empty()) return nullptr;
  if (managed_name_equals(simple, "MonoGame.Framework") ||
      managed_name_equals(simple, "FNA")) {
    return "Microsoft.Xna.Framework";
  }
  return nullptr;
}

void add_fna_search_dir(std::vector<std::string>* dirs, const std::string& raw,
                        char path_sep) {
  if (!dirs || raw.empty()) return;
  std::string d = raw;
  for (char& c : d) {
    if (c == '/' || c == '\\') c = path_sep;
  }
  while (d.size() > 1 && (d.back() == '/' || d.back() == '\\')) d.pop_back();
  if (!mono_dir_exists(d)) return;
  for (const auto& existing : *dirs) {
    if (existing == d) return;
  }
  dirs->push_back(std::move(d));
}

void add_fna_search_path(std::vector<std::string>* dirs, const char* paths,
                         char list_sep, char path_sep) {
  if (!dirs || !paths || !*paths) return;
  const std::string all = paths;
  size_t start = 0;
  while (start <= all.size()) {
    const size_t end = all.find(list_sep, start);
    const std::string part =
        all.substr(start, end == std::string::npos ? std::string::npos
                                                   : end - start);
    add_fna_search_dir(dirs, part, path_sep);
    if (end == std::string::npos) break;
    start = end + 1;
  }
}

// The game's own directory is the first FNA search dir: a title that ships
// its own FNA/MonoGame assemblies beside the exe wins over the packaged
// fallback.
void add_game_dir(std::vector<std::string>* dirs, const char* exe_path,
                  char path_sep) {
  if (!dirs || !exe_path || !*exe_path) return;
  const char* slash = nullptr;
  for (const char* p = exe_path; *p; ++p) {
    if (*p == '/' || *p == '\\') slash = p;
  }
  if (!slash) {
    add_fna_search_dir(dirs, ".", path_sep);
  } else if (slash == exe_path) {
    add_fna_search_dir(dirs, std::string(1, path_sep), path_sep);
  } else {
    add_fna_search_dir(dirs, std::string(exe_path, (size_t)(slash - exe_path)),
                       path_sep);
  }
}

void build_fna_search_dirs(const char* exe_path, const char* fna_path,
                           char list_sep, char path_sep) {
  g_fna_assembly_dirs.clear();
  add_game_dir(&g_fna_assembly_dirs, exe_path, path_sep);
  add_fna_search_path(&g_fna_assembly_dirs, fna_path, list_sep, path_sep);
}

u16 rd16(const u8* p) {
  return (u16)((u16)p[0] | ((u16)p[1] << 8));
}
u32 rd32(const u8* p) {
  return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

}  // namespace

static bool mono_has_module_ext(const char* nm) {
  if (!nm) return false;
  const size_t len = strlen(nm);
  if (len < 4) return false;
  const char* ext = nm + (len - 4);
  return (ext[0] == '.' &&
          (ext[1] == 'd' || ext[1] == 'D') &&
          (ext[2] == 'l' || ext[2] == 'L') &&
          (ext[3] == 'l' || ext[3] == 'L')) ||
         (ext[0] == '.' &&
          (ext[1] == 'e' || ext[1] == 'E') &&
          (ext[2] == 'x' || ext[2] == 'X') &&
          (ext[3] == 'e' || ext[3] == 'E'));
}

extern "C" const char* trt_mono_last_error(void) { return g_last_error; }

extern "C" int trt_mono_host_present(void) {
#if defined(TRT_NO_MONO_HOST)
  return 0;  // this build has no managed runtime at all
#else
  return 1;
#endif
}

extern "C" int trt_pe_is_managed(const u8* file, size_t file_size) {
  // DOS header: MZ + e_lfanew.
  if (!file || file_size < 64) return 0;
  if (rd16(file) != 0x5A4D) return 0;
  const u32 pe_off = rd32(file + 0x3C);
  // PE signature + COFF header (20 bytes) + optional-header magic.
  if ((size_t)pe_off + 24 + 2 > file_size) return 0;
  if (std::memcmp(file + pe_off, "PE\0\0", 4) != 0) return 0;
  const u8* coff = file + pe_off + 4;
  const u16 opt_size = rd16(coff + 16);
  const u8* opt = coff + 20;
  if ((size_t)pe_off + 24 + opt_size > file_size) return 0;
  if (opt_size < 2) return 0;
  const u16 magic = rd16(opt);
  // Data-directory count lives at different offsets in PE32 (0x5C) vs
  // PE32+ (0x6C); directory 14 (COM descriptor) follows the count.
  size_t dd_base;
  if (magic == 0x10B) {  // PE32
    if (opt_size < 0x60 + 8 * 15) return 0;
    dd_base = 0x60;
  } else if (magic == 0x20B) {  // PE32+
    if (opt_size < 0x70 + 8 * 15) return 0;
    dd_base = 0x70;
  } else {
    return 0;
  }
  const u8* dd = opt + dd_base + 14 * 8;
  const u32 clr_rva = rd32(dd);
  const u32 clr_size = rd32(dd + 4);
  return clr_rva != 0 && clr_size != 0;
}

#if defined(_WIN32)
// ---- Windows/UWP: real embedding, statically linked Mono ----
// The Mono runtime is built by third_party/mono-uwp/build-mono-uwp.sh
// (stock 6.8.0.105, SGen, interpreter-capable) and linked directly
// into the exe — no dlopen/LoadLibrary: the AppContainer has no
// libmono DLL to load, and direct linking is the UWP equivalent of
// dlopen. Interpreter mode is FORCED: AppContainer processes cannot
// allocate executable memory (dynamic code generation is blocked), so
// JIT code cannot run; the interpreter is proven for Celeste on Linux.
// Console-verification-pending: this wiring is buildable + linkable,
// but whether Celeste runs under it on the Series S needs a console
// test (no UWP runtime exists on Linux).
#include <mono/utils/mono-logger.h>  // mono_trace_set_* — route Mono stderr/log into tiramisu.log
#include <atomic>
#include <chrono>
#include <thread>
#include <windows.h>  // GetModuleFileNameW, SetEnvironmentVariableW,
// GetFileAttributesA, WideCharToMultiByte

// The Mono headers provide exact declarations; the calls below are
// direct (statically linked), so a signature drift fails at link time
// instead of corrupting a call at runtime.
#include <mono/jit/jit.h>
#include <mono/metadata/appdomain.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/class.h>
#include <mono/metadata/blob.h>
#include <mono/metadata/image.h>
#include <mono/metadata/loader.h>
#include <mono/metadata/metadata.h>
#include <mono/metadata/mono-config.h>
#include <mono/metadata/object.h>
#include <mono/metadata/exception.h>
extern "C" void mono_threads_request_thread_dump(void);

// WinRT MemoryManager for the watchdog memory line (patch 06): the UWP
// app memory usage + limit. Inside the enclosing _WIN32 block.
#include <winrt/base.h>  // winrt::hresult_error
#include <winrt/Windows.System.h>  // MemoryManager::AppMemoryUsage

// domain.h is not shipped in the Ubuntu libmono-2.0-dev header set, so
// mono_domain_set_config is declared directly (same as the Linux path).
extern "C" void mono_domain_set_config(MonoDomain* domain, const char* base_dir,
                                       const char* config_file_name);

// mono_jit_set_aot_only is declared in mono/mini/jit.h (not in the shipped
// header set), so it is declared directly here (same as mono_domain_set_config).
extern "C" void mono_jit_set_aot_only(int aot_only);

// mono_gc_get_heap_size / mono_gc_get_used_size are declared in
// mono/metadata/mono-gc.h (mono-gc.h:118-119), which is not in the
// shipped header set, so they are declared directly here (same as
// mono_domain_set_config). Verified exported from libmonosgen-uwp.lib
// (T symbols in mono-symbols.txt). Used by the watchdog memory line.
extern "C" int64_t mono_gc_get_heap_size(void);
extern "C" int64_t mono_gc_get_used_size(void);

namespace {

// dllmaps for the assembly-load hook (same contract as Linux: set for
// the duration of one run; Mono has no hook uninstall, and one run per
// process is the contract).
const trt_mono_dllmap* g_hook_dllmaps_uwp = nullptr;
int g_hook_dllmap_count_uwp = 0;

// --- UWP Mono diagnostics: the console has no stderr, so a fault inside
// mono_jit_init used to kill the app with no log line and no crash dump.
// Route Mono's own print/log output into tiramisu.log, guard mono_jit_init
// with SEH, and record the fault address + stack so the failing native
// function can be identified from the console log alone.
void mono_print_to_log(const char* str, mono_bool is_stdout) {
  (void)is_stdout;
  if (str && *str) mono_log(str);
}
void mono_log_to_log(const char* domain, const char* level,
                     const char* message, mono_bool fatal, void* user_data) {
  (void)user_data;
  char line[1024];
  std::snprintf(line, sizeof(line), "mono[%s/%s]%s %s",
                domain ? domain : "?", level ? level : "?",
                fatal ? " FATAL" : "", message ? message : "");
  mono_log(line);
}
void mono_unhandled_hook(MonoObject* exc, void* user_data) {
  (void)user_data;
  const char* name = "?";
  if (exc) {
    MonoClass* k = mono_object_get_class(exc);
    if (k) name = mono_class_get_name(k);
  }
  char line[768];
  std::snprintf(line, sizeof(line), "MONO UNHANDLED EXCEPTION: %s", name);
  mono_log(line);
  if (exc) {
    MonoObject* inner_exc = nullptr;
    MonoString* str = mono_object_to_string(exc, &inner_exc);
    if (str) {
      char* msg = mono_string_to_utf8(str);
      if (msg) {
        std::snprintf(line, sizeof(line), "MONO EXCEPTION MSG: %.600s", msg);
        mono_log(line);
        mono_free(msg);
      }
    }
  }
}

LONG WINAPI mono_veh(EXCEPTION_POINTERS* ep) {
  if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
  const DWORD code = ep->ExceptionRecord->ExceptionCode;
  if (code == EXCEPTION_ACCESS_VIOLATION || code == EXCEPTION_ILLEGAL_INSTRUCTION ||
      code == EXCEPTION_STACK_OVERFLOW || code == EXCEPTION_BREAKPOINT) {
    // Keep repeated exception logs from hiding the first fault on this thread.
    static thread_local DWORD last_code = 0;
    static thread_local void* last_address = nullptr;
    static thread_local unsigned repeats = 0;
    void* address = ep->ExceptionRecord->ExceptionAddress;
    if (code != last_code || address != last_address) {
      last_code = code;
      last_address = address;
      repeats = 0;
    }
    ++repeats;
    if (repeats <= 5 || (repeats - 5) % 100 == 0) {
      char line[320];
      std::snprintf(line, sizeof(line), "VEH: exception 0x%08lX at %p (occurrence %u)",
                    (unsigned long)code, address, repeats);
      mono_log(line);
    }
    if (code == EXCEPTION_ACCESS_VIOLATION) {
      static volatile LONG s_av_dump = 0;
      if (InterlockedCompareExchange(&s_av_dump, 1, 0) == 0) {
        trt_trace("TRACE VEH: managed AV, requesting Mono thread dump");
        if (ep->ContextRecord) {
          const CONTEXT* ctx = ep->ContextRecord;
          char r[320];
          std::snprintf(r, sizeof(r),
                        "TRACE VEH regs rip=%p rsp=%p rbp=%p rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx r8=%llx r9=%llx r10=%llx r11=%llx",
                        (void*)ctx->Rip, (void*)ctx->Rsp, (void*)ctx->Rbp,
                        (unsigned long long)ctx->Rax, (unsigned long long)ctx->Rbx,
                        (unsigned long long)ctx->Rcx, (unsigned long long)ctx->Rdx,
                        (unsigned long long)ctx->Rsi, (unsigned long long)ctx->Rdi,
                        (unsigned long long)ctx->R8, (unsigned long long)ctx->R9,
                        (unsigned long long)ctx->R10, (unsigned long long)ctx->R11);
          trt_trace(r);
          mono_log(r);
        }
        void* frames[32] = {};
        const USHORT n = CaptureStackBackTrace(0, 32, frames, nullptr);
        char fline[192];
        std::snprintf(fline, sizeof(fline), "TRACE VEH sync frames=%u", (unsigned)n);
        trt_trace(fline);
        for (USHORT i = 0; i < n; ++i) {
          std::snprintf(fline, sizeof(fline), "  sync[%u] %p", (unsigned)i, frames[i]);
          trt_trace(fline);
        }
        mono_threads_request_thread_dump();
      }
    }
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

// .126 diagnostic: eglib g_assert aborts via abort() -> SIGABRT, with the
// assert text on stderr only. Log the abort via the allocation-free trace
// writer (survives stdio buffering loss) and exit with code 3 so the
// termination mode is distinguishable from a kernel kill / clean exit.
void sigabrt_handler(int sig) {
  (void)sig;
  trt_trace("TRACE SIGABRT (g_assert/abort) - process aborting");
  std::fflush(nullptr);
  _exit(3);
}

// Catch C++ std::terminate (uncaught C++ exception) and unhandled SEH
// on ANY thread — both write via the allocation-free trace writer.
void tiramisu_terminate_handler() {
  trt_trace("TRACE std::terminate - process aborting");
  std::fflush(nullptr);
  _exit(4);
}

LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* ep) {
  if (ep && ep->ExceptionRecord) {
    char line[160];
    std::snprintf(line, sizeof(line),
                  "TRACE UNHANDLED SEH 0x%08lX at %p",
                  (unsigned long)ep->ExceptionRecord->ExceptionCode,
                  ep->ExceptionRecord->ExceptionAddress);
    trt_trace(line);
    std::fflush(nullptr);
  }
  return EXCEPTION_EXECUTE_HANDLER;
}

struct JitInitFault {
  DWORD code = 0;
  void* address = nullptr;
  void* module_base = nullptr;
  DWORD flags = 0;
  ULONG_PTR info0 = 0;
  ULONG_PTR info1 = 0;
  USHORT frames = 0;
  void* stack[24] = {};
  void* managed_callers[6] = {};
};
JitInitFault g_jit_fault;
int jit_init_filter(EXCEPTION_POINTERS* ep) {
  if (ep && ep->ExceptionRecord) {
    const EXCEPTION_RECORD* r = ep->ExceptionRecord;
    g_jit_fault.code = r->ExceptionCode;
    g_jit_fault.address = r->ExceptionAddress;
    g_jit_fault.flags = r->ExceptionFlags;
    if (r->NumberParameters > 0) g_jit_fault.info0 = r->ExceptionInformation[0];
    if (r->NumberParameters > 1) g_jit_fault.info1 = r->ExceptionInformation[1];
  }
  // Copy frame return addresses only while the exception context is
  // valid. Resolve names after leaving the exception filter.
  std::memset(g_jit_fault.managed_callers, 0, sizeof(g_jit_fault.managed_callers));
  if (ep && ep->ContextRecord && g_jit_fault.code == EXCEPTION_ACCESS_VIOLATION) {
    uintptr_t fp = ep->ContextRecord->Rbp;
    const uintptr_t sp = ep->ContextRecord->Rsp;
    __try {
      for (auto& pc : g_jit_fault.managed_callers) {
        if (fp < sp || fp - sp > 65536 || (fp & 7)) break;
        const auto* frame = reinterpret_cast<const uintptr_t*>(fp);
        if (frame[0] <= fp || frame[0] - fp > 65536) break;
        pc = reinterpret_cast<void*>(frame[1]);
        fp = frame[0];
      }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
      // A frame pointer is optional for optimized code.
    }
  }
  g_jit_fault.module_base = reinterpret_cast<void*>(GetModuleHandleW(nullptr));
  g_jit_fault.frames =
      CaptureStackBackTrace(0, 24, g_jit_fault.stack, nullptr);
  return EXCEPTION_EXECUTE_HANDLER;
}


void log_managed_frame(MonoDomain* domain, void* pc) {
  if (!pc || !domain) return;
  MonoJitInfo* ji = mono_jit_info_table_find(domain, pc);
  MonoMethod* method = ji ? mono_jit_info_get_method(ji) : nullptr;
  MonoClass* klass = method ? mono_method_get_class(method) : nullptr;
  if (!klass) return;
  char buf[320];
  std::snprintf(buf, sizeof(buf), "managed frame: %s.%s::%s +0x%llx",
                mono_class_get_namespace(klass), mono_class_get_name(klass),
                mono_method_get_name(method),
                (unsigned long long)((uintptr_t)pc - (uintptr_t)mono_jit_info_get_code_start(ji)));
  mono_log(buf);
}

// ReLogic.Native (Terraria IME): no IME on Xbox; honest no-ops so
// WindowsIme construction succeeds and text input stays keyboard/pad.
extern "C" {
void* ImeUi_Initialize(void* hwnd, int enabled) {
  char line[160];
  std::snprintf(line, sizeof(line),
                "relogic: ImeUi_Initialize hwnd=%p enabled=%d -> 0 (no IME)",
                hwnd, enabled);
  mono_log(line);
  trt_trace("TRACE relogic ImeUi_Initialize");
  return nullptr;
}
void ImeUi_Shutdown(void) { mono_log("relogic: ImeUi_Shutdown"); }
void ImeUi_Uninitialize(void) { mono_log("relogic: ImeUi_Uninitialize"); }
void ImeUi_Enable(void) { mono_log("relogic: ImeUi_Enable"); }
void ImeUi_Disable(void) { mono_log("relogic: ImeUi_Disable"); }
int ImeUi_IsEnabled(void) { mono_log("relogic: ImeUi_IsEnabled -> 0"); return 0; }
void ImeUi_SetCompositionString(const char* t) { (void)t; mono_log("relogic: ImeUi_SetCompositionString"); }
const char* ImeUi_GetCompositionString(void) { mono_log("relogic: ImeUi_GetCompositionString -> empty"); return ""; }
void ImeUi_OnFocus(void) { mono_log("relogic: ImeUi_OnFocus"); }
void ImeUi_OnUnfocus(void) { mono_log("relogic: ImeUi_OnUnfocus"); }
void ImeUi_SetEnabled(int enabled) { char line[96]; std::snprintf(line, sizeof(line), "relogic: ImeUi_SetEnabled %d", enabled); mono_log(line); }
int ImeUi_GetEnabled(void) { mono_log("relogic: ImeUi_GetEnabled -> 0"); return 0; }
void ImeUi_SetTextInputRect(int x, int y, int w, int h) { char line[128]; std::snprintf(line, sizeof(line), "relogic: ImeUi_SetTextInputRect %d %d %d %d", x, y, w, h); mono_log(line); }
int ImeUi_IsComposing(void) { mono_log("relogic: ImeUi_IsComposing -> 0"); return 0; }
}
void assembly_load_hook_uwp(MonoAssembly* assembly, void* user_data) {
  (void)user_data;
  MonoImage* image = mono_assembly_get_image(assembly);
  if (!image) return;
  {
    const char* nm = mono_image_get_name(image);
    char line[320];
    std::snprintf(line, sizeof(line), "mono image: %s", nm ? nm : "?");
    mono_log(line);
  }
  // Xbox has no native IME. Preserve the verified parameterless base
  // call in ReLogic's WindowsIme, but omit the desktop hook setup.
  // A ret at IL_0000 strands a call without its receiver (0.2.119).
  const char* image_name = mono_image_get_name(image);
  // An Xbox CoreWindow has no desktop System.Windows.Forms.Form or
  // non-client border. Keep all FNA resolution and swapchain decisions,
  // omitting only Terraria's desktop window-decoration operation.
  if (image_name && std::strcmp(image_name, "Terraria") == 0) {
    MonoClass* main_cls = mono_class_from_name(image, "Terraria", "Main");
    void* methods = nullptr;
    bool applied = false;
    while (main_cls) {
      MonoMethod* method = mono_class_get_methods(main_cls, &methods);
      if (!method) break;
      const char* name = mono_method_get_name(method);
      if (!name || std::strcmp(name, "SetBorderlessFormStyle") != 0) continue;
      auto* sig = mono_method_signature(method);
      if (!sig) continue;
      const int result = mono_type_get_type(mono_signature_get_return_type(sig));
      if (result != MONO_TYPE_VOID && result != MONO_TYPE_BOOLEAN) {
        mono_log("CoreWindow: unsupported border return type");
        continue;
      }
      MonoMethodHeader* header = mono_method_get_header(method);
      if (!header) continue;
      uint32_t len = 0, stack = 0;
      const auto* body = mono_method_header_get_code(header, &len, &stack);
      const int clauses = mono_method_header_get_num_clauses(header);
      char msg[160];
      std::snprintf(msg, sizeof(msg), "CoreWindow: border method len=%u clauses=%d result=%d",
                    len, clauses, result);
      mono_log(msg);
      // Use a complete ECMA-335 tiny body for the desktop-only helper.
      // A fat method can carry exception regions that must not point at
      // replaced instructions. Validate the MethodDef RVA against Mono's
      // parsed IL pointer before touching the in-memory method header.
      const uint32_t token = mono_method_get_token(method);
      const uint32_t row = token & 0xffffffu;
      const auto* table = mono_image_get_table_info(image, MONO_TABLE_METHOD);
      if (body && len && table && row && (token >> 24) == MONO_TABLE_METHOD) {
        const auto rva = mono_metadata_decode_row_col(table, row - 1, 0);
        auto* start = rva ? reinterpret_cast<unsigned char*>(mono_image_rva_map(image, rva)) : nullptr;
        const unsigned count = result == MONO_TYPE_VOID ? 1u : 2u;
        if (start && ((body == start + 1 && (start[0] & 3) == 2 && len >= count) ||
                      (body == start + 12 && (start[0] & 3) == 3 && (start[1] >> 4) == 3))) {
          DWORD old = 0, unused = 0;
          if (VirtualProtect(start, count + 1, PAGE_READWRITE, &old)) {
            start[0] = static_cast<unsigned char>((count << 2) | 2);
            if (count == 2) start[1] = 0x16;  // ldc.i4.0: no style change
            start[count] = 0x2a;  // ret
            if (!VirtualProtect(start, count + 1, old, &unused))
              mono_log("CoreWindow: cannot restore border method protection");
            applied = true;
          }
        }
      }
      mono_metadata_free_mh(header);
    }
    mono_log(applied ? "CoreWindow: skipped desktop SetBorderlessFormStyle"
                     : "CoreWindow: no compatible border method");
  }
  if (image_name && std::strcmp(image_name, "ReLogic") == 0) {
    MonoClass* cls = mono_class_from_name(
        image, "ReLogic.Localization.IME", "WindowsIme");
    void* iter = nullptr;
    int patched = 0;
    while (cls) {
      MonoMethod* m = mono_class_get_methods(cls, &iter);
      if (!m) break;
      const char* name = mono_method_get_name(m);
      if (!name || std::strcmp(name, ".ctor") != 0) continue;
      MonoMethodSignature* sig = mono_method_signature(m);
      if (!sig || mono_signature_get_param_count(sig) != 2) continue;
      MonoMethodHeader* h = mono_method_get_header(m);
      if (!h) continue;
      uint32_t size = 0, stack = 0;
      const unsigned char* code = mono_method_header_get_code(h, &size, &stack);
      // Only rewrite ldarg.0; call <base::.ctor()>; ... with no EH
      // regions. Leave other shapes alone instead of guessing offsets.
      if (code && size > 6 && code[0] == 0x02 && code[1] == 0x28 &&
          mono_method_header_get_num_clauses(h) == 0) {
        uint32_t token = 0;
        std::memcpy(&token, code + 2, sizeof(token));
        MonoMethod* base = mono_get_method(image, token, nullptr);
        MonoMethodSignature* bs = base ? mono_method_signature(base) : nullptr;
        if (bs && mono_method_get_class(base) == mono_class_get_parent(cls) &&
            std::strcmp(mono_method_get_name(base), ".ctor") == 0 &&
            mono_signature_get_param_count(bs) == 0) {
          // The managed window hook must outlive client initialization.
          // Retain complete this.field = arg stores at the head of the
          // constructor, stopping before native calls or event registration.
          uint32_t keep = 6;
          while (size - keep > 7 && code[keep] == 0x02 &&
                 (code[keep + 1] == 0x03 || code[keep + 1] == 0x04) &&
                 code[keep + 2] == 0x7d) {
            uint32_t field_token = 0;
            std::memcpy(&field_token, code + keep + 3, sizeof(field_token));
            MonoClass* owner = nullptr;
            MonoClassField* field = mono_field_from_token(image, field_token, &owner, nullptr);
            if (!field || owner != cls) break;
            char msg[160];
            std::snprintf(msg, sizeof(msg), "ime: retained field %s", mono_field_get_name(field));
            mono_log(msg);
            keep += 7;
          }
          auto* tail = const_cast<unsigned char*>(code) + keep;
          DWORD old_prot = 0, tmp = 0;
          if (VirtualProtect(tail, size - keep, PAGE_READWRITE, &old_prot)) {
            // Clear complete instructions, including operands, so Mono
            // never decodes stale token bytes after a one-byte ret.
            std::memset(tail, 0x00, size - keep - 1);  // nop
            tail[size - keep - 1] = 0x2a;  // ret
            if (!VirtualProtect(tail, size - keep, old_prot, &tmp))
              mono_log("ime: restoring IL page protection failed");
            ++patched;
          } else {
            mono_log("ime: cannot make constructor IL writable");
          }
        }
      }
      mono_metadata_free_mh(h);
    }
    mono_log(patched ? "ime: WindowsIme base ctor retained, desktop setup skipped"
                     : "ime: no matching WindowsIme constructor patched");
  }
  // FNA3D is exported from the exe itself (FNA3DAPI __declspec(dllexport)
  // under _WIN32): map it to __Internal so Mono resolves the P/Invokes
  // via GetProcAddress on the main module. Installed into EVERY image,
  // before any P/Invoke in it can resolve. FAudio is mapped the same way:
  // the core + Tiramisu UWP platform layer are compiled into the host.
  mono_dllmap_insert(image, "FNA3D", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "FAudio", nullptr, "__Internal", nullptr);
#ifdef _WIN32
  // Managed Celeste P/Invokes: the real bridges are compiled into this
  // UWP host and exported (host-bridges.def), so map them to __Internal.
  // The Linux harness uses cfg->dllmaps to the real .so files instead.
  // Also install GLOBAL dllmaps (NULL image). The per-image maps above are
  // only consulted for the image the hook saw; FNA's P/Invokes resolve from
  // a forwarded assembly context where the per-image map is not applied.
  mono_dllmap_insert(nullptr, "FNA3D", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "FAudio", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "fmod", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "fmodstudio", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "CSteamworks", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ReLogic.Native", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ReLogic.Native.dll", nullptr, "__Internal", nullptr);
  {
    static volatile LONG s_ime_probe = 0;
    if (InterlockedCompareExchange(&s_ime_probe, 1, 0) == 0) {
      HMODULE self = GetModuleHandleW(nullptr);
      const char* ime[] = {"ImeUi_Initialize", "ImeUi_Uninitialize",
                           "ImeUi_Enable", "ImeUi_Disable", "ImeUi_IsEnabled",
                           "ImeUi_GetEnabled", "ImeUi_IsComposing",
                           "ImeUi_OnFocus", "ImeUi_OnUnfocus"};
      char line[160];
      for (const char* sym : ime) {
        std::snprintf(line, sizeof(line), "relogic export %s: %s", sym,
                      GetProcAddress(self, sym) ? "FOUND" : "MISSING");
        mono_log(line);
      }
    }
  }
  mono_dllmap_insert(nullptr, "sdkencryptedappticket", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "System.Native", nullptr, "__Internal", nullptr);
  // Terraria's managed WindowsLaunch P/Invokes kernel32!LoadLibraryEx to
  // preload its native libraries. The UWP AppContainer cannot LoadLibrary
  // the desktop kernel32.dll, so map kernel32 to this host's exported
  // guest-loader entry points (see mono_kernel32_exports below).
  mono_dllmap_insert(nullptr, "kernel32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "kernel32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "gdiplus", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "gdiplus.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "user32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "user32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "gdi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "gdi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "comctl32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "comctl32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "shell32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "shell32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "advapi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "advapi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "winmm", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "winmm.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "imm32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "imm32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ole32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "oleaut32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "comdlg32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "uxtheme", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dwmapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msimg32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "winspool.drv", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "setupapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "cfgmgr32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "powrprof", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "wtsapi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "secur32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "crypt32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "version", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "psapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "iphlpapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ws2_32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "winhttp", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "wininet", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "urlmon", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "shlwapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msvcrt", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ucrtbase", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "api-ms-win-crt-runtime-l1-1-0", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ole32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "oleaut32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "comdlg32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "uxtheme.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dwmapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msimg32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "setupapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "cfgmgr32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "powrprof.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "wtsapi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "secur32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "crypt32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "version.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "psapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "iphlpapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ws2_32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "winhttp.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "wininet.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "urlmon.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "shlwapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msvcrt.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ucrtbase.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "rpcrt4", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "rpcrt4.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "bcrypt", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "bcrypt.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ncrypt", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ncrypt.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dbghelp", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dbghelp.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "odbc32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "odbc32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "opengl32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "opengl32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d9", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d9.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d11", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d11.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dxgi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dxgi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "xinput1_4", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "xinput1_4.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "xinput9_1_0", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "xinput9_1_0.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "hid", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "hid.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "cfgmgr32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "devobj", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "devobj.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "umpdc", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "umpdc.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "winusb", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "winusb.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "bthprops", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "bthprops.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "bluetoothapis", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "bluetoothapis.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "sensapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "sensapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "rasapi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "rasapi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "tapi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "tapi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "avicap32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "avicap32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "avifil32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "avifil32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msvfw32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "msvfw32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "quartz", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "quartz.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dsound", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dsound.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dinput8", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dinput8.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ddraw", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ddraw.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d8", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d8.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3dx9_43", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3dx9_43.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "openal32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "openal32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "fmodex", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "fmodex.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "binkw32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "binkw32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "wldap32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "wldap32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "netapi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "netapi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "samlib", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "samlib.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "authz", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "authz.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "profapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "profapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "userenv", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "userenv.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "wtsapi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "termsrv", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "termsrv.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "kernelbase", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "kernelbase.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ntdll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ntdll.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "combase", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "combase.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "propsys", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "propsys.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "shcore", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "shcore.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dwrite", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dwrite.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d2d1", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d2d1.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "windowscodecs", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "windowscodecs.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mfplat", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mfplat.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mfreadwrite", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mfreadwrite.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mf", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mf.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "evr", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "evr.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ksuser", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "ksuser.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "avrt", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "avrt.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mmdevapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "mmdevapi.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "audioses", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "audioses.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "spatialaudio", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "spatialaudio.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "gameinput", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "gameinput.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "xinputuap", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "xinputuap.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d12", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "d3d12.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dxcompiler", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "dxcompiler.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "vulkan-1", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "vulkan-1.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "libEGL", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "libEGL.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "libGLESv2", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(nullptr, "libGLESv2.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "fmod", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "fmodstudio", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "CSteamworks", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "sdkencryptedappticket", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "System.Native", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "kernel32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "kernel32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "gdiplus", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "gdiplus.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "user32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "user32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "gdi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "gdi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "comctl32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "comctl32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "shell32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "shell32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "advapi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "advapi32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "winmm", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "winmm.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "imm32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "imm32.dll", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "ole32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "oleaut32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "comdlg32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "uxtheme", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "dwmapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "msimg32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "winspool.drv", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "setupapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "cfgmgr32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "powrprof", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "wtsapi32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "secur32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "crypt32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "version", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "psapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "iphlpapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "ws2_32", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "winhttp", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "wininet", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "urlmon", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "shlwapi", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "msvcrt", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "ucrtbase", nullptr, "__Internal", nullptr);
  mono_dllmap_insert(image, "api-ms-win-crt-runtime-l1-1-0", nullptr, "__Internal", nullptr);
#endif
  if (!g_hook_dllmaps_uwp || g_hook_dllmap_count_uwp <= 0) return;
  for (int i = 0; i < g_hook_dllmap_count_uwp; ++i) {
    mono_dllmap_insert(image, g_hook_dllmaps_uwp[i].module, nullptr,
                       g_hook_dllmaps_uwp[i].target, nullptr);
  }
}

MonoAssembly* mod_assembly_preload_uwp(MonoAssemblyName* aname,
                                       char** assemblies_path,
                                       void* user_data) {
  (void)assemblies_path;
  (void)user_data;
  static thread_local bool s_in_hook = false;
  if (s_in_hook || !aname) return nullptr;
  const char* nm = mono_assembly_name_get_name(aname);
  if (!nm || !nm[0]) return nullptr;
  s_in_hook = true;
  MonoAssembly* res = nullptr;
  const bool has_ext = mono_has_module_ext(nm);
  for (const auto& dir : g_mono_mod_search_dirs) {
    for (int ei = 0; ei < (has_ext ? 1 : 2); ++ei) {
      const char* ext = has_ext ? "" : (ei == 0 ? ".dll" : ".exe");
      std::string cand = dir + "\\" + nm + ext;
      if (mono_file_readable(cand)) {
        MonoImageOpenStatus st = MONO_IMAGE_OK;
        res = mono_assembly_open(cand.c_str(), &st);
        if (res) {
          char line[512];
          std::snprintf(line, sizeof(line), "mono mod override: %s -> %s",
                        nm, cand.c_str());
          mono_log(line);
          s_in_hook = false;
          return res;
        }
      }
    }
  }
  // XNA/MonoGame/FNA alias remap: try the requested name first (a title's
  // own assembly beside the exe), then the FNA substitute name.
  const char* alias = managed_assembly_alias(nm);
  if (alias && !g_fna_assembly_dirs.empty()) {
    const char* wanted[2] = {nm, alias};
    for (int wi = 0; wi < 2 && !res; ++wi) {
      for (const auto& dir : g_fna_assembly_dirs) {
        for (int ei = 0; ei < (has_ext ? 1 : 2) && !res; ++ei) {
          const char* ext = has_ext ? "" : (ei == 0 ? ".dll" : ".exe");
          std::string cand = dir + "\\" + wanted[wi] + ext;
          if (!mono_file_readable(cand)) continue;
          MonoImageOpenStatus st = MONO_IMAGE_OK;
          res = mono_assembly_open(cand.c_str(), &st);
          if (res) {
            char line[512];
            std::snprintf(line, sizeof(line), "mono fna remap: %s -> %s",
                          nm, cand.c_str());
            mono_log(line);
            break;
          }
        }
      }
    }
  }
  s_in_hook = false;
  return res;
}

// UTF-16 -> UTF-8 (for the path from GetModuleFileNameW). The buffer is
// always NUL-terminated; returns false on overflow or conversion error.
bool utf16_to_utf8(const wchar_t* wide, char* out, size_t out_cap) {
  if (!wide || !out || out_cap == 0) return false;
  const int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, (int)out_cap,
                                    nullptr, nullptr);
  if (n <= 0) {
    out[0] = 0;
    return false;
  }
  return true;
}

// Install dir of the running exe (the UWP package's install location):
// the directory containing tiramisu.exe. The Mono framework assemblies
// live in <install>/mono/4.5/ and the machine config in
// <install>/etc/mono/config (packaged by tools/build-host.sh).
bool install_dir(char* out, size_t out_cap) {
  wchar_t path_w[MAX_PATH];
  const DWORD n = GetModuleFileNameW(nullptr, path_w, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  // Strip the file name (accept both separators; the path uses
  // backslashes, but be liberal).
  wchar_t* slash = nullptr;
  for (wchar_t* p = path_w; *p; ++p) {
    if (*p == L'\\' || *p == L'/') slash = p;
  }
  if (!slash) return false;
  *slash = 0;
  return utf16_to_utf8(path_w, out, out_cap);
}

// Mono's assembly search path for managed XNA titles. The offline gate sets
// cfg.assemblies_path to third_party/fna/out; on console the host leaves it
// unset, so default to the FNA substitutes shipped in <install>/fna.
static char g_default_assemblies_path[1120];
bool default_assemblies_path() {
  char install[1024];
  if (!install_dir(install, sizeof(install))) return false;
  const int n = std::snprintf(g_default_assemblies_path,
                              sizeof(g_default_assemblies_path), "%s\\fna",
                              install);
  return n > 0 && static_cast<size_t>(n) < sizeof(g_default_assemblies_path);
}

}  // namespace

extern "C" int trt_mono_run(const trt_mono_config* cfg,
                            const char* const* args, int nargs,
                            int* exit_code_out) {
  g_last_error[0] = 0;
  if (exit_code_out) *exit_code_out = 0;
  if (!cfg || !cfg->exe_path || !cfg->exe_path[0])
    return fail("trt_mono_run: no exe_path");
  if (cfg->log) g_log = cfg->log;

  // UWP: Mono/game stderr goes nowhere. Redirect it to a file in the
  // game dir so g_error()/Console.Error messages survive a silent exit.
  static bool stderr_redirected = false;
  if (!stderr_redirected && cfg->exe_path) {
    stderr_redirected = true;
    const char* slash = nullptr;
    for (const char* q = cfg->exe_path; *q; ++q)
      if (*q == '/' || *q == '\\') slash = q;
    char logpath[1200];
    // Prefer the portal-readable LocalState\logs dir: fail-visible door
    // logs and Mono thread-dump stacks go to stderr, and the game dir
    // (D:\\DevelopmentFiles) is unreachable via Device Portal.
    const char* storage_root = trt_fna_storage_root();
    if (storage_root && storage_root[0]) {
      std::snprintf(logpath, sizeof(logpath), "%s\\logs\\mono-stderr.log",
                    storage_root);
    } else if (slash) {
      const size_t n = (size_t)(slash - cfg->exe_path);
      std::memcpy(logpath, cfg->exe_path, n);
      std::memcpy(logpath + n, "\\mono-stderr.log", 17);
    } else {
      std::snprintf(logpath, sizeof(logpath), "mono-stderr.log");
    }
    wchar_t wide[1300];
    // .126: verify the redirect actually took (mono-stderr.log was 0 B
    // in .122-.125 - either nothing was written or the redirect failed
    // silently), capture stdout too (eglib may write there), and force
    // both streams unbuffered - abort() does NOT flush stdio buffers,
    // so a buffered assert message would be lost on the g_assert path.
    bool err_ok = false;
    bool out_ok = false;
    if (MultiByteToWideChar(CP_UTF8, 0, logpath, -1, wide, 1300) > 0) {
      FILE* f_err = _wfreopen(wide, L"w", stderr);
      FILE* f_out = _wfreopen(wide, L"a", stdout);
      if (f_err) std::setvbuf(stderr, nullptr, _IONBF, 0);
      if (f_out) std::setvbuf(stdout, nullptr, _IONBF, 0);
      err_ok = (f_err != nullptr);
      out_ok = (f_out != nullptr);
    }
    {
      char line[256];
      std::snprintf(line, sizeof(line),
                    "126 diag: stderr->%s %s, stdout %s", logpath,
                    err_ok ? "ok" : "FAILED", out_ok ? "ok" : "FAILED");
      mono_log(line);
    }
  }

  // Install Mono diagnostic handlers FIRST: on the console there is no
  // console, so Mono's stderr/log vanishes — route it into tiramisu.log.
  mono_trace_set_print_handler(mono_print_to_log);
  mono_trace_set_printerr_handler(mono_print_to_log);
  mono_trace_set_log_handler(mono_log_to_log, nullptr);

  // FNA platform selection via environment variables, as on Linux —
  // but through SetEnvironmentVariableW (the UCRT setenv/unsetenv are
  // not available under UWP; the Win32 API is the direct equivalent
  // and works in the AppContainer). Passing NULL deletes the variable.
  if (cfg->fna_platform && cfg->fna_platform[0]) {
    if (std::strcmp(cfg->fna_platform, "tiramisu") == 0) {
      SetEnvironmentVariableW(L"TIRAMISU_FNA_PLATFORM", L"1");
      SetEnvironmentVariableW(L"FNA_PLATFORM_BACKEND", L"TIRAMISU");
      mono_log("fna platform: tiramisu (host surface + host input)");
    } else if (std::strcmp(cfg->fna_platform, "sdl2") == 0) {
      SetEnvironmentVariableW(L"TIRAMISU_FNA_PLATFORM", nullptr);
      SetEnvironmentVariableW(L"FNA_PLATFORM_BACKEND", L"SDL2");
      mono_log("fna platform: sdl2");
    } else {
      char detail[512];
      std::snprintf(detail, sizeof(detail),
                    "unknown fna_platform \"%s\" (want \"tiramisu\" or "
                    "\"sdl2\")",
                    cfg->fna_platform);
      return fail(detail);
    }
  }

  // Framework + config dirs: derived from the install dir unless the
  // caller overrode them. The layout (packaged by build-host.sh) is
  // <install>/mono/4.5/*.dll + <install>/mono/gac/... and
  // <install>/etc/mono/config, mirroring Linux's /usr/lib + /etc split.
  char install[1024];
  if (!install_dir(install, sizeof(install)))
    return fail("trt_mono_run: cannot determine install dir");
  char framework_dir[1024];
  char config_dir[1120];
  std::snprintf(framework_dir, sizeof(framework_dir), "%s",
                cfg->framework_dir && cfg->framework_dir[0]
                    ? cfg->framework_dir
                    : install);
  if (cfg->config_dir && cfg->config_dir[0]) {
    std::snprintf(config_dir, sizeof(config_dir), "%s", cfg->config_dir);
  } else {
    std::snprintf(config_dir, sizeof(config_dir), "%s\\etc", install);
  }

  // Interpreter selection must be visible before Mono's dirs/config
  // startup phase. The old order parsed --interpreter only after
  // mono_set_dirs/mono_config_parse and logged interpreter mode while
  // Terraria still faulted in JIT/trampoline heap code. Put the flag in
  // MONO_ENV_OPTIONS and parse it before mono_set_dirs so the runtime
  // snapshots the interpreter request during early startup.
  SetEnvironmentVariableW(L"MONO_ENV_OPTIONS", L"--interpreter --trace=ReLogic,Terraria");
  {
    char* opt_argv[3] = {(char*)"tiramisu-mono", (char*)"--interpreter",
                         (char*)"--trace=ReLogic,Terraria"};
    mono_jit_parse_options(3, opt_argv);
    mono_log("mode: interpreter requested before mono_set_dirs (MONO_ENV_OPTIONS=--interpreter --trace=ReLogic,Terraria)");
  }

  // Dirs FIRST, then the machine config: mono_config_parse(nullptr)
  // reads <config_dir>/mono/config, and the compiled-in default config
  // dir is meaningless for a UWP package. (Linux does config first
  // because its compiled-in default, /etc, is already right.)
  mono_set_dirs(framework_dir, config_dir);
  mono_config_parse(nullptr);
  {
    std::string combined_asm_path;
    build_mono_mod_search_dirs(cfg, &combined_asm_path, ';');
    const char* base_asm = nullptr;
    if (cfg->assemblies_path && cfg->assemblies_path[0]) {
      base_asm = cfg->assemblies_path;
    } else if (default_assemblies_path()) {
      base_asm = g_default_assemblies_path;
    }
    if (base_asm && base_asm[0]) {
      if (!combined_asm_path.empty()) combined_asm_path.push_back(';');
      combined_asm_path += base_asm;
    }
    if (!combined_asm_path.empty()) {
      mono_set_assemblies_path(combined_asm_path.c_str());
    }
    build_fna_search_dirs(cfg->exe_path, base_asm ? base_asm : "", ';', '\\');
  }
  {
    char line[2300];
    std::snprintf(line, sizeof(line), "mono dirs: framework=%s config=%s",
                  framework_dir, config_dir);
    mono_log(line);
  }

  // Diagnostic: route Mono GC/thread events into tiramisu.log so a
  // stop-the-world deadlock is visible. .126 adds dll,asm (surfaces
  // DllImport resolution traces, suppressed by default) and a 64 MB
  // nursery: if the death is the first-finalization JIT compile
  // (gc.c:296-306), deferring the first GC past startup lets the game
  // proceed past Steamworks.NET - the decisive discriminator.
  SetEnvironmentVariableW(L"MONO_LOG_MASK", L"gc,thread,dll,asm");
  SetEnvironmentVariableW(L"MONO_LOG_LEVEL", L"debug");
  // The Xbox trace parked Mono inside drain_gray_stack_concurrent and
  // never returned from the native WaitOnAddress barrier. Select SGen's
  // supported serial major collector on UWP; this avoids the concurrent
  // marker worker barrier while preserving the normal SGen heap/nursery.
  SetEnvironmentVariableW(L"MONO_GC_PARAMS", L"nursery-size=64m,major=marksweep");

  // Interpreter mode is FORCED on UWP: the AppContainer blocks dynamic
  // code generation, so JIT code cannot execute; the interpreter is the
  // only execution engine. (cfg->interpreter is ignored here — there is
  // no JIT path on UWP to select.)
  {
    mono_log("mode: interpreter (forced on UWP; requested before mono_set_dirs)");
  // Diagnostic: can Mono's __Internal path see the exported bridge
  // functions in this exe? These are the flat P/Invoke entry points.
  {
    HMODULE self = GetModuleHandleW(nullptr);
    const char* probes[] = {"Init", "RestartAppIfNecessary", "FMOD_System_Create",
                            "FNA3D_CreateDevice", "TiramisuFNA_Ping"};
    char line[256];
    std::snprintf(line, sizeof(line), "self module: %p", (void*)self);
    mono_log(line);
    for (const char* sym : probes) {
      void* fn = (void*)GetProcAddress(self, sym);
      std::snprintf(line, sizeof(line), "export %s: %s", sym,
                    fn ? "FOUND" : "MISSING");
      mono_log(line);
    }
  }

  }

  // NOTE (.124): mono_aot_only is NOT set before mono_jit_init - .123
  // proved it kills mini_init itself (died before mscorlib loaded).
  // It is set AFTER init succeeds (below), so init runs normally
  // (patches 28+29 handle it) and Main runs with no trampolines.

  // Install the dllmap hook BEFORE opening any assembly so every image —
  // the exe, its managed DLLs, lazily-loaded assemblies — gets the maps.
  g_hook_dllmaps_uwp = cfg->dllmaps;
  g_hook_dllmap_count_uwp = cfg->dllmap_count;
  mono_install_assembly_load_hook(assembly_load_hook_uwp, nullptr);
  mono_install_assembly_preload_hook(mod_assembly_preload_uwp, nullptr);

  {
    char line[700];
    std::snprintf(line, sizeof(line), "opening %s", cfg->exe_path);
    mono_log(line);
  }
  // .126 diagnostic: install the VEH (defined since .105 but never
  // installed - a non-main-thread AV was totally silent) and a SIGABRT
  // handler (g_assert aborts via abort()). Both must be in place before
  // mono_jit_init so the whole run is covered.
  {
    // AddVectoredExceptionHandler is not declared in the UWP-partitioned
    // headers, so resolve it at runtime from kernel32.dll; if it is
    // unavailable the VEH is skipped (logged) instead of failing the link.
    using AddVehFn =
        PVOID (WINAPI*)(ULONG, LONG (WINAPI*)(EXCEPTION_POINTERS*));
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    auto pAddVeh = k32 ? reinterpret_cast<AddVehFn>(
                              GetProcAddress(k32, "AddVectoredExceptionHandler"))
                       : nullptr;
    PVOID veh = pAddVeh ? pAddVeh(1, mono_veh) : nullptr;
    std::signal(SIGABRT, sigabrt_handler);
    std::set_terminate(tiramisu_terminate_handler);
    HMODULE k32b = GetModuleHandleW(L"kernel32.dll");
    using SetUefFn = LONG (WINAPI*)(LONG (WINAPI*)(EXCEPTION_POINTERS*));
    auto pSetUef = k32b ? reinterpret_cast<SetUefFn>(
        GetProcAddress(k32b, "SetUnhandledExceptionFilter")) : nullptr;
    if (pSetUef) pSetUef(unhandled_filter);
    char line[256];
    std::snprintf(line, sizeof(line),
                  "126 diag: VEH %s, SIGABRT handler installed, "
                  "nursery=64m",
                  veh ? "installed" : "FAILED");
    mono_log(line);
  }
  mono_log("mono_jit_init: calling (SEH-guarded)");
  MonoDomain* domain = nullptr;
  __try {
    domain = mono_jit_init(
        cfg->domain_name ? cfg->domain_name : "tiramisu-mono");
  } __except (jit_init_filter(GetExceptionInformation())) {
    domain = nullptr;
  }
  if (g_jit_fault.code != 0) {
    const auto base = reinterpret_cast<ULONG_PTR>(g_jit_fault.module_base);
    const auto addr = reinterpret_cast<ULONG_PTR>(g_jit_fault.address);
    char detail[512];
    std::snprintf(detail, sizeof(detail),
                  "mono_jit_init SEH 0x%08lX at %p (modbase=%p rva=0x%llX) "
                  "flags=0x%lX info0=0x%llX info1=0x%llX frames=%u",
                  (unsigned long)g_jit_fault.code, g_jit_fault.address,
                  g_jit_fault.module_base,
                  (unsigned long long)(addr >= base ? addr - base : 0),
                  (unsigned long)g_jit_fault.flags,
                  (unsigned long long)g_jit_fault.info0,
                  (unsigned long long)g_jit_fault.info1,
                  (unsigned)g_jit_fault.frames);
    mono_log(detail);
    for (USHORT i = 0; i < g_jit_fault.frames; ++i) {
      const auto fa = reinterpret_cast<ULONG_PTR>(g_jit_fault.stack[i]);
      char frame[160];
      std::snprintf(frame, sizeof(frame), "  jit_frame[%u] %p rva=0x%llX",
                    (unsigned)i, g_jit_fault.stack[i],
                    (unsigned long long)(fa >= base ? fa - base : 0));
      mono_log(frame);
    }
    return fail("mono_jit_init raised SEH");
  }
  if (!domain) return fail("mono_jit_init returned NULL");
  mono_log("mono_jit_init: domain ok");

  // NOTE (.125): mono_aot_only is NOT set here. .123 (pre-init) died in
  // mini_init; .124 (post-init) died in mono_assembly_open. aot_only
  // without AOT images is not viable - Mono needs AOT images for every
  // assembly it loads in aot-only mode. The .122 baseline (no aot_only)
  // is restored; the analyst's fix lands on top of it.

  // Register the Tiramisu backend's native internal calls now, before
  // any managed code runs (same as Linux).
  trt_fna_register_internal_calls(
      (trt_fna_add_internal_call_fn)mono_add_internal_call);
  mono_log("fna platform: native internal calls registered");

  // Set the AppDomain base directory to the game's directory and apply
  // the game's .config file if it has one (Celeste.exe.config pins the
  // v4.0/.NET 4.5 runtime). Must happen before the main assembly is
  // opened. Always pass the .config path, like the mono CLI: this Mono
  // build's mono_domain_set_config strlen()s it unconditionally, so
  // NULL segfaults. Mono ignores a missing file. Paths on Windows use
  // backslashes; accept both separators.
  {
    const char* slash = nullptr;
    for (const char* p = cfg->exe_path; *p; ++p) {
      if (*p == '/' || *p == '\\') slash = p;
    }
    char game_dir[1024];
    if (!slash) {
      std::snprintf(game_dir, sizeof(game_dir), ".");
    } else if (slash == cfg->exe_path) {
      std::snprintf(game_dir, sizeof(game_dir), "\\");
    } else {
      const size_t len = (size_t)(slash - cfg->exe_path);
      if (len >= sizeof(game_dir))
        return fail("exe_path directory too long");
      std::memcpy(game_dir, cfg->exe_path, len);
      game_dir[len] = 0;
    }
    char config_path[1120];
    std::snprintf(config_path, sizeof(config_path), "%s.config", cfg->exe_path);
    const bool has_config =
        (GetFileAttributesA(config_path) != INVALID_FILE_ATTRIBUTES);
    // UWP: the process CWD is the read-only package install dir, so a
    // game that writes a relative path (Celeste: error_log.txt) gets
    // UnauthorizedAccessException. Point CWD at the writable game dir.
    wchar_t game_dir_w[1200];
    if (MultiByteToWideChar(CP_UTF8, 0, game_dir, -1, game_dir_w, 1200) > 0)
      SetCurrentDirectoryW(game_dir_w);
    mono_domain_set_config(domain, game_dir, config_path);
    char line[1200];
    std::snprintf(line, sizeof(line), "domain base dir: %s%s", game_dir,
                  has_config ? " (exe .config applied)" : "");
    mono_log(line);
  }

  if (cfg->preloader_assembly && cfg->preloader_assembly[0] &&
      mono_file_readable(cfg->preloader_assembly)) {
    wchar_t w_proc[1024] = {};
    wchar_t w_dll[1024] = {};
    if (MultiByteToWideChar(CP_UTF8, 0, cfg->exe_path, -1, w_proc, 1024) > 0) {
      SetEnvironmentVariableW(L"DOORSTOP_PROCESS_PATH", w_proc);
    }
    if (MultiByteToWideChar(CP_UTF8, 0, cfg->preloader_assembly, -1, w_dll, 1024) > 0) {
      SetEnvironmentVariableW(L"DOORSTOP_INVOKE_DLL_PATH", w_dll);
    }
    SetEnvironmentVariableW(L"DOORSTOP_ENABLED", L"TRUE");
    MonoAssembly* pre = mono_domain_assembly_open(domain, cfg->preloader_assembly);
    if (pre) {
      char line[768];
      std::snprintf(line, sizeof(line), "mono mod preloader loaded: %s",
                    cfg->preloader_assembly);
      mono_log(line);
      char* pre_argv[1] = {const_cast<char*>(cfg->exe_path)};
      mono_jit_exec(domain, pre, 1, pre_argv);
    } else {
      mono_log("mono mod preloader failed to open (continuing to main assembly)");
    }
  }

  trt_trace("TRACE assembly open enter");
  MonoAssembly* assembly = mono_domain_assembly_open(domain, cfg->exe_path);
  if (!assembly) {
    char detail[512];
    std::snprintf(detail, sizeof(detail),
                  "mono_domain_assembly_open failed for %s", cfg->exe_path);
    return fail(detail);
  }
  trt_trace("TRACE assembly open ok");

  // Enter Main via mono_jit_exec — the same entry the mono CLI uses. It
  // sets the entry assembly (so Assembly.GetEntryAssembly() works —
  // Celeste's Engine static constructor dereferences it) and invokes
  // Main with argv[1..] as its string[] args; argv[0] is the exe path.
  // It returns the game's exit code, or -1 when Main is missing or an
  // unhandled managed exception escapes. A game whose Main legitimately
  // returns -1 would be misreported as a failure; Celeste's Main is
  // void, so -1 is unambiguous here.
  mono_install_unhandled_exception_hook(mono_unhandled_hook, nullptr);
  mono_log("unhandled exception hook installed");
  mono_log("invoking managed Main");
  std::atomic<bool> wd_stop{false};
  std::thread wd([&wd_stop]() {
    // Tracing watchdog: uses the allocation-free trace writer (NOT
    // mono_log, which blocks on the heap lock / g_file_mu during the
    // freeze) and probes heap health each cycle: a hung malloc = the
    // CRT heap lock is held (H1). Per cycle: PROBE enter -> malloc ->
    // PROBE ok. If "enter" appears with no "ok", the heap is locked.
    for (int i = 0; i < 200 && !wd_stop.load(); ++i) {
      std::this_thread::sleep_for(std::chrono::seconds(3));
      if (!wd_stop.load()) {
        char t[96];
        std::snprintf(t, sizeof(t), "TRACE watchdog: Main still running (%ds)",
                      (i + 1) * 3);
        trt_trace(t);
        if (i == 9 || i == 29) {
          // Hang diagnosis: managed stack of every Mono thread (main
          // thread silent after SteamInput.Init on Terraria). Output
          // routes via the Mono log handler into tiramisu.log.
          trt_trace("TRACE watchdog: requesting Mono thread dump");
          mono_threads_request_thread_dump();
        }
        trt_trace("TRACE PROBE malloc enter");
        void* p = std::malloc(64);
        if (p) {
          trt_trace("TRACE PROBE malloc ok");
          std::free(p);
        } else {
          trt_trace("TRACE PROBE malloc NULL (out of memory)");
        }
        // Memory instrumentation (oom-analysis.md section 6.1): the
        // DECISIVE measurement for the .141 ceiling — if app usage
        // climbs toward the 5 GB limit before the death, it is OOM; if
        // it stays flat (~500 MB), it is a silent crash. Allocation-free
        // (stack buffer + trt_trace), like the rest of this watchdog.
        {
          char m[192];
          try {
            using winrt::Windows::System::MemoryManager;
            const uint64_t usage = MemoryManager::AppMemoryUsage();
            const uint64_t limit = MemoryManager::AppMemoryUsageLimit();
            const uint64_t pcm = trt_fmod_studio_pcm_cache_bytes();
            const int64_t heap = mono_gc_get_heap_size();
            const int64_t used = mono_gc_get_used_size();
            std::snprintf(m, sizeof(m),
                          "TRACE mem: app %llu/%llu MiB, pcm %llu MiB, "
                          "sgen heap %lld used %lld MiB",
                          (unsigned long long)(usage / (1024 * 1024)),
                          (unsigned long long)(limit / (1024 * 1024)),
                          (unsigned long long)(pcm / (1024 * 1024)),
                          (long long)(heap / (1024 * 1024)),
                          (long long)(used / (1024 * 1024)));
          } catch (const winrt::hresult_error&) {
            std::snprintf(m, sizeof(m),
                          "TRACE mem: app usage query failed");
          }
          trt_trace(m);
        }
      }
    }
  });
  std::vector<char*> exec_argv;
  exec_argv.reserve((size_t)(nargs > 0 ? nargs : 0) + 1);
  exec_argv.push_back(const_cast<char*>(cfg->exe_path));
  for (int i = 0; i < nargs; ++i)
    exec_argv.push_back(const_cast<char*>(args[i] ? args[i] : ""));
  int exec_rc = -999;
  trt_trace("TRACE mono_jit_exec enter");
  __try {
    exec_rc = mono_jit_exec(
        domain, assembly, (int)exec_argv.size(), exec_argv.data());
  } __except (jit_init_filter(GetExceptionInformation())) {
    char ex[256];
    std::snprintf(ex, sizeof(ex),
                  "managed Main raised SEH 0x%08lX at %p",
                  (unsigned long)g_jit_fault.code, g_jit_fault.address);
    mono_log(ex);
    trt_trace(ex);
    log_managed_frame(domain, g_jit_fault.address);
    for (void* pc : g_jit_fault.managed_callers) log_managed_frame(domain, pc);
    mono_threads_request_thread_dump();
    exec_rc = -999;
  }
  trt_trace("TRACE mono_jit_exec returned");
  wd_stop.store(true);
  if (wd.joinable()) wd.join();
  if (exec_rc == -1)
    return fail("mono_jit_exec failed: no Main or unhandled managed "
                "exception (see stderr)");
  if (exit_code_out) *exit_code_out = exec_rc;
  {
    char line[96];
    std::snprintf(line, sizeof(line), "managed Main returned (exit code %d)",
                  exec_rc);
    mono_log(line);
  }
  // Surface game-dir diagnostics (mono-stderr.log / client-crashlog.txt)
  // into tiramisu.log: titles that swallow their startup exception and
  // return 0 (Terraria) otherwise leave no retrievable evidence, since
  // the game dir is not reachable through Device Portal.
  {
    const char* slash = nullptr;
    for (const char* q = cfg->exe_path; *q; ++q)
      if (*q == 47 || *q == 92) slash = q;
    const char* names[2] = {"mono-stderr.log", "client-crashlog.txt"};
    for (const char* nm : names) {
      char path[1300];
      if (slash) {
        const size_t n = (size_t)(slash - cfg->exe_path);
        std::snprintf(path, sizeof(path), "%.*s%c%s", (int)n,
                      cfg->exe_path, 92, nm);
      } else {
        std::snprintf(path, sizeof(path), "%s", nm);
      }
      wchar_t wide[1400];
      std::FILE* f = nullptr;
      if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 1400) > 0)
        f = _wfopen(wide, L"rb");
      if (!f) {
        char ebuf[1400];
        std::snprintf(ebuf, sizeof(ebuf), "game-diag %s: open failed (%s)",
                      nm, path);
        mono_log(ebuf);
        continue;
      }
      std::fseek(f, 0, SEEK_END);
      long sz = std::ftell(f);
      long start = sz > 4096 ? sz - 4096 : 0;
      std::fseek(f, start, SEEK_SET);
      char buf[4097];
      size_t got = std::fread(buf, 1, 4096, f);
      std::fclose(f);
      buf[got] = 0;
      char hdr[160];
      std::snprintf(hdr, sizeof(hdr), "game-diag %s (%ld bytes, tail):", nm, sz);
      mono_log(hdr);
      char* line = buf;
      for (size_t i = 0; i <= got; ++i) {
        if (buf[i] == 10 || buf[i] == 0) {
          buf[i] = 0;
          if (*line) mono_log(line);
          line = buf + i + 1;
        }
      }
    }
  }
  mono_jit_cleanup(domain);
  return TRT_OK;
}

#else
// ---- Linux: real embedding via dlopen'd libmono-2.0 ----
#include <cstdlib>  // setenv/unsetenv (FNA platform selection)
#include <dlfcn.h>
#include <unistd.h>

// The Mono headers provide exact declarations; the function-pointer table
// below is built from them with decltype, so a signature drift fails at
// compile time instead of corrupting a call at runtime.
#include <mono/jit/jit.h>
#include <mono/metadata/appdomain.h>
#include <mono/metadata/assembly.h>
#include <mono/metadata/blob.h>
#include <mono/metadata/image.h>
#include <mono/metadata/loader.h>
#include <mono/metadata/metadata.h>
#include <mono/metadata/mono-config.h>
#include <mono/metadata/object.h>

// domain.h is not shipped in the Ubuntu libmono-2.0-dev header set, so
// mono_domain_set_config is declared directly (signature per Mono's
// embedding docs and upstream mono/metadata/domain.h; the symbol is
// exported by libmonosgen-2.0 and resolved via dlsym like the rest).
extern "C" void mono_domain_set_config(MonoDomain* domain, const char* base_dir,
                                       const char* config_file_name);

namespace {

#define MONO_FN(name) decltype(&name) p_##name = nullptr
struct MonoApi {
  MONO_FN(mono_config_parse);
  MONO_FN(mono_set_dirs);
  MONO_FN(mono_set_assemblies_path);
  MONO_FN(mono_jit_parse_options);
  MONO_FN(mono_jit_init);
  MONO_FN(mono_jit_cleanup);
  MONO_FN(mono_domain_set_config);
  MONO_FN(mono_install_assembly_load_hook);
  MONO_FN(mono_install_assembly_preload_hook);
  MONO_FN(mono_assembly_open);
  MONO_FN(mono_assembly_name_get_name);
  MONO_FN(mono_domain_assembly_open);
  MONO_FN(mono_assembly_get_image);
  MONO_FN(mono_jit_exec);
  MONO_FN(mono_dllmap_insert);
  MONO_FN(mono_add_internal_call);
};
#undef MONO_FN

MonoApi g_mono;
void* g_libmono = nullptr;

// dllmaps for the assembly-load hook (set for the duration of one run;
// Mono has no hook uninstall, and one run per process is the contract).
const trt_mono_dllmap* g_hook_dllmaps = nullptr;
int g_hook_dllmap_count = 0;

void assembly_load_hook(MonoAssembly* assembly, void* user_data) {
  (void)user_data;
  if (!g_hook_dllmaps || g_hook_dllmap_count <= 0) return;
  MonoImage* image = g_mono.p_mono_assembly_get_image(assembly);
  if (!image) return;
  // Insert BEFORE any P/Invoke in this image can resolve: the hook fires
  // at load time, and P/Invoke targets bind lazily on first call.
  for (int i = 0; i < g_hook_dllmap_count; ++i) {
    g_mono.p_mono_dllmap_insert(image, g_hook_dllmaps[i].module, nullptr,
                                g_hook_dllmaps[i].target, nullptr);
  }
}

MonoAssembly* mod_assembly_preload_linux(MonoAssemblyName* aname,
                                         char** assemblies_path,
                                         void* user_data) {
  (void)assemblies_path;
  (void)user_data;
  static thread_local bool s_in_hook = false;
  if (s_in_hook || !aname) return nullptr;
  const char* nm = g_mono.p_mono_assembly_name_get_name(aname);
  if (!nm || !nm[0]) return nullptr;
  s_in_hook = true;
  MonoAssembly* res = nullptr;
  const bool has_ext = mono_has_module_ext(nm);
  for (const auto& dir : g_mono_mod_search_dirs) {
    for (int ei = 0; ei < (has_ext ? 1 : 2); ++ei) {
      const char* ext = has_ext ? "" : (ei == 0 ? ".dll" : ".exe");
      std::string cand = dir + "/" + nm + ext;
      if (mono_file_readable(cand)) {
        MonoImageOpenStatus st = MONO_IMAGE_OK;
        res = g_mono.p_mono_assembly_open(cand.c_str(), &st);
        if (res) {
          char line[512];
          std::snprintf(line, sizeof(line), "mono mod override: %s -> %s",
                        nm, cand.c_str());
          mono_log(line);
          s_in_hook = false;
          return res;
        }
      }
    }
  }
  // XNA/MonoGame/FNA alias remap: try the requested name first (a title's
  // own assembly beside the exe), then the FNA substitute name.
  const char* alias = managed_assembly_alias(nm);
  if (alias && !g_fna_assembly_dirs.empty()) {
    const char* wanted[2] = {nm, alias};
    for (int wi = 0; wi < 2 && !res; ++wi) {
      for (const auto& dir : g_fna_assembly_dirs) {
        for (int ei = 0; ei < (has_ext ? 1 : 2) && !res; ++ei) {
          const char* ext = has_ext ? "" : (ei == 0 ? ".dll" : ".exe");
          std::string cand = dir + "/" + wanted[wi] + ext;
          if (!mono_file_readable(cand)) continue;
          MonoImageOpenStatus st = MONO_IMAGE_OK;
          res = g_mono.p_mono_assembly_open(cand.c_str(), &st);
          if (res) {
            char line[512];
            std::snprintf(line, sizeof(line), "mono fna remap: %s -> %s",
                          nm, cand.c_str());
            mono_log(line);
            break;
          }
        }
      }
    }
  }
  s_in_hook = false;
  return res;
}

bool load_libmono(const char* explicit_path, char* detail, size_t detail_cap) {
  const char* candidates[4];
  int n = 0;
  if (explicit_path && explicit_path[0]) candidates[n++] = explicit_path;
  candidates[n++] = "libmono-2.0.so.1";
  candidates[n++] = "libmonosgen-2.0.so.1";
  candidates[n++] = "libmonoboehm-2.0.so.1";
  const char* last_err = "";
  for (int i = 0; i < n; ++i) {
    g_libmono = dlopen(candidates[i], RTLD_NOW | RTLD_GLOBAL);
    if (g_libmono) {
      char line[512];
      std::snprintf(line, sizeof(line), "libmono loaded: %s", candidates[i]);
      mono_log(line);
      return true;
    }
    const char* e = dlerror();
    if (e) last_err = e;
  }
  std::snprintf(detail, detail_cap, "dlopen libmono failed: %s", last_err);
  return false;
}

#define RESOLVE(api, name)                                                    \
  do {                                                                        \
    api.p_##name = reinterpret_cast<decltype(&name)>(dlsym(g_libmono, #name)); \
    if (!api.p_##name) {                                                      \
      std::snprintf(detail, detail_cap, "libmono lacks symbol %s", #name);    \
      return false;                                                           \
    }                                                                         \
  } while (0)

bool resolve_api(char* detail, size_t detail_cap) {
  MonoApi& api = g_mono;
  RESOLVE(api, mono_config_parse);
  RESOLVE(api, mono_set_dirs);
  RESOLVE(api, mono_set_assemblies_path);
  RESOLVE(api, mono_jit_parse_options);
  RESOLVE(api, mono_jit_init);
  RESOLVE(api, mono_jit_cleanup);
  RESOLVE(api, mono_domain_set_config);
  RESOLVE(api, mono_install_assembly_load_hook);
  RESOLVE(api, mono_install_assembly_preload_hook);
  RESOLVE(api, mono_assembly_open);
  RESOLVE(api, mono_assembly_name_get_name);
  RESOLVE(api, mono_domain_assembly_open);
  RESOLVE(api, mono_assembly_get_image);
  RESOLVE(api, mono_jit_exec);
  RESOLVE(api, mono_dllmap_insert);
  RESOLVE(api, mono_add_internal_call);
  return true;
}
#undef RESOLVE

}  // namespace

extern "C" int trt_mono_run(const trt_mono_config* cfg,
                            const char* const* args, int nargs,
                            int* exit_code_out) {
  g_last_error[0] = 0;
  if (exit_code_out) *exit_code_out = 0;
  if (!cfg || !cfg->exe_path || !cfg->exe_path[0])
    return fail("trt_mono_run: no exe_path");
  if (cfg->log) g_log = cfg->log;

  // FNA platform selection: applied as env vars before Main runs (the
  // FNA dispatch reads them in its static constructor). An unknown
  // value fails the run: silently running the wrong backend would
  // present a headless game as working.
  if (cfg->fna_platform && cfg->fna_platform[0]) {
    if (std::strcmp(cfg->fna_platform, "tiramisu") == 0) {
      ::setenv("TIRAMISU_FNA_PLATFORM", "1", 1);
      ::setenv("FNA_PLATFORM_BACKEND", "TIRAMISU", 1);
      mono_log("fna platform: tiramisu (host surface + host input)");
    } else if (std::strcmp(cfg->fna_platform, "sdl2") == 0) {
      ::unsetenv("TIRAMISU_FNA_PLATFORM");
      ::setenv("FNA_PLATFORM_BACKEND", "SDL2", 1);
      mono_log("fna platform: sdl2");
    } else {
      char detail[512];
      std::snprintf(detail, sizeof(detail),
                    "unknown fna_platform \"%s\" (want \"tiramisu\" or "
                    "\"sdl2\")",
                    cfg->fna_platform);
      return fail(detail);
    }
  }

  char detail[512];
  if (!load_libmono(cfg->libmono_path, detail, sizeof(detail)))
    return fail(detail);
  if (!resolve_api(detail, sizeof(detail))) return fail(detail);
  MonoApi& api = g_mono;

  // Machine config first (system dllmaps for the framework assemblies),
  // then dirs, then the assembly search path.
  api.p_mono_config_parse(nullptr);
  api.p_mono_set_dirs(cfg->framework_dir ? cfg->framework_dir : "/usr/lib",
                      cfg->config_dir ? cfg->config_dir : "/etc");
  // Offline callers (build-test's Celeste gate) pass third_party/fna/out
  // explicitly; the console host goes through the _WIN32 path above.
  {
    std::string combined_asm_path;
    build_mono_mod_search_dirs(cfg, &combined_asm_path, ':');
    if (cfg->assemblies_path && cfg->assemblies_path[0]) {
      if (!combined_asm_path.empty()) combined_asm_path.push_back(':');
      combined_asm_path += cfg->assemblies_path;
    }
    if (!combined_asm_path.empty()) {
      api.p_mono_set_assemblies_path(combined_asm_path.c_str());
    }
    build_fna_search_dirs(cfg->exe_path,
                          cfg->assemblies_path ? cfg->assemblies_path : "", ':',
                          '/');
  }

  // Interpreter mode (no JIT) must be selected before mono_jit_init.
  // JIT is the default: it is what the Path B spike proved.
  if (cfg->interpreter) {
    char* opt_argv[2] = {(char*)"tiramisu-mono", (char*)"--interpreter"};
    api.p_mono_jit_parse_options(2, opt_argv);
    mono_log("mode: interpreter (no JIT)");
  } else {
    mono_log("mode: JIT");
  }

  // Install the dllmap hook BEFORE opening any assembly so every image —
  // the exe, its managed DLLs, lazily-loaded assemblies — gets the maps.
  g_hook_dllmaps = cfg->dllmaps;
  g_hook_dllmap_count = cfg->dllmap_count;
  api.p_mono_install_assembly_load_hook(assembly_load_hook, nullptr);
  api.p_mono_install_assembly_preload_hook(mod_assembly_preload_linux, nullptr);

  {
    char line[700];
    std::snprintf(line, sizeof(line), "opening %s", cfg->exe_path);
    mono_log(line);
  }
  MonoDomain* domain = api.p_mono_jit_init(
      cfg->domain_name ? cfg->domain_name : "tiramisu-mono");
  if (!domain) return fail("mono_jit_init returned NULL");

  // Register the Tiramisu backend's native internal calls now, before
  // any managed code runs: the FNA static constructor (inside Main)
  // may select the Tiramisu backend, and its ProgramInit pings the
  // bridge. Registered unconditionally — the bindings are inert unless
  // managed code calls them, so the SDL2 path is unaffected.
  trt_fna_register_internal_calls(
      (trt_fna_add_internal_call_fn)api.p_mono_add_internal_call);
  mono_log("fna platform: native internal calls registered");

  // Set the AppDomain base directory to the game's directory and apply
  // the game's .config file if it has one (Celeste.exe.config pins the
  // v4.0/.NET 4.5 runtime). Must happen before the main assembly is
  // opened. Without this, BaseDirectory is the process cwd and content
  // loads look in the wrong place (TitleContainer is BaseDirectory-
  // relative); the mono CLI does exactly this in its startup path.
  {
    const char* slash = std::strrchr(cfg->exe_path, '/');
    char game_dir[1024];
    if (!slash) {
      std::snprintf(game_dir, sizeof(game_dir), ".");
    } else if (slash == cfg->exe_path) {
      std::snprintf(game_dir, sizeof(game_dir), "/");
    } else {
      const size_t len = (size_t)(slash - cfg->exe_path);
      if (len >= sizeof(game_dir))
        return fail("exe_path directory too long");
      std::memcpy(game_dir, cfg->exe_path, len);
      game_dir[len] = 0;
    }
    char config_path[1120];
    std::snprintf(config_path, sizeof(config_path), "%s.config", cfg->exe_path);
    // Always pass the .config path, like the mono CLI: this Mono
    // build's mono_domain_set_config strlen()s it unconditionally, so
    // NULL segfaults (found by the FNA probe, which ships no .config;
    // Celeste.exe.config exists, so the Celeste path never hit it).
    // Mono ignores a missing file.
    #ifdef _WIN32
    const bool has_config = (::_access(config_path, 0) == 0);
#else
    const bool has_config = (::access(config_path, F_OK) == 0);
#endif
    api.p_mono_domain_set_config(domain, game_dir, config_path);
    // Publish the game dir for the dllmap bridges: the Steam door reads
    // steam_appid.txt from $TIRAMISU_GAME_DIR at Init (the way the real
    // Steam client finds the AppID).
    ::setenv("TIRAMISU_GAME_DIR", game_dir, 1);
    // Resolve and publish the AppID (SteamAppId/SteamGameId/steam_appid.txt)
    // before Main runs: a title that reads the environment during its own
    // static init must already see it, exactly as the Steam client provides.
    trt_steam_resolve_appid();
    char line[1200];
    std::snprintf(line, sizeof(line), "domain base dir: %s%s", game_dir,
                  has_config ? " (exe .config applied)" : "");
    mono_log(line);
  }

  if (cfg->preloader_assembly && cfg->preloader_assembly[0] &&
      mono_file_readable(cfg->preloader_assembly)) {
    ::setenv("DOORSTOP_ENABLED", "TRUE", 1);
    ::setenv("DOORSTOP_PROCESS_PATH", cfg->exe_path, 1);
    ::setenv("DOORSTOP_INVOKE_DLL_PATH", cfg->preloader_assembly, 1);
    MonoAssembly* pre = api.p_mono_domain_assembly_open(domain, cfg->preloader_assembly);
    if (pre) {
      char line[768];
      std::snprintf(line, sizeof(line), "mono mod preloader loaded: %s",
                    cfg->preloader_assembly);
      mono_log(line);
      char* pre_argv[1] = {const_cast<char*>(cfg->exe_path)};
      api.p_mono_jit_exec(domain, pre, 1, pre_argv);
    } else {
      mono_log("mono mod preloader failed to open (continuing to main assembly)");
    }
  }

  MonoAssembly* assembly =
      api.p_mono_domain_assembly_open(domain, cfg->exe_path);
  if (!assembly) {
    std::snprintf(detail, sizeof(detail),
                  "mono_domain_assembly_open failed for %s", cfg->exe_path);
    return fail(detail);
  }
  trt_trace("TRACE assembly open ok");

  // Enter Main via mono_jit_exec — the same entry the mono CLI uses. It
  // sets the entry assembly (so Assembly.GetEntryAssembly() works —
  // Celeste's Engine static constructor dereferences it) and invokes
  // Main with argv[1..] as its string[] args; argv[0] is the exe path.
  // It returns the game's exit code, or -1 when Main is missing or an
  // unhandled managed exception escapes (the exception + managed stack
  // trace are printed to stderr by the runtime itself). A game whose
  // Main legitimately returns -1 would be misreported as a failure;
  // Celeste's Main is void, so -1 is unambiguous here.
  mono_log("invoking managed Main");
  std::vector<char*> exec_argv;
  exec_argv.reserve((size_t)(nargs > 0 ? nargs : 0) + 1);
  exec_argv.push_back(const_cast<char*>(cfg->exe_path));
  for (int i = 0; i < nargs; ++i)
    exec_argv.push_back(const_cast<char*>(args[i] ? args[i] : ""));
  const int exec_rc = api.p_mono_jit_exec(
      domain, assembly, (int)exec_argv.size(), exec_argv.data());
  if (exec_rc == -1)
    return fail("mono_jit_exec failed: no Main or unhandled managed "
                "exception (see stderr)");
  if (exit_code_out) *exit_code_out = exec_rc;
  {
    char line[96];
    std::snprintf(line, sizeof(line), "managed Main returned (exit code %d)",
                  exec_rc);
    mono_log(line);
  }
  api.p_mono_jit_cleanup(domain);
  return TRT_OK;
}

#endif  // _WIN32
