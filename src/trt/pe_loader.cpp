// tiramisu/src/trt/pe_loader.cpp
// Tiramisu Runtime PE32/PE64 loader core. Wine-style in-process mapping:
//   validate -> alloc -> headers+sections -> relocate -> bind imports -> TLS
// Zero RWX: everything maps RW; trt_seal_image() flips code to RX.
// Bounds-checked throughout: a malformed PE must fail with a named error,
// never crash the host process (the host IS the console app).
// M7 Phase 1: PE32 (32-bit) images map through trt_map_pe32 — same stages,
// 4-byte thunks, HIGHLOW relocations against a GUEST-VA base, trap-address
// import binding. LOAD-ONLY: nothing 32-bit executes (no x86 engine until
// Phase 2); the entry point and TLS callbacks are collected, never called.
#include "trt.h"
#include "apiset.h"
#include "thunk.h"
#include "pe32_crt_intrinsics.h"
#include "pe32_legacy.h"
#include "pe32_vc10_exception.h"
#include "dynamic_api.h"
#include "images.h"
#include "delay_load.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#  include <intrin.h>
#else
#  include <pthread.h>
#endif
#include <atomic>
#include <deque>
#include <mutex>
#include <vector>
#include <string>
#include <algorithm>
#include <fstream>

// 5 GB memory-budget governor (bridge_membudget.cpp): a mapped PE image is
// SizeOfImage bytes of real committed memory — charge it (commit + VA) at
// map time, discharge at unmap / load failure.
extern "C" int trt_mem_budget_charge_commit(u64 bytes);
extern "C" void trt_mem_budget_discharge_commit(u64 bytes);
extern "C" int trt_mem_budget_charge_va(u64 bytes);
extern "C" void trt_mem_budget_discharge_va(u64 bytes);

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
extern "C" void __asan_unpoison_memory_region(const volatile void*, size_t)
    __attribute__((weak));
static const auto asan_unpoison = __asan_unpoison_memory_region;
#  endif
#endif

namespace {

u16 rd16(const u8* p) { u16 v; memcpy(&v, p, 2); return v; }
u32 rd32(const u8* p) { u32 v; memcpy(&v, p, 4); return v; }
u64 rd64(const u8* p) { u64 v; memcpy(&v, p, 8); return v; }

void logf_be(const trt_backend* be, const char* msg) {
  if (be && be->log) be->log(msg);
}

// ---------------------------------------------------------------------------
// Per-thread guest TEB + dynamic .tls template instantiation:
// Guest code reads:
//   gs:[0x08] StackBase, gs:[0x10] StackLimit (MSVC stack checks),
//   gs:[0x30] Self pointer,
//   gs:[0x58] ThreadLocalStoragePointer -> thread's own array[index] -> block.
// Each mapped PE with a TLS directory registers a template (raw bytes +
// zero-fill size). Every OS thread materializes its own independent copy of
// every module's TLS block via epoch checking before entering guest code.
// ---------------------------------------------------------------------------
#define TRT_TEB_SIZE 0x4000u          // shared PEB/fallback storage
#define TRT_TEB_TLS_ARRAY_OFF 0x600u

#if defined(_WIN32)
// Leave the native loader's static TLS indices below the guest's range.
constexpr u32 k_guest_tls_first_index = 1024;
extern "C" unsigned long _tls_index;
#else
constexpr u32 k_guest_tls_first_index = 0;
#endif

struct tls_template {
  u32 index = 0;
  std::vector<u8> raw;
  size_t total_size = 0;
};

} // namespace

static std::mutex g_teb_mu;
static u8* g_guest_teb = nullptr;
static u32 g_guest_tls_next = k_guest_tls_first_index;
static std::atomic<u32> g_tls_epoch{1};
static std::vector<tls_template> g_tls_templates;
static std::vector<u32> g_revoked_tls_templates;

struct ThreadTlsState {
  size_t revoked_templates_seen = 0;
  alignas(16) u8 teb[0x2000]{};
  void** slots = nullptr;
  size_t cap = 0;
  std::vector<void**> retired_arrays;
  u32 epoch = 0;
  bool teb_inited = false;
  ~ThreadTlsState() {
    if (slots) {
      for (size_t i = k_guest_tls_first_index; i < cap; ++i) {
        free(slots[i]);
      }
      free(slots);
      slots = nullptr;
    }
    for (void** old : retired_arrays) free(old);
    void** exp = *(void***)(teb + 0x1780);
    if (exp) free(exp);
  }
};

static thread_local ThreadTlsState t_tls_state;

static void fill_teb_stack(u8* teb) {
  // NT_TIB offsets: gs:[0x08] = StackBase (high), gs:[0x10] = StackLimit (low, 4K-aligned).
  u64 stack_lim = ((u64)(uintptr_t)teb - 0x100000) & ~0xFFFULL;
  u64 stack_base = (u64)(uintptr_t)teb & ~0xFFFULL;
#if !defined(_WIN32)
  pthread_attr_t attr;
  void* sb = nullptr;
  size_t ss = 0;
  if (pthread_getattr_np(pthread_self(), &attr) == 0) {
    if (pthread_attr_getstack(&attr, &sb, &ss) == 0 && sb && ss) {
      stack_lim = ((u64)(uintptr_t)sb + 0xFFFULL) & ~0xFFFULL;
      stack_base = (((u64)(uintptr_t)sb + (u64)ss)) & ~0xFFFULL;
    }
    pthread_attr_destroy(&attr);
  }
#endif
  *(u64*)(teb + 0x08) = stack_base;  // StackBase  (high addr)
  *(u64*)(teb + 0x10) = stack_lim;   // StackLimit (low addr)
}

extern "C" u32 TRT_STDCALL trt_GetCurrentThreadId(void);

static u8* ensure_shared_teb() {
  std::lock_guard<std::mutex> lk(g_teb_mu);
  if (!g_guest_teb) {
    u8* teb = (u8*)calloc(1, TRT_TEB_SIZE);
    if (!teb) return nullptr;
    void** tls_array = (void**)(teb + TRT_TEB_TLS_ARRAY_OFF);
    fill_teb_stack(teb);
    // gs:[0x60] = PEB pointer (guest CRT reads it: gs:0x60 -> PEB+0x20
    // NumberOfProcessors etc.). Build a minimal PEB right after the TEB.
    u8* peb = teb + 0x2000;
    *(u64*)(teb + 0x60) = (u64)(uintptr_t)peb;
    static u8* s_pp;
    if (!s_pp) s_pp = (u8*)calloc(1, 0x400);
    *(u64*)(peb + 0x20) = (u64)(uintptr_t)s_pp;
    *(u64*)(peb + 0x28) = 0;
    *(u32*)(peb + 0xB8) = 8;                    // NumberOfProcessors
    *(u64*)(teb + 0x30) = (u64)(uintptr_t)teb;  // Self
    *(u64*)(teb + 0x40) = 0x1000;               // ClientId.UniqueProcess
    *(u64*)(teb + 0x48) = (u64)trt_GetCurrentThreadId();  // ClientId.UniqueThread
    *(void**)(teb + 0x58) = (void*)tls_array;
    g_guest_teb = teb;
  }
  return g_guest_teb;
}

static void sync_thread_tls_state() {
  ThreadTlsState& ts = t_tls_state;
  const u32 cur_epoch = g_tls_epoch.load(std::memory_order_acquire);
  if (ts.teb_inited && ts.epoch == cur_epoch && ts.slots != nullptr) return;

  u8* shared = ensure_shared_teb();
  if (!shared) return;

  if (!ts.teb_inited) {
    memset(ts.teb, 0, sizeof(ts.teb));
    fill_teb_stack(ts.teb);
    *(u64*)(ts.teb + 0x30) = (u64)(uintptr_t)ts.teb;  // Self
    *(u64*)(ts.teb + 0x40) = 0x1000;                  // ClientId.UniqueProcess
    *(u64*)(ts.teb + 0x48) = (u64)trt_GetCurrentThreadId();  // ClientId.UniqueThread
    *(u64*)(ts.teb + 0x60) = (u64)(uintptr_t)(shared + 0x2000);  // PEB
    ts.teb_inited = true;
  }

  std::lock_guard<std::mutex> lk(g_teb_mu);
  const size_t needed = (size_t)g_guest_tls_next;
  size_t target_cap = ts.cap ? ts.cap : 512;
  while (target_cap < needed) target_cap *= 2;
  if (!ts.slots || target_cap > ts.cap) {
    void** next = (void**)calloc(target_cap, sizeof(void*));
    if (!next) return;
    if (ts.slots) {
      memcpy(next, ts.slots, ts.cap * sizeof(void*));
      ts.retired_arrays.push_back(ts.slots);
    }
    ts.slots = next;
    ts.cap = target_cap;
  }

  for (; ts.revoked_templates_seen < g_revoked_tls_templates.size();
       ++ts.revoked_templates_seen) {
    const u32 index = g_revoked_tls_templates[ts.revoked_templates_seen];
    if (index < ts.cap) {
      free(ts.slots[index]);
      ts.slots[index] = nullptr;
    }
  }

  for (const tls_template& tpl : g_tls_templates) {
    if (tpl.index < ts.cap && ts.slots[tpl.index] == nullptr) {
      const size_t alloc_sz = tpl.total_size ? tpl.total_size : 1;
      u8* block = (u8*)malloc(alloc_sz);
      if (!block) continue;
      if (!tpl.raw.empty()) memcpy(block, tpl.raw.data(), tpl.raw.size());
      if (alloc_sz > tpl.raw.size()) {
        memset(block + tpl.raw.size(), 0, alloc_sz - tpl.raw.size());
      }
      ts.slots[tpl.index] = block;
    }
  }

  *(void**)(ts.teb + 0x58) = (void*)ts.slots;
  ts.epoch = g_tls_epoch.load(std::memory_order_relaxed);
}

int trt_guest_tls_register(const u8* raw, size_t raw_size, size_t total_size,
                           u32* out_index) {
  if (!out_index) return -1;
  {
    std::lock_guard<std::mutex> lk(g_teb_mu);
    const u32 idx = g_guest_tls_next++;
    tls_template tpl;
    tpl.index = idx;
    tpl.total_size = total_size ? total_size : (raw_size ? raw_size : 1);
    if (raw && raw_size > 0) {
      tpl.raw.assign(raw, raw + raw_size);
    }
    g_tls_templates.push_back(std::move(tpl));
    g_tls_epoch.fetch_add(1, std::memory_order_release);
    *out_index = idx;
  }
  sync_thread_tls_state();
  return 0;
}

static void unregister_image_tls(u32 slot) {
  if (!slot) return;
  const u32 index = slot - 1;
  {
    std::lock_guard<std::mutex> lk(g_teb_mu);
    for (auto it = g_tls_templates.begin(); it != g_tls_templates.end(); ++it) {
      if (it->index != index) continue;
      g_revoked_tls_templates.push_back(index);
      g_tls_templates.erase(it);
      g_tls_epoch.fetch_add(1, std::memory_order_release);
      break;
    }
  }
  sync_thread_tls_state();
}

void trt_guest_tls_sync_thread(void) {
  sync_thread_tls_state();
}

void** trt_guest_tls_array(void) {
  sync_thread_tls_state();
  return t_tls_state.slots;
}

#if defined(_WIN32)
static void bind_native_module_tls(HMODULE module, void** native, void** guest) {
  if (!module) return;
  // The platform supplies mapped module handles. A module can still unload
  // between enumeration and this read, so guard the borrowed pointers.
  __try {
    const auto* base = reinterpret_cast<const u8*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_TLS) return;
    const auto& entry = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
    if (!entry.VirtualAddress || entry.Size < sizeof(IMAGE_TLS_DIRECTORY64)) return;
    const auto* tls = reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(base + entry.VirtualAddress);
    if (!tls->AddressOfIndex) return;
    const DWORD index = *reinterpret_cast<const DWORD*>(tls->AddressOfIndex);
    if (index < k_guest_tls_first_index) guest[index] = native[index];
  } __except (EXCEPTION_EXECUTE_HANDLER) {}
}

// Walk PEB->Ldr->InMemoryOrderModuleList to find every loaded native DLL
// (including Xbox AMD UMD drivers, ucrtbase, d3d11, dxgi, combase, etc.)
// even inside UWP AppContainer where K32EnumProcessModules is unavailable.
static void bind_peb_native_tls(void** native, void** guest) {
  __try {
    const u64 peb = __readgsqword(0x60);
    if (!peb) return;
    const u64 ldr = *reinterpret_cast<const u64*>(peb + 0x18);
    if (!ldr) return;
    const u64 list_head = ldr + 0x20;  // InMemoryOrderModuleList
    u64 cur = *reinterpret_cast<const u64*>(list_head);
    for (int guard = 0; cur && cur != list_head && guard < 512; ++guard) {
      // InMemoryOrderLinks is at +0x10 inside LDR_DATA_TABLE_ENTRY;
      // DllBase is at +0x30 (so +0x20 from InMemoryOrderLinks).
      const u64 dll_base = *reinterpret_cast<const u64*>(cur + 0x20);
      if (dll_base) {
        bind_native_module_tls(reinterpret_cast<HMODULE>(dll_base), native, guest);
      }
      cur = *reinterpret_cast<const u64*>(cur);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
#endif

void trt_guest_tls_bind_host_slots(void** native, void** guest) {
#if defined(_WIN32)
  if (!native || !guest || native == guest) return;
  const u32 index = (u32)_tls_index;
  if (index < k_guest_tls_first_index) guest[index] = native[index];

  bind_peb_native_tls(native, guest);

  using enum_modules = BOOL (WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD);
  static const auto modules = reinterpret_cast<enum_modules>(
      GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32EnumProcessModules"));
  HMODULE loaded[256];
  DWORD bytes = 0;
  if (modules && modules(GetCurrentProcess(), loaded, sizeof(loaded), &bytes)) {
    const size_t count = bytes < sizeof(loaded) ? bytes / sizeof(HMODULE)
                                               : sizeof(loaded) / sizeof(HMODULE);
    for (size_t i = 0; i < count; ++i) bind_native_module_tls(loaded[i], native, guest);
  }

  // 3. Fallback explicit list of system modules
  const wchar_t* const fallback_modules[] = {
      L"newbe_xs.DLL", L"newbe.dll", L"newbe_xs_d.dll",
      L"ntdll.dll", L"kernel32.dll", L"kernelbase.dll",
      L"msvcp140.dll", L"vcruntime140.dll", L"ucrtbase.dll",
      L"d3d11.dll", L"d3d11on12.dll", L"d3d12.dll", L"D3D12Core.dll",
      L"dxgi.dll", L"d3dcompiler_47.dll", L"winrtbase.dll", L"combase.dll"};
  for (const auto* name : fallback_modules)
    bind_native_module_tls(GetModuleHandleW(name), native, guest);
#else
  (void)native;
  (void)guest;
#endif
}

void* trt_guest_teb_acquire(u32* out_index) {
  u8* shared = ensure_shared_teb();
  if (!shared) return nullptr;
  if (out_index) {
    if (trt_guest_tls_register(nullptr, 0, 0, out_index) != 0) return nullptr;
    return shared;
  }
  sync_thread_tls_state();
  return t_tls_state.teb;
}

// ---------------------------------------------------------------------------
// M7 Phase 1: 32-bit guest address space + import trap registry.
//
// A 32-bit guest lives in its own 4 GB VA space: its preferred ImageBase
// (0x400000, 0x10000000, ...) is a GUEST address, not a host address. The
// host mapping can sit anywhere (be->alloc picks); the guest base is
// tracked separately so relocations and IAT guest-VAs are computed against
// the address the EMULATOR will use (Phase 2), not the host pointer.
// Guest images live below 0x70000000 (well under the 2 GB user-space split
// and far from the 0xF0000000 trap range). The extent table also answers
// host-pointer -> guest-VA translation for sibling-DLL export binding.
// ---------------------------------------------------------------------------
struct pe32_guest_extent {
  u8* host_base;   // host mapping (nullptr = free slot)
  u64 host_size;
  u32 guest_base;  // guest-VA base
};
static pe32_guest_extent g_pe32_extents[1024];
static int g_pe32_extent_count = 0;
static std::mutex g_pe32_mu;

#define TRT_PE32_GUEST_ALIGN 0x10000u   // 64 KiB allocation granularity
#define TRT_PE32_GUEST_FLOOR 0x10000000u  // bump-alloc scan starts here
#define TRT_PE32_GUEST_CEIL  0x70000000u

static bool pe32_guest_overlaps(u32 base, u64 size) {
  const u64 end = (u64)base + size;
  for (int i = 0; i < g_pe32_extent_count; ++i) {
    if (!g_pe32_extents[i].host_base) continue;
    const u64 b = g_pe32_extents[i].guest_base;
    const u64 e = b + g_pe32_extents[i].host_size;
    if ((u64)base < e && b < end) return true;
  }
  return false;
}

extern "C" u32 trt_pe32_image_overlap_end(u32 base, u32 size) {
  if (!size) return 0;
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  const u64 end = (u64)base + size;
  u32 overlap_end = 0;
  for (int i = 0; i < g_pe32_extent_count; ++i) {
    const auto& extent = g_pe32_extents[i];
    if (!extent.host_base) continue;
    const u32 extent_end = extent.guest_base + (u32)extent.host_size;
    if (base < extent_end && extent.guest_base < end && extent_end > overlap_end)
      overlap_end = extent_end;
  }
  return overlap_end;
}

// Reserve a guest-VA range for a new PE32 image: preferred base first,
// else the lowest free 64 KiB-aligned slot at/above the floor. Records the
// (host, guest) pair for host->guest translation. Returns 0 on success.
static int pe32_guest_reserve(u8* host_base, u64 size, u32 preferred,
                              u32* out_guest_base) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  const u64 span =
      (size + TRT_PE32_GUEST_ALIGN - 1) & ~(u64)(TRT_PE32_GUEST_ALIGN - 1);
  u32 chosen = 0;
  if (preferred && (u64)preferred + span <= TRT_PE32_GUEST_CEIL &&
      !pe32_guest_overlaps(preferred, span)) {
    chosen = preferred;
  } else {
    for (u64 cand = TRT_PE32_GUEST_FLOOR;
         cand + span <= TRT_PE32_GUEST_CEIL;
         cand += TRT_PE32_GUEST_ALIGN) {
      if (!pe32_guest_overlaps((u32)cand, span)) {
        chosen = (u32)cand;
        break;
      }
    }
    if (!chosen) return -1;
  }
  int slot = -1;
  for (int i = 0; i < g_pe32_extent_count; ++i)
    if (!g_pe32_extents[i].host_base) {
      slot = i;
      break;
    }
  if (slot < 0) {
    if (g_pe32_extent_count >= 1024) return -1;
    slot = g_pe32_extent_count++;
  }
  g_pe32_extents[slot].host_base = host_base;
  g_pe32_extents[slot].host_size = size;
  g_pe32_extents[slot].guest_base = chosen;
  *out_guest_base = chosen;
  return 0;
}

static void pe32_guest_release_by_host(u8* host_base) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  for (int i = 0; i < g_pe32_extent_count; ++i)
    if (g_pe32_extents[i].host_base == host_base) {
      g_pe32_extents[i].host_base = nullptr;
      g_pe32_extents[i].host_size = 0;
      g_pe32_extents[i].guest_base = 0;
    }
}

// Translate a host pointer inside a mapped PE32 image to its guest VA.
// Returns 1 on success, 0 when the pointer is not inside any PE32 image.
static int pe32_guest_va_for_host(const void* p, u32* out_va) {
  const uintptr_t hp = (uintptr_t)p;
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  for (int i = 0; i < g_pe32_extent_count; ++i) {
    if (!g_pe32_extents[i].host_base) continue;
    const uintptr_t b = (uintptr_t)g_pe32_extents[i].host_base;
    const uintptr_t e = b + g_pe32_extents[i].host_size;
    if (hp >= b && hp < e) {
      *out_va = g_pe32_extents[i].guest_base + (u32)(hp - b);
      return 1;
    }
  }
  return 0;
}

// Translate a guest VA inside a mapped PE32 image to its host pointer.
// Returns nullptr when the VA is not inside any PE32 image.
extern "C" void* trt_pe32_guest_to_host(u32 guest_va) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  for (int i = 0; i < g_pe32_extent_count; ++i) {
    if (!g_pe32_extents[i].host_base) continue;
    const u32 b = g_pe32_extents[i].guest_base;
    const u64 e = (u64)b + g_pe32_extents[i].host_size;
    if (guest_va >= b && (u64)guest_va < e)
      return g_pe32_extents[i].host_base + (guest_va - b);
  }
  return nullptr;
}

extern "C" void trt_pe32_guest_reset(void) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  for (int i = 0; i < g_pe32_extent_count; ++i) {
    g_pe32_extents[i].host_base = nullptr;
    g_pe32_extents[i].host_size = 0;
    g_pe32_extents[i].guest_base = 0;
  }
  g_pe32_extent_count = 0;
}

// ---------------------------------------------------------------------------
// M7 Phase 1: 32-bit import trap registry.
// One entry per unique bound module!symbol (deduped, case-insensitive
// module). Trap N lives at TRT_PE32_TRAP_BASE + 4*N. The registry is
// process-global and never reset (like the TLS templates): trap addresses
// recorded in already-mapped IATs stay valid for the process lifetime.
// A delay-import binding starts with host_fn == nullptr (unresolved at
// load); a later static bind of the same symbol upgrades it.
// ---------------------------------------------------------------------------
struct pe32_trap_binding {
  char module[64];
  char symbol[128];  // "" when by ordinal
  u16 ordinal;       // 0 when by name
  u32 trap_va;
  void* host_fn;     // the 64-bit bridge address (Phase 2 dispatcher input)
  int is_delay;      // 1 = delay-import binding (armed unresolved at load,
                     // resolved on first dispatch; see delay_load.h)
  trt_resolver rs;   // resolver captured at arm time (delay traps only)
};
// Import display name for logs and error details: the symbol name, or
// "#<ordinal>" for ordinal imports. Telemetry harvests these strings
// verbatim into missing_imports, so an ordinal import must carry its
// number - a bare "#ordinal" made the oledlg pattern undiagnosable
// (telemetry 2026-12-06).
static const char* pe_sym_display(const char* sym_name, u16 ordinal,
                                  char* buf, size_t bufsz) {
  if (sym_name) return sym_name;
  snprintf(buf, bufsz, "#%u", (unsigned)ordinal);
  return buf;
}

// e127log: a static-import bind miss (resolver returned NULL; the slot is
// about to get a synthesized honest-fail thunk, a PE32 guarded marker, or
// the load hard-fails) was visible only in missing_imports/log, never in
// the exit ring -- so a guest that bound stubs at load and exited 127
// internally showed an empty ring. Record "import:<leaf>!<sym>" (leaf
// only: import names can carry paths; entry under the 96-char ingest cap).
static void record_import_miss(const char* mod_name, const char* sym_name,
                               u16 ordinal) {
  const char* leaf = mod_name ? mod_name : "?";
  for (const char* q = leaf; *q; ++q)
    if (*q == '/' || *q == '\\') leaf = q + 1;
  char symbuf[16];
  char entry[128];
  snprintf(entry, sizeof(entry), "import:%.48s!%.40s", leaf,
           pe_sym_display(sym_name, ordinal, symbuf, sizeof(symbuf)));
  trt_failed_gpa_record(entry);
}

static bool pe_cstr_in_image(const u8* base, u64 rva, u64 image_size,
                             size_t max_len) {
  if (rva >= image_size) return false;
  const u64 avail = image_size - rva;
  const size_t limit = avail < max_len ? (size_t)avail : max_len;
  return memchr(base + rva, 0, limit) != nullptr;
}

static std::vector<pe32_trap_binding> g_pe32_traps;
// Keep this marker in data. A zero-returning function can be identical to a
// valid bridge after the linker folds identical code in an optimized build.
extern "C" {
char trt_pe32_missing_import_marker;
char trt_pe32_intrinsic_marker;
}

static bool pe32_mod_ieq(const char* a, const char* b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a;
    ++b;
  }
  return *a == *b;
}

// The interpreter supplies these CRT exports with a guest-specific ABI.
extern "C" void* trt_pe32_crt_intrinsic(const char* module, const char* symbol) {
  if (!module) return nullptr;
  // Do not mix an already loaded guest CRT with the interpreter heap.
  if (trt_legacy_slots(module, symbol) >= 0)
    return trt_images_find(module) ? nullptr : &trt_pe32_intrinsic_marker;
  const bool vc10 = pe32_mod_ieq(module, "msvcr100.dll") || pe32_mod_ieq(module, "msvcr100");
  const bool is_msvcrt = pe32_mod_ieq(module, "msvcrt.dll") || pe32_mod_ieq(module, "msvcrt");
  if ((vc10 || is_msvcrt) && symbol &&
      (!strcmp(symbol, "_acmdln") || (is_msvcrt && (!strcmp(symbol, "_daylight") || !strcmp(symbol, "_timezone")))))
    return trt_images_find(module) ? nullptr : &trt_pe32_intrinsic_marker;
  if (vc10 && trt_pe32_find_vc10_exception(symbol)) return &trt_pe32_intrinsic_marker;
  if (is_msvcrt && trt_pe32_find_msvcrt_exception(symbol))
    return &trt_pe32_intrinsic_marker;
  if (trt_pe32_find_ci(symbol) &&
      (vc10 || is_msvcrt ||
       pe32_mod_ieq(module, "msvcr70.dll") || pe32_mod_ieq(module, "msvcr70") ||
       pe32_mod_ieq(module, "msvcr71.dll") || pe32_mod_ieq(module, "msvcr71") ||
       pe32_mod_ieq(module, "msvcr80.dll") || pe32_mod_ieq(module, "msvcr80") ||
       pe32_mod_ieq(module, "msvcr90.dll") || pe32_mod_ieq(module, "msvcr90") ||
       pe32_mod_ieq(module, "msvcr110.dll") || pe32_mod_ieq(module, "msvcr110") ||
       pe32_mod_ieq(module, "msvcr120.dll") || pe32_mod_ieq(module, "msvcr120")))
    return &trt_pe32_intrinsic_marker;
  return nullptr;
}

// Allocate (or reuse) the trap address for one bound import. Returns 0 on
// success, -1 when the trap table is full.
static int pe32_trap_alloc(const char* module, const char* symbol, u16 ordinal,
                           void* host_fn, int is_delay, u32* out_trap) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  for (auto& t : g_pe32_traps) {
    if (!pe32_mod_ieq(t.module, module)) continue;
    if (symbol && t.symbol[0] && strcmp(t.symbol, symbol) == 0) {
      if ((!t.host_fn || t.host_fn == &trt_pe32_missing_import_marker) && host_fn)
        t.host_fn = host_fn;
      *out_trap = t.trap_va;
      return 0;
    }
    if (!symbol && !t.symbol[0] && t.ordinal == ordinal) {
      if ((!t.host_fn || t.host_fn == &trt_pe32_missing_import_marker) && host_fn)
        t.host_fn = host_fn;
      *out_trap = t.trap_va;
      return 0;
    }
  }
  if (g_pe32_traps.size() >= TRT_PE32_TRAP_MAX) return -1;
  pe32_trap_binding t;
  memset(&t, 0, sizeof(t));
  snprintf(t.module, sizeof(t.module), "%s", module);
  if (symbol) snprintf(t.symbol, sizeof(t.symbol), "%s", symbol);
  t.ordinal = ordinal;
  t.trap_va = TRT_PE32_TRAP_BASE + 4u * (u32)g_pe32_traps.size();
  t.host_fn = host_fn;
  t.is_delay = is_delay;
  t.rs = {nullptr, nullptr};
  *out_trap = t.trap_va;
  g_pe32_traps.push_back(t);
  return 0;
}

// Arm a PE32 delay-import trap: unresolved at load (host_fn NULL), the
// resolver is captured for first-dispatch resolution. Reuses an existing
// trap for the same symbol; a host_fn bound by an earlier static import
// stays (that DLL is already loaded, laziness is moot for it).
static int pe32_trap_alloc_delay(const char* module, const char* symbol,
                                 u16 ordinal, const trt_resolver* rs,
                                 u32* out_trap) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  for (auto& t : g_pe32_traps) {
    if (!pe32_mod_ieq(t.module, module)) continue;
    const bool match = symbol ? (t.symbol[0] && strcmp(t.symbol, symbol) == 0)
                              : (!t.symbol[0] && t.ordinal == ordinal);
    if (!match) continue;
    t.is_delay = 1;
    if (rs) t.rs = *rs;
    *out_trap = t.trap_va;
    return 0;
  }
  if (g_pe32_traps.size() >= TRT_PE32_TRAP_MAX) return -1;
  pe32_trap_binding t;
  memset(&t, 0, sizeof(t));
  snprintf(t.module, sizeof(t.module), "%s", module);
  if (symbol) snprintf(t.symbol, sizeof(t.symbol), "%s", symbol);
  t.ordinal = ordinal;
  t.trap_va = TRT_PE32_TRAP_BASE + 4u * (u32)g_pe32_traps.size();
  t.host_fn = nullptr;
  t.is_delay = 1;
  t.rs = rs ? *rs : trt_resolver{nullptr, nullptr};
  *out_trap = t.trap_va;
  g_pe32_traps.push_back(t);
  return 0;
}

// Bind one resolved 32-bit import to its 4-byte IAT value:
//   - a host pointer inside a mapped PE32 image (a sibling DLL export)
//     becomes the export's GUEST VA (emulated code calls emulated code);
//   - anything else (a 64-bit bridge address) becomes a trap address from
//     the reserved range (Phase 2 dispatches it to the bridge).
// Returns 0 on success, -1 when the trap table is full.
static int pe32_bind_value(void* host_fn, const char* module,
                           const char* symbol, u16 ordinal, int is_delay,
                           u32* out_slot, int* out_is_trap) {
  u32 va = 0;
  if (host_fn && pe32_guest_va_for_host(host_fn, &va)) {
    *out_slot = va;
    *out_is_trap = 0;
    return 0;
  }
  u32 trap = 0;
  if (pe32_trap_alloc(module, symbol, ordinal, host_fn, is_delay, &trap) != 0)
    return -1;
  *out_slot = trap;
  *out_is_trap = 1;
  return 0;
}

extern "C" int trt_pe32_trap_count(void) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  return (int)g_pe32_traps.size();
}

extern "C" int trt_pe32_trap_info(int index, char* mod_out, size_t mod_cap,
                                  char* sym_out, size_t sym_cap,
                                  u16* ordinal_out, u32* trap_va_out) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  if (index < 0 || (size_t)index >= g_pe32_traps.size()) return -1;
  const pe32_trap_binding& t = g_pe32_traps[(size_t)index];
  if (mod_out && mod_cap) snprintf(mod_out, mod_cap, "%s", t.module);
  if (sym_out && sym_cap) snprintf(sym_out, sym_cap, "%s", t.symbol);
  if (ordinal_out) *ordinal_out = t.ordinal;
  if (trap_va_out) *trap_va_out = t.trap_va;
  return 0;
}

extern "C" int trt_pe32_is_trap(u32 guest_va) {
  return guest_va >= TRT_PE32_TRAP_BASE && guest_va < TRT_PE32_TRAP_END;
}

// Bind a symbol resolved at runtime (GetProcAddress). The guest gets back a
// trap VA, never a host function address: a 64-bit pointer does not survive a
// 32-bit register, and the caller would jump into unmapped space.
extern "C" u32 trt_pe32_bind_dynamic(const char* module, const char* symbol,
                                     u32 ordinal, void* host_fn) {
  u32 trap = 0;
  if (pe32_trap_alloc(module && module[0] ? module : "?", symbol, (u16)ordinal,
                      host_fn, 0, &trap) != 0)
    return 0;
  return trap;
}

// The 64-bit bridge address bound to trap N (nullptr for a delay import that
// has not been upgraded yet). Phase 2 dispatches through this.
extern "C" void* trt_pe32_trap_host_fn(int index) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  if (index < 0 || (size_t)index >= g_pe32_traps.size()) return nullptr;
  return g_pe32_traps[(size_t)index].host_fn;
}

// ---------------------------------------------------------------------------
// Delay-load laziness (core audit fix 8). See delay_load.h for the contract.
//
// Design notes:
// - One registry slot per armed PE64 delay IAT entry. The IAT slot starts
//   pointing at a per-slot trampoline; the descriptor module-handle slot
//   starts NULL. Nothing is resolved, loaded, or synthesized at map time,
//   and a missing delay DLL/proc (strict mode and engine entrypoints
//   included) can never fail the load -- failure moves to first call.
// - Resolution reuses the resolver captured at arm time, i.e. the exact
//   static-import path: sibling guest DLLs load (DllMain runs then, at
//   first call, as on Windows), API-set contracts redirect, forwarded
//   exports chase. No parallel loader, no dynamic-blanket synthesis.
// - A single recursive mutex serializes first-call resolution: concurrent
//   first calls resolve once, and a DllMain (or hook) that re-enters a
//   delay import on the same thread cannot self-deadlock. A DllMain that
//   spawns a thread, has it call a delay import, and blocks waiting for
//   that thread would deadlock -- the same shape as the Windows loader
//   lock; documented, not hidden.
// - The SEH raise happens AFTER the mutex is released: an SEH unwind
//   through host frames does not run C++ destructors, so raising under
//   the lock would leak it and deadlock every later delay call.
// - Bound-IAT / unload-IAT descriptor fields are not honored: bound
//   addresses are only an optimization (lazy resolution is always
//   correct), and unload resets slots to our trampolines, which is the
//   unload-IAT contract. The module handle is never faked: it stays NULL
//   until a real guest image or a known bridge/system module backs it.
// ---------------------------------------------------------------------------
extern "C" void TRT_STDCALL trt_RaiseException(u32 code, u32 flags,
                                               u32 count, u64* args);

namespace {

struct delay_slot {
  std::string module;
  std::string symbol;  // empty when by ordinal
  u16 ordinal = 0;
  void** iat_slot = nullptr;
  void** mod_slot = nullptr;  // descriptor module-handle slot (may be null)
  const trt_delayload_descriptor* desc = nullptr;
  u8* image_base = nullptr;
  u64 image_size = 0;
  u64 preferred = 0;
  trt_resolver rs{nullptr, nullptr};
  void* trampoline = nullptr;
  void* bound_fn = nullptr;
  void* fail_thunk = nullptr;
  int bound = 0;
  // 0 = not loaded, 1 = bridge/system (synthetic handle), 2 = guest image,
  // 3 = hook-supplied proc only. Drives honest unload return.
  int loaded_kind = 0;
};

std::deque<delay_slot> g_delay_slots;
std::recursive_mutex g_delay_mu;
std::vector<unsigned char*> g_delay_pages;
int g_delay_raise = 1;

constexpr size_t k_delay_stride = 320;
constexpr size_t k_delay_per_page = 4096 / k_delay_stride;  // 12

bool delay_ieq(const char* a, const char* b) {
  if (!a || !b) return a == b;
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a;
    ++b;
  }
  return *a == *b;
}

// Module-name match tolerant of a missing ".dll" on either side.
bool delay_mod_match(const char* a, const char* b) {
  if (delay_ieq(a, b)) return true;
  char buf[160];
  if (snprintf(buf, sizeof(buf), "%s.dll", a) < (int)sizeof(buf) &&
      delay_ieq(buf, b))
    return true;
  if (snprintf(buf, sizeof(buf), "%s.dll", b) < (int)sizeof(buf) &&
      delay_ieq(a, buf))
    return true;
  return false;
}

std::string delay_sym_display(const delay_slot& s) {
  if (!s.symbol.empty()) return s.symbol;
  char buf[16];
  snprintf(buf, sizeof(buf), "#%u", (unsigned)s.ordinal);
  return buf;
}

void delay_put_u64(unsigned char* p, u64 v) {
  for (int i = 0; i < 8; ++i) p[i] = (unsigned char)((v >> (i * 8)) & 0xFF);
}

// Lazy trampoline: preserve every Win64 argument register (rcx/rdx/r8/r9,
// xmm0-3, rax for variadic AL), call the resolver handler with the slot
// index, restore, and TAIL-JUMP to the resolved function with the guest
// stack (shadow space, stack args, return address) exactly as entered.
// Nonvolatiles are untouched except rbp, saved/restored by push/leave.
void delay_write_trampoline(unsigned char* code, u64 index, u64 handler) {
  unsigned char* p = code;
  auto emit = [&](const unsigned char* b, size_t n) {
    memcpy(p, b, n);
    p += n;
  };
  // The handler is host C++ (SysV on Linux, Win64 on console). A guest
  // call arrives with Win64 register conventions, so EVERY register the
  // handler may clobber that Win64 treats as callee-saved must be saved
  // here: rdi/rsi and xmm6-xmm15 are caller-saved under SysV but
  // callee-saved for the guest (test_real_load kept its result bitmask
  // in one and got garbage back). rbx/r12-r15 are callee-saved under
  // both ABIs, so the handler preserves them itself. Argument registers
  // rcx/rdx/r8/r9 + xmm0-xmm3 + rax (AL = vector count) are restored
  // before the tail-jump; stack arguments are untouched (leave restores
  // rsp to the caller's frame, shadow space included).
  static const unsigned char k_head[] = {
      0x55,                          // push rbp
      0x48, 0x89, 0xE5,              // mov rbp, rsp
      0x48, 0x81, 0xEC, 0x50, 0x01, 0, 0,  // sub rsp, 0x150
      0x48, 0x89, 0x45, 0xF8,        // mov [rbp-0x08], rax
      0x48, 0x89, 0x4D, 0xF0,        // mov [rbp-0x10], rcx
      0x48, 0x89, 0x55, 0xE8,        // mov [rbp-0x18], rdx
      0x4C, 0x89, 0x45, 0xE0,        // mov [rbp-0x20], r8
      0x4C, 0x89, 0x4D, 0xD8,        // mov [rbp-0x28], r9
      0x48, 0x89, 0x7D, 0xD0,        // mov [rbp-0x30], rdi (Win64 callee-saved)
      0x48, 0x89, 0x75, 0xC8,        // mov [rbp-0x38], rsi (Win64 callee-saved)
      0x0F, 0x29, 0x45, 0xB0,        // movaps [rbp-0x50], xmm0
      0x0F, 0x29, 0x4D, 0xA0,        // movaps [rbp-0x60], xmm1
      0x0F, 0x29, 0x55, 0x90,        // movaps [rbp-0x70], xmm2
      0x0F, 0x29, 0x5D, 0x80,        // movaps [rbp-0x80], xmm3
      0x66, 0x0F, 0x29, 0xB5, 0x70, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0x90], xmm6
      0x66, 0x0F, 0x29, 0xBD, 0x60, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0xA0], xmm7
      0x44, 0x0F, 0x29, 0x85, 0x50, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0xB0], xmm8
      0x44, 0x0F, 0x29, 0x8D, 0x40, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0xC0], xmm9
      0x44, 0x0F, 0x29, 0x95, 0x30, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0xD0], xmm10
      0x44, 0x0F, 0x29, 0x9D, 0x20, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0xE0], xmm11
      0x44, 0x0F, 0x29, 0xA5, 0x10, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0xF0], xmm12
      0x44, 0x0F, 0x29, 0xAD, 0x00, 0xFF, 0xFF, 0xFF,  // movaps [rbp-0x100], xmm13
      0x44, 0x0F, 0x29, 0xB5, 0xF0, 0xFE, 0xFF, 0xFF,  // movaps [rbp-0x110], xmm14
      0x44, 0x0F, 0x29, 0xBD, 0xE0, 0xFE, 0xFF, 0xFF,  // movaps [rbp-0x120], xmm15
  };
  emit(k_head, sizeof(k_head));
#if defined(_WIN32)
  static const unsigned char k_arg_mov[] = {0x48, 0xB9};  // mov rcx, imm64
#else
  static const unsigned char k_arg_mov[] = {0x48, 0xBF};  // mov rdi, imm64
#endif
  emit(k_arg_mov, sizeof(k_arg_mov));
  delay_put_u64(p, index);
  p += 8;
  static const unsigned char k_call[] = {
      0x49, 0xBB,              // mov r11, imm64 (handler follows)
  };
  emit(k_call, sizeof(k_call));
  delay_put_u64(p, handler);
  p += 8;
  static const unsigned char k_tail[] = {
      0x41, 0xFF, 0xD3,        // call r11
      0x48, 0x89, 0x45, 0xC0,  // mov [rbp-0x40], rax (resolved fn)
      0x0F, 0x28, 0x45, 0xB0,  // movaps xmm0, [rbp-0x50]
      0x0F, 0x28, 0x4D, 0xA0,  // movaps xmm1, [rbp-0x60]
      0x0F, 0x28, 0x55, 0x90,  // movaps xmm2, [rbp-0x70]
      0x0F, 0x28, 0x5D, 0x80,  // movaps xmm3, [rbp-0x80]
      0x66, 0x0F, 0x28, 0xB5, 0x70, 0xFF, 0xFF, 0xFF,  // movaps xmm6, [rbp-0x90]
      0x66, 0x0F, 0x28, 0xBD, 0x60, 0xFF, 0xFF, 0xFF,  // movaps xmm7, [rbp-0xA0]
      0x44, 0x0F, 0x28, 0x85, 0x50, 0xFF, 0xFF, 0xFF,  // movaps xmm8, [rbp-0xB0]
      0x44, 0x0F, 0x28, 0x8D, 0x40, 0xFF, 0xFF, 0xFF,  // movaps xmm9, [rbp-0xC0]
      0x44, 0x0F, 0x28, 0x95, 0x30, 0xFF, 0xFF, 0xFF,  // movaps xmm10, [rbp-0xD0]
      0x44, 0x0F, 0x28, 0x9D, 0x20, 0xFF, 0xFF, 0xFF,  // movaps xmm11, [rbp-0xE0]
      0x44, 0x0F, 0x28, 0xA5, 0x10, 0xFF, 0xFF, 0xFF,  // movaps xmm12, [rbp-0xF0]
      0x44, 0x0F, 0x28, 0xAD, 0x00, 0xFF, 0xFF, 0xFF,  // movaps xmm13, [rbp-0x100]
      0x44, 0x0F, 0x28, 0xB5, 0xF0, 0xFE, 0xFF, 0xFF,  // movaps xmm14, [rbp-0x110]
      0x44, 0x0F, 0x28, 0xBD, 0xE0, 0xFE, 0xFF, 0xFF,  // movaps xmm15, [rbp-0x120]
      0x48, 0x8B, 0x7D, 0xD0,  // mov rdi, [rbp-0x30]
      0x48, 0x8B, 0x75, 0xC8,  // mov rsi, [rbp-0x38]
      0x48, 0x8B, 0x4D, 0xF0,  // mov rcx, [rbp-0x10]
      0x48, 0x8B, 0x55, 0xE8,  // mov rdx, [rbp-0x18]
      0x4C, 0x8B, 0x45, 0xE0,  // mov r8, [rbp-0x20]
      0x4C, 0x8B, 0x4D, 0xD8,  // mov r9, [rbp-0x28]
      0x48, 0x8B, 0x45, 0xF8,  // mov rax, [rbp-0x08]
      0x4C, 0x8B, 0x5D, 0xC0,  // mov r11, [rbp-0x40]
      0xC9,                    // leave
      0x41, 0xFF, 0xE3,        // jmp r11
  };
  emit(k_tail, sizeof(k_tail));
}

extern "C" void* trt_delayload_dispatch(u64 index);

// Allocate the trampoline for slot `index`, pre-populating a fresh page
// RW and flipping it RX once (same W^X discipline as thunk.cpp).
void* delay_trampoline_for(const trt_backend* be, size_t index) {
  const size_t page_idx = index / k_delay_per_page;
  const size_t slot_idx = index % k_delay_per_page;
  if (page_idx >= g_delay_pages.size()) {
    if (!be || !be->alloc || !be->protect) return nullptr;
    unsigned char* page = (unsigned char*)be->alloc(4096, 0);
    if (!page) return nullptr;
    memset(page, 0xCC, 4096);  // INT3 padding: wild jumps trap cleanly
    const u64 base_idx = (u64)page_idx * k_delay_per_page;
    const u64 handler = (u64)(uintptr_t)&trt_delayload_dispatch;
    for (size_t s = 0; s < k_delay_per_page; ++s)
      delay_write_trampoline(page + s * k_delay_stride, base_idx + s, handler);
    if (be->protect(page, 4096, TRT_PROT_R | TRT_PROT_X) != 0) {
      if (be->release) be->release(page, 4096);
      return nullptr;
    }
    g_delay_pages.push_back(page);
  }
  return g_delay_pages[page_idx] + slot_idx * k_delay_stride;
}

// Is there a module behind this name at all (guest image, bridge/system
// route, API-set contract target, or a sibling file the resolver would
// load)? Decides dliFailLoadLib vs dliFailGetProc and the SEH code.
bool delay_module_known(const char* module) {
  if (trt_images_find(module)) return true;
  if (const char* target = trt_apiset_target(module)) {
    if (trt_images_find(target)) return true;
    if (trt_module_route(target) != TRT_ROUTE_MISSING) return true;
  }
  if (trt_module_route(module) != TRT_ROUTE_MISSING) return true;
  char host[1024];
  return trt_runtime_find_dll(module, host, sizeof(host)) == 0;
}

// Real handle for a resolved module, or NULL when nothing backs it.
// Never a sentinel: a fake handle is what made GetProcAddress(handle)
// probes undiagnosable in telemetry.
void* delay_module_handle(const char* module, int* out_kind) {
  if (trt_image* img = trt_images_find(module)) {
    if (void* h = trt_images_handle(img)) {
      *out_kind = 2;
      return h;
    }
  }
  const char* target = trt_apiset_target(module);
  const char* resolved = target ? target : module;
  if (trt_image* img = trt_images_find(resolved)) {
    if (void* h = trt_images_handle(img)) {
      *out_kind = 2;
      return h;
    }
  }
  if (trt_module_route(resolved) != TRT_ROUTE_MISSING) {
    if (void* h = trt_images_synthetic_handle(resolved)) {
      *out_kind = 1;
      return h;
    }
  }
  *out_kind = 0;
  return nullptr;
}

typedef void* (TRT_STDCALL* delay_hook_fn)(u32 notify,
                                           trt_delay_load_info* info);

void* delay_call_hook(void* hook, u32 notify, trt_delay_load_info* info) {
  if (!hook) return nullptr;
  return ((delay_hook_fn)hook)(notify, info);
}

struct delay_outcome {
  void* fn = nullptr;
  int fail_kind = 0;  // 0 ok, 1 load-lib, 2 get-proc
  trt_delay_load_info info{};
  std::string dll;
  std::string sym;
};

void delay_fill_info(delay_slot& s, delay_outcome& out) {
  out.dll = s.module;
  out.sym = s.symbol;
  out.info = {};
  out.info.cb = (u32)sizeof(out.info);
  out.info.pidd = s.desc;
  out.info.ppfn = s.iat_slot;
  out.info.sz_dll = out.dll.c_str();
  out.info.dlp.f_import_by_name = s.symbol.empty() ? 0 : 1;
  if (s.symbol.empty())
    out.info.dlp.dw_ordinal = s.ordinal;
  else
    out.info.dlp.sz_import_name = out.sym.c_str();
  out.info.hmod_cur = nullptr;
  out.info.pfn_cur = nullptr;
  out.info.dw_last_error = 0;
}

void delay_bind(delay_slot& s, void* fn, void* handle, int loaded_kind) {
  s.bound_fn = fn;
  s.bound = 1;
  s.loaded_kind = loaded_kind;
  if (s.iat_slot)
    __atomic_store_n(s.iat_slot, fn, __ATOMIC_RELEASE);
  if (s.mod_slot && handle)
    __atomic_store_n(s.mod_slot, handle, __ATOMIC_RELEASE);
}

// Resolve one slot. Caller holds g_delay_mu. Hooks fire in MSVC order
// (Start, PreLoad, PreGetProc, End / FailLoadLib, FailGetProc); one
// honest deviation: our resolver combines load+get-proc, so PreGetProc
// fires after the internal lookup but its override still wins the
// binding, and it can rescue a failed lookup.
void delay_resolve_locked(delay_slot& s, delay_outcome& out) {
  delay_fill_info(s, out);
  if (s.bound) {
    out.fn = s.bound_fn;
    int kind = s.loaded_kind;
    out.info.hmod_cur = delay_module_handle(s.module.c_str(), &kind);
    out.info.pfn_cur = s.bound_fn;
    // Re-patch: the slot may have been re-armed into a remapped image at
    // the same address, whose IAT entry holds the trampoline again.
    if (s.iat_slot)
      __atomic_store_n(s.iat_slot, s.bound_fn, __ATOMIC_RELEASE);
    if (s.mod_slot && out.info.hmod_cur)
      __atomic_store_n(s.mod_slot, out.info.hmod_cur, __ATOMIC_RELEASE);
    return;
  }
  delay_call_hook(trt_pfn_dli_notify_hook2, TRT_DLI_START_PROCESSING,
                  &out.info);
  void* override_handle = delay_call_hook(
      trt_pfn_dli_notify_hook2, TRT_DLI_NOTE_PRE_LOAD_LIBRARY, &out.info);

  void* fn = nullptr;
  int loaded_kind = 0;
  void* handle = nullptr;
  bool load_failed = false;

  auto resolve_from_module = [&](const char* mod) -> void* {
    if (!s.rs.resolve) return nullptr;
    return s.rs.resolve(s.rs.user, mod,
                        s.symbol.empty() ? nullptr : s.symbol.c_str(),
                        s.ordinal);
  };
  auto module_name_for_handle = [&](void* h) -> const char* {
    if (!h) return nullptr;
    if (const char* n = trt_images_synth_name(h)) return n;
    return trt_images_name(h);
  };

  if (override_handle) {
    // Notification hook supplied the module: get the proc from it.
    const char* mod = module_name_for_handle(override_handle);
    if (mod) fn = resolve_from_module(mod);
    if (fn) {
      handle = override_handle;
      loaded_kind = trt_images_find(mod) ? 2 : 1;
    } else {
      load_failed = !mod;
    }
  } else {
    fn = resolve_from_module(s.module.c_str());
    if (fn) {
      handle = delay_module_handle(s.module.c_str(), &loaded_kind);
      if (!handle) {
        // Real proc, unknown backing module (custom resolver): bind the
        // proc, leave the handle NULL, say so. Never invent a handle.
        char line[256];
        snprintf(line, sizeof(line),
                 "trt: DELAY %s!%s bound with no module handle "
                 "(resolver supplied a proc for an unknown module)",
                 s.module.c_str(), delay_sym_display(s).c_str());
        trt_core_log(line);
        loaded_kind = 3;
      }
    } else {
      load_failed = !delay_module_known(s.module.c_str());
    }
  }
  out.info.hmod_cur = handle;
  out.info.pfn_cur = fn;

  void* pre_get_override = delay_call_hook(
      trt_pfn_dli_notify_hook2, TRT_DLI_NOTE_PRE_GET_PROC_ADDRESS, &out.info);
  if (pre_get_override) {
    fn = pre_get_override;
    if (!handle) loaded_kind = 3;
    out.info.pfn_cur = fn;
  }

  if (!fn && load_failed) {
    out.info.dw_last_error = 126;  // ERROR_MOD_NOT_FOUND
    void* fail_handle = delay_call_hook(trt_pfn_dli_failure_hook2,
                                        TRT_DLI_FAIL_LOAD_LIB, &out.info);
    if (fail_handle) {
      // MSVC semantics: a dliFailLoadLib return is a substitute HMODULE,
      // not a proc. Get the proc from it; failure falls through to
      // dliFailGetProc below.
      const char* mod = module_name_for_handle(fail_handle);
      if (mod) fn = resolve_from_module(mod);
      if (fn) {
        handle = fail_handle;
        loaded_kind = trt_images_find(mod) ? 2 : 1;
        out.info.hmod_cur = handle;
        out.info.pfn_cur = fn;
      } else {
        load_failed = false;  // module supplied, proc missing
      }
    }
  }
  if (!fn && !load_failed) {
    out.info.dw_last_error = 127;  // ERROR_PROC_NOT_FOUND
    void* fail_proc = delay_call_hook(trt_pfn_dli_failure_hook2,
                                      TRT_DLI_FAIL_GET_PROC, &out.info);
    if (fail_proc) {
      fn = fail_proc;
      if (!handle) loaded_kind = 3;
      out.info.pfn_cur = fn;
    }
  }

  if (fn) {
    delay_bind(s, fn, handle, loaded_kind);
    delay_call_hook(trt_pfn_dli_notify_hook2, TRT_DLI_NOTE_END_PROCESSING,
                    &out.info);
    char line[256];
    snprintf(line, sizeof(line), "trt: DELAY %s!%s bound at first call (lazy)",
             s.module.c_str(), delay_sym_display(s).c_str());
    trt_core_log(line);
    out.fn = fn;
    return;
  }

  out.fail_kind = load_failed ? 1 : 2;
  out.info.dw_last_error = load_failed ? 126 : 127;
  char line[320];
  snprintf(line, sizeof(line),
           "trt: DELAY %s!%s -> fail-visible thunk (delay-load failed at "
           "call time: %s, retryable)",
           s.module.c_str(), delay_sym_display(s).c_str(),
           load_failed ? "DLL not found" : "proc not found");
  trt_core_log(line);
  char entry[192];
  snprintf(entry, sizeof(entry), "delay:%.64s!%.96s", s.module.c_str(),
           delay_sym_display(s).c_str());
  trt_failed_gpa_record(entry);
}

// Raise the MSVC delay-load exception. Caller must NOT hold g_delay_mu.
// Returns only if a VEH continued execution or raising is disabled.
void delay_raise(delay_outcome& out) {
  if (!g_delay_raise) return;
  // DelayLoadInfo + strings must outlive the raise: thread_local copies.
  thread_local trt_delay_load_info tls_info;
  thread_local char tls_dll[160];
  thread_local char tls_sym[160];
  snprintf(tls_dll, sizeof(tls_dll), "%s", out.dll.c_str());
  snprintf(tls_sym, sizeof(tls_sym), "%s", out.sym.c_str());
  tls_info = out.info;
  tls_info.sz_dll = tls_dll;
  if (tls_info.dlp.f_import_by_name)
    tls_info.dlp.sz_import_name = tls_sym;
  u64 arg = (u64)(uintptr_t)&tls_info;
  const u32 code = out.fail_kind == 1 ? 0xC06D007Eu : 0xC06D007Fu;
  trt_RaiseException(code, 0, 1, &arg);
}

void* delay_fail_thunk(delay_slot& s) {
  if (!s.fail_thunk) {
    s.fail_thunk = trt_thunk_make_ext(
        nullptr, "DELAY", s.module.c_str(), delay_sym_display(s).c_str(),
        trt_dynamic_honest_fail_return(
            s.module.c_str(), s.symbol.empty() ? nullptr : s.symbol.c_str()));
  }
  return s.fail_thunk ? s.fail_thunk : (void*)&trt_stub_thunk;
}

}  // namespace

extern "C" {

void* trt_pfn_dli_notify_hook2 = nullptr;
void* trt_pfn_dli_failure_hook2 = nullptr;

void trt_delayload_set_raise_for_test(int enable) {
  g_delay_raise = enable ? 1 : 0;
}

// Trampoline handler: resolve, or fail named. The returned address is
// tail-jumped to by the trampoline with guest arguments intact.
void* trt_delayload_dispatch(u64 index) {
  delay_outcome out;
  void* fail = nullptr;
  {
    std::lock_guard<std::recursive_mutex> lk(g_delay_mu);
    if (index >= g_delay_slots.size()) {
      trt_core_log("trt: DELAY trampoline called with a bad index");
      return (void*)&trt_stub_thunk;
    }
    delay_slot& s = g_delay_slots[(size_t)index];
    delay_resolve_locked(s, out);
    if (!out.fn) fail = delay_fail_thunk(s);
  }
  if (out.fn) return out.fn;
  delay_raise(out);
  return fail;
}

}  // extern "C"

namespace {

// Arm one PE64 delay slot. Returns the trampoline to write into the IAT,
// or nullptr when no trampoline page could be allocated (caller leaves
// the guest's own delay thunk untouched and logs; never fails the load).
void* delay_arm(const trt_backend* be, const trt_resolver* rs, u8* base,
                u64 image_size, u64 preferred,
                const trt_delayload_descriptor* desc, const char* module,
                const char* symbol, u16 ordinal, void** iat_slot,
                void** mod_slot) {
  std::lock_guard<std::recursive_mutex> lk(g_delay_mu);
  if (be) trt_core_set_backend(be);
  for (auto& s : g_delay_slots) {
    if (s.iat_slot == iat_slot && s.image_base == base) {
      // Re-arm of the same slot (image remapped at the same base):
      // refresh resolver/module, keep the trampoline. A different
      // module/symbol at this address is a different import: unbind.
      const std::string sym = symbol ? symbol : "";
      if (s.module != module || s.symbol != sym || s.ordinal != ordinal) {
        s.bound = 0;
        s.bound_fn = nullptr;
        s.loaded_kind = 0;
        s.fail_thunk = nullptr;
      }
      s.rs = *rs;
      s.module = module;
      s.symbol = sym;
      s.ordinal = ordinal;
      s.desc = desc;
      s.mod_slot = mod_slot;
      return s.trampoline;
    }
  }
  delay_slot s;
  s.module = module;
  s.symbol = symbol ? symbol : "";
  s.ordinal = ordinal;
  s.iat_slot = iat_slot;
  s.mod_slot = mod_slot;
  s.desc = desc;
  s.image_base = base;
  s.image_size = image_size;
  s.preferred = preferred;
  s.rs = *rs;
  const size_t index = g_delay_slots.size();
  s.trampoline = delay_trampoline_for(be, index);
  if (!s.trampoline) return nullptr;
  g_delay_slots.push_back(std::move(s));
  return g_delay_slots.back().trampoline;
}

delay_slot* delay_find_slot(const void* desc, void** addr) {
  for (auto& s : g_delay_slots) {
    if (addr && s.iat_slot == addr) return &s;
    if (!addr && desc && s.desc == desc) return &s;
  }
  if (desc && addr) {
    for (auto& s : g_delay_slots)
      if (s.desc == desc && s.iat_slot == addr) return &s;
  }
  return nullptr;
}

// Build a slot for a descriptor the loader did not arm (structurally
// skipped at map time, or a guest helper called for an image mapped
// before arming existed). Parses the descriptor in its containing image
// with the same RVA/legacy-VA discipline as the loader. Caller holds
// g_delay_mu. Returns nullptr when the descriptor cannot be parsed.
delay_slot* delay_slot_from_descriptor(const void* desc_v, void** addr) {
  const trt_delayload_descriptor* desc =
      (const trt_delayload_descriptor*)desc_v;
  if (!desc || !addr) return nullptr;
  // Find the containing registered image.
  trt_image* owner = nullptr;
  for (int i = 0; i < trt_images_count(); ++i) {
    trt_image* img = trt_images_nth(i);
    if (!img || !img->base || img->is_pe32) continue;
    const uintptr_t b = (uintptr_t)img->base;
    const uintptr_t d = (uintptr_t)desc;
    const uintptr_t a = (uintptr_t)addr;
    if (d >= b && d < b + img->size_of_image && a >= b &&
        a < b + img->size_of_image) {
      owner = img;
      break;
    }
  }
  if (!owner) return nullptr;
  u8* base = owner->base;
  const u64 size_of_image = owner->size_of_image;
  const u64 preferred = owner->preferred_base;
  const int rva_based = (desc->attributes & 1u) != 0;
  auto to_rva = [&](u32 field) -> u64 {
    if (rva_based) return field;
    const u64 rg = (u64)field - (u64)(uintptr_t)base;
    if (rg < size_of_image) return rg;
    const u64 rp = (u64)field - preferred;
    if (rp < size_of_image) return rp;
    if (field < size_of_image && (u64)field < preferred) return field;
    return rp;
  };
  const u64 name_rva = to_rva(desc->name_rva);
  const u64 iat_rva = to_rva(desc->iat_rva);
  const u64 int_rva = to_rva(desc->int_rva);
  const u64 mod_rva =
      desc->module_handle_rva ? to_rva(desc->module_handle_rva) : 0;
  if (!name_rva || !iat_rva || !int_rva || name_rva >= size_of_image ||
      iat_rva >= size_of_image || int_rva >= size_of_image)
    return nullptr;
  const char* mod_name = (const char*)(base + name_rva);
  const u64 name_room =
      size_of_image - name_rva < 256 ? size_of_image - name_rva : 256;
  if (memchr(mod_name, 0, (size_t)name_room) == nullptr) return nullptr;
  const u64 addr_rva = (u64)((uintptr_t)addr - (uintptr_t)base);
  if (addr_rva < iat_rva || ((addr_rva - iat_rva) & 7u) != 0) return nullptr;
  const u64 t = addr_rva - iat_rva;
  if (int_rva + t + 8 > size_of_image) return nullptr;
  const u64 thunk = rd64(base + int_rva + t);
  if (!thunk) return nullptr;
  const char* sym_name = nullptr;
  u16 ordinal = 0;
  if (thunk >> 63) {
    ordinal = (u16)(thunk & 0xFFFF);
  } else {
    if (thunk + 2 >= size_of_image) return nullptr;
    if (!pe_cstr_in_image(base, thunk + 2, size_of_image, 256)) return nullptr;
    sym_name = (const char*)(base + thunk + 2);
  }
  void** mod_slot = nullptr;
  if (mod_rva && mod_rva + 8 <= size_of_image)
    mod_slot = (void**)(base + mod_rva);
  trt_resolver rs{nullptr, &trt_resolve_full};
  if (trt_resolver* runtime = trt_runtime_resolver()) rs = *runtime;
  void* tramp = delay_arm(trt_core_backend(), &rs, base, size_of_image,
                          preferred, desc, mod_name, sym_name, ordinal, addr,
                          mod_slot);
  if (!tramp) {
    // No trampoline page (no backend yet): still bind through a slot
    // without one. Unload then cannot reset the IAT entry to a
    // trampoline; it clears the bound state and the next helper call
    // re-resolves. Named in the unload log path, never faked.
    delay_slot s;
    s.module = mod_name;
    s.symbol = sym_name ? sym_name : "";
    s.ordinal = ordinal;
    s.iat_slot = addr;
    s.mod_slot = mod_slot;
    s.desc = desc;
    s.image_base = base;
    s.image_size = size_of_image;
    s.preferred = preferred;
    s.rs = rs;
    g_delay_slots.push_back(std::move(s));
  }
  return delay_find_slot(desc, addr);
}

}  // namespace

extern "C" {

void* TRT_STDCALL trt_delay_load_helper2(const void* desc, void** addr) {
  if (!desc || !addr) {
    trt_core_log("trt: DELAY __delayLoadHelper2 called with a null "
                 "descriptor or IAT slot");
    return nullptr;
  }
  delay_outcome out;
  {
    std::lock_guard<std::recursive_mutex> lk(g_delay_mu);
    delay_slot* s = delay_find_slot(desc, addr);
    if (!s) s = delay_slot_from_descriptor(desc, addr);
    if (!s) {
      char line[224];
      snprintf(line, sizeof(line),
               "trt: DELAY __delayLoadHelper2 descriptor %p slot %p is not "
               "in a known image; cannot bind",
               desc, (void*)addr);
      trt_core_log(line);
      out.fail_kind = 1;
      out.info.cb = (u32)sizeof(out.info);
      out.info.pidd = desc;
      out.info.ppfn = addr;
      out.info.sz_dll = "";
      out.info.dw_last_error = 126;
    } else {
      delay_resolve_locked(*s, out);
    }
  }
  if (out.fn) return out.fn;
  delay_raise(out);
  return nullptr;
}

int TRT_STDCALL trt_f_unload_delay_loaded_dll2(const char* dll) {
  if (!dll || !dll[0]) return 0;
  std::lock_guard<std::recursive_mutex> lk(g_delay_mu);
  int found = 0, was_bound = 0, guest_image = 0;
  for (auto& s : g_delay_slots) {
    if (!delay_mod_match(s.module.c_str(), dll)) continue;
    ++found;
    if (!s.bound) continue;
    ++was_bound;
    if (s.loaded_kind == 2) guest_image = 1;
    s.bound = 0;
    s.bound_fn = nullptr;
    s.loaded_kind = 0;
    if (s.iat_slot && s.trampoline)
      __atomic_store_n(s.iat_slot, s.trampoline, __ATOMIC_RELEASE);
    if (s.mod_slot)
      __atomic_store_n(s.mod_slot, (void*)nullptr, __ATOMIC_RELEASE);
  }
  if (!found || !was_bound) {
    char line[224];
    snprintf(line, sizeof(line),
             "trt: DELAY __FUnloadDelayLoadedDLL2(%s) -> FALSE (%s)", dll,
             found ? "not delay-loaded" : "no delay descriptor");
    trt_core_log(line);
    return 0;
  }
  if (guest_image) {
    // Slots reset (next call re-resolves), but the guest DLL itself stays
    // mapped for the process lifetime and its DllMain detach never runs.
    // Claiming TRUE would fake the unload.
    char line[256];
    snprintf(line, sizeof(line),
             "trt: DELAY __FUnloadDelayLoadedDLL2(%s) slots reset, module "
             "stays mapped (process-lifetime images) -> FALSE",
             dll);
    trt_core_log(line);
    return 0;
  }
  char line[192];
  snprintf(line, sizeof(line),
           "trt: DELAY __FUnloadDelayLoadedDLL2(%s) -> TRUE (slots reset)",
           dll);
  trt_core_log(line);
  return 1;
}

int TRT_STDCALL trt_hr_load_all_imports_for_dll(const char* dll) {
  if (!dll || !dll[0]) return (int)0x80070057u;  // E_INVALIDARG
  std::lock_guard<std::recursive_mutex> lk(g_delay_mu);
  int found = 0;
  int first_fail = 0;
  for (auto& s : g_delay_slots) {
    if (!delay_mod_match(s.module.c_str(), dll)) continue;
    ++found;
    delay_outcome out;
    delay_resolve_locked(s, out);
    if (!out.fn && !first_fail) first_fail = out.fail_kind;
  }
  if (!found) {
    char line[224];
    snprintf(line, sizeof(line),
             "trt: DELAY __HrLoadAllImportsForDll(%s) -> no delay "
             "descriptor (ERROR_MOD_NOT_FOUND)",
             dll);
    trt_core_log(line);
    return (int)0x8007007Eu;  // HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND)
  }
  if (first_fail == 1) return (int)0x8007007Eu;
  if (first_fail == 2) return (int)0x8007007Fu;  // ERROR_PROC_NOT_FOUND
  return 0;                                       // S_OK
}

int trt_pe32_trap_is_delay(int index) {
  std::lock_guard<std::mutex> lk(g_pe32_mu);
  if (index < 0 || (size_t)index >= g_pe32_traps.size()) return 0;
  return g_pe32_traps[(size_t)index].is_delay;
}

int trt_pe32_guest_va_for_host(void* host_fn, u32* out_va) {
  if (!host_fn || !out_va) return 0;
  return pe32_guest_va_for_host(host_fn, out_va);
}

// PE32 first-dispatch resolution. The trap registry lock is dropped
// around the resolver call (loading a sibling DLL re-enters the loader,
// which takes g_pe32_mu for its own traps).
void* trt_pe32_delay_resolve(int index) {
  char module[64], symbol[128];
  u16 ordinal = 0;
  trt_resolver rs{nullptr, nullptr};
  {
    std::lock_guard<std::mutex> lk(g_pe32_mu);
    if (index < 0 || (size_t)index >= g_pe32_traps.size()) return nullptr;
    const pe32_trap_binding& t = g_pe32_traps[(size_t)index];
    if (t.host_fn) return t.host_fn;
    snprintf(module, sizeof(module), "%s", t.module);
    snprintf(symbol, sizeof(symbol), "%s", t.symbol);
    ordinal = t.ordinal;
    rs = t.rs;
  }
  void* fn = nullptr;
  if (rs.resolve)
    fn = rs.resolve(rs.user, module, symbol[0] ? symbol : nullptr, ordinal);
  if (!fn && symbol[0]) fn = trt_pe32_crt_intrinsic(module, symbol);
  char symbuf[16];
  const char* sym_disp = pe_sym_display(symbol[0] ? symbol : nullptr, ordinal,
                                        symbuf, sizeof(symbuf));
  if (!fn) {
    char line[320];
    snprintf(line, sizeof(line),
             "trt: PE32 DELAY import %s!%s is a NAMED GAP (delay-load "
             "failed at call time, retryable)",
             module, sym_disp);
    trt_core_log(line);
    char entry[192];
    snprintf(entry, sizeof(entry), "delay:%.64s!%.96s", module, sym_disp);
    trt_failed_gpa_record(entry);
    return nullptr;
  }
  {
    std::lock_guard<std::mutex> lk(g_pe32_mu);
    if (index >= 0 && (size_t)index < g_pe32_traps.size() &&
        !g_pe32_traps[(size_t)index].host_fn)
      g_pe32_traps[(size_t)index].host_fn = fn;
  }
  char line[256];
  snprintf(line, sizeof(line), "trt: PE32 DELAY %s!%s bound at first call (lazy)",
           module, sym_disp);
  trt_core_log(line);
  return fn;
}

}  // extern "C"

bool release_image_mapping(const trt_backend* be, trt_image* img) {
  if (img->unwind_registered && be->unregister_unwind &&
      be->unregister_unwind(img->pdata) != 0) {
    logf_be(be, "trt: retaining image after unwind table removal failed");
    return false;
  }
  img->unwind_registered = 0;
  unregister_image_tls(img->tls_template_slot);
  img->tls_template_slot = 0;
  if (img->base) {
    if (img->is_pe32) pe32_guest_release_by_host(img->base);
    be->release(img->base, (size_t)img->size_of_image);
    trt_mem_budget_discharge_commit(img->size_of_image);
    trt_mem_budget_discharge_va(img->size_of_image);
    img->base = nullptr;
  }
  img->pdata = nullptr;
  img->pdata_count = 0;
  return true;
}

// fail: record stage detail, release mapping, return error code
int fail(trt_image* img, const trt_backend* be, int code, const char* detail) {
  if (detail && img) {
    strncpy(img->last_detail, detail, sizeof(img->last_detail) - 1);
    img->last_detail[sizeof(img->last_detail) - 1] = 0;
  }
  char line[320];
  snprintf(line, sizeof(line), "trt: FAIL %s: %s", trt_errstr(code),
           detail ? detail : "");
  logf_be(be, line);
  if (img && be) release_image_mapping(be, img);
  return code;
}

// section target protection per PE characteristics (pre-seal everything RW;
// seal flips exec to RX)
unsigned section_prot(bool exec) { return exec ? (TRT_PROT_R | TRT_PROT_X)
                                               : (TRT_PROT_R | TRT_PROT_W); }

extern "C" const char* trt_errstr(int code) {
  switch (code) {
    case TRT_OK: return "OK";
    case TRT_ERR_BAD_DOS: return "BAD_DOS (not MZ / e_lfanew out of file)";
    case TRT_ERR_BAD_PE: return "BAD_PE (no PE signature)";
    case TRT_ERR_NOT_PE64: return "NOT_PE64 (machine/magic mismatch: neither PE64 (0x8664/0x020b) nor PE32 (0x014c/0x010b))";
    case TRT_ERR_NO_SECTIONS: return "NO_SECTIONS";
    case TRT_ERR_SIZE_OVERFLOW: return "SIZE_OVERFLOW (SizeOfImage missing or over 2 GB cap)";
    case TRT_ERR_SECTION_BOUNDS: return "SECTION_BOUNDS (section points outside file/image)";
    case TRT_ERR_NO_BASE: return "NO_BASE (fixed base required but unavailable)";
    case TRT_ERR_ALLOC: return "ALLOC (backend allocation failed)";
    case TRT_ERR_RELOC_BADTYPE: return "RELOC_BADTYPE";
    case TRT_ERR_RELOC_BOUNDS: return "RELOC_BOUNDS";
    case TRT_ERR_IMPORT: return "IMPORT (unresolvable symbol)";
    case TRT_ERR_TLS_BOUNDS: return "TLS_BOUNDS";
    case TRT_ERR_SEAL: return "SEAL (final protect failed)";
    case TRT_ERR_DELAY_IMPORT: return "DELAY_IMPORT (delay-load bind failed: PE32 trap table full)";
    case TRT_ERR_MANAGED: return "MANAGED (.NET assembly: CLR header present, no .NET Framework CLR on console)";
    case TRT_ERR_MONO: return "MONO (Mono embedding failure; see trt_mono_last_error)";
    case TRT_ERR_PE32_EXECUTION: return "PE32_EXECUTION (see interpreter diagnostics)";
    case TRT_ERR_FNA3D: return "FNA3D (FNA3D host-device handoff failure; see trt_fna3d_last_error)";
    case TRT_ERR_MAP_SEH: return "MAP_SEH (host exception during PE mapping; see detail)";
    case TRT_ERR_DOTNET_ROUTE: return "DOTNET_ROUTE (.NET 5+ layout has no runnable runtime route; see detail)";
    default: return "UNKNOWN";
  }
}

extern "C" const char* trt_seh_name(u32 code) {
  switch (code) {
    case 0x80000003u: return "breakpoint";
    case 0xc0000005u: return "access violation";
    case 0xc00000fdu: return "stack overflow";
    case 0xc0000094u: return "integer divide by zero";
    case 0xc0000095u: return "integer overflow";
    case 0xc0000008u: return "invalid handle";
    case 0xc000001du: return "illegal instruction";
    case 0xc000008cu: return "array bounds exceeded";
    case 0xc000008du: return "float denormal operand";
    case 0xc000008eu: return "float divide by zero";
    case 0xc000008fu: return "float inexact result";
    case 0xc0000090u: return "float invalid operation";
    case 0xc0000091u: return "float overflow";
    case 0xc0000092u: return "float stack check";
    case 0xc0000093u: return "float underflow";
    case 0xe06d7363u: return "C++ exception";
    case 0x80000001u: return "guard page violation";
    case 0x80000002u: return "datatype misalignment";
    case 0xc00002b5u: return "multiple floating point traps";
    case 0xc0000374u: return "heap corruption";
    default: return "host exception";
  }
}

// BAD_PE misreport fix (Stay Out #17/#19): a host SEH raised while mapping
// a PE is a fault in the mapping step, not a missing PE signature. Map it
// to TRT_ERR_MAP_SEH and carry the real exception code in the detail so the
// user (and the failure card) sees the breakpoint/access violation instead
// of a bogus "BAD_PE (no PE signature)".
extern "C" int trt_map_seh_error(u32 seh_code, u64 seh_addr, char* detail,
                                 size_t detail_size) {
  if (detail && detail_size > 0) {
    snprintf(detail, detail_size,
             "host exception 0x%08x (%s) at 0x%llx during PE mapping",
             seh_code, trt_seh_name(seh_code),
             (unsigned long long)seh_addr);
  }
  return TRT_ERR_MAP_SEH;
}

extern "C" int trt_map_pe(const trt_backend* be, const trt_resolver* rs,
                           const u8* file, size_t file_size, trt_image** out) {
  return trt_map_pe_for_dll(be, rs, file, file_size, out, nullptr);
}

static int map_pe_for_dll(const trt_backend* be, const trt_resolver* rs,
                          const u8* file, size_t file_size, trt_image** out,
                          const trt_image** exports, bool strict) {
  struct export_scope {
    const trt_image** target;
    ~export_scope() { if (target) *target = nullptr; }
  } scope{exports};
  if (!be || !rs || !file || !out || file_size < sizeof(trt_dos_header))
    return TRT_ERR_BAD_ARGS;
  *out = nullptr;

  trt_image img;
  memset(&img, 0, sizeof(img));

  // ---- 1. DOS header ----
  const trt_dos_header* dos = (const trt_dos_header*)file;
  if (rd16(file) != 0x5A4D) return fail(&img, be, TRT_ERR_BAD_DOS, "no MZ");
  u64 nt_off = dos->e_lfanew;
  if (nt_off < sizeof(trt_dos_header) || nt_off + sizeof(trt_nt_headers64) > file_size)
    return fail(&img, be, TRT_ERR_BAD_DOS, "e_lfanew out of file");

  // ---- 2. NT headers ----
  const trt_nt_headers64* nt = (const trt_nt_headers64*)(file + nt_off);
  if (rd32((const u8*)&nt->signature) != 0x00004550)
    return fail(&img, be, TRT_ERR_BAD_PE, "no PE\\0\\0");
  // M7 Phase 1: 32-bit images route to the PE32 path (same loader stages,
  // 4-byte thunks, guest-VA base, trap-address imports). Machine and magic
  // live at the same offsets in both optional headers, so these reads are
  // width-safe. (The nt_off + sizeof(nt_headers64) bound above is
  // conservative for PE32: a valid PE32 needs nt_off + 248 + 40*nsec bytes
  // anyway, so no valid PE32 is rejected by it.)
  const u16 machine = rd16((const u8*)&nt->file_header.machine);
  const u16 magic = rd16((const u8*)&nt->optional_header.magic);
  if (!strict && machine == TRT_PE_MACHINE_I386 && magic == TRT_PE_OPT32_MAGIC)
    return trt_map_pe32(be, rs, file, file_size, out);
  if (machine != TRT_PE_MACHINE_X64 || magic != TRT_PE_OPT64_MAGIC)
    return fail(&img, be, TRT_ERR_NOT_PE64, "neither PE64 (0x8664/0x020b) nor PE32 (0x014c/0x010b)");
  // Validate SizeOfOptionalHeader and NumberOfRvaAndSizes before indexing data
  // directories, mirroring PE32 so short optional headers never read section headers.
  const u16 opt_size = rd16((const u8*)&nt->file_header.size_of_optional_header);
  if (opt_size < TRT_PE64_OPT_DIRS_OFF)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "optional header < 112 bytes");
  const u32 num_dirs = rd32((const u8*)&nt->optional_header.number_of_rva_and_sizes);
  if (num_dirs > TRT_PE_NUM_DIRECTORIES ||
      (u32)opt_size < TRT_PE64_OPT_DIRS_OFF + 8u * num_dirs)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS,
                "optional header too small for data directories");
  u32 nsec = rd16((const u8*)&nt->file_header.number_of_sections);
  if (nsec == 0 || nsec > 96)
    return fail(&img, be, TRT_ERR_NO_SECTIONS, "section count 0 or >96");
  u64 size_of_image = rd32((const u8*)&nt->optional_header.size_of_image);
  u64 section_alignment = rd32((const u8*)&nt->optional_header.section_alignment);
  if (size_of_image == 0 || size_of_image > TRT_PE_MAX_IMAGE_BYTES ||
      section_alignment < 4096)
    return fail(&img, be, TRT_ERR_SIZE_OVERFLOW, "SizeOfImage/alignment insane");

  const u64 preferred = rd64((const u8*)&nt->optional_header.image_base);
  const u64 entry_rva = rd32((const u8*)&nt->optional_header.address_of_entry_point);
  const u64 size_headers = rd32((const u8*)&nt->optional_header.size_of_headers);
  trt_data_directory dirs_buf[TRT_PE_NUM_DIRECTORIES];
  memset(dirs_buf, 0, sizeof(dirs_buf));
  if (num_dirs > 0) {
    memcpy(dirs_buf, nt->optional_header.directories,
           sizeof(trt_data_directory) * num_dirs);
  }
  const trt_data_directory* dirs = dirs_buf;

  // ---- 2b. managed (.NET) assemblies ----
  // A PE with a COM descriptor (data directory 14) is a .NET assembly: its
  // entry point is a stub that jumps to mscoree.dll!_CorExeMain, and there
  // is no .NET Framework CLR on the console (no mscoree/clr.dll, no GAC,
  // no fusion, no XNA redist). Fail fast with a dedicated code instead of
  // dying later at import bind with an unexplained mscoree.dll error.
  // Deliberately NOT a STUB: binding _CorExeMain to a thunk that returns 0
  // would make the game "exit 0" silently, which is worse than failing.
  if (dirs[TRT_PE_DIR_COM_DESCRIPTOR].virtual_address != 0)
    return fail(&img, be, TRT_ERR_MANAGED,
                "managed .NET assembly (COM descriptor present); no CLR on console");

  // section headers live right after optional header, in the file
  const u8* sec_base = (const u8*)&nt->optional_header + opt_size;
  if ((size_t)(sec_base - file) + (size_t)nsec * sizeof(trt_section_header) > file_size)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "section headers out of file");

  // ---- 3. allocate ----
  const u16 file_chars = rd16((const u8*)&nt->file_header.characteristics);
  const u16 dll_chars = rd16((const u8*)&nt->optional_header.dll_characteristics);
  const bool has_relocs = dirs[TRT_PE_DIR_RELOC].virtual_address != 0 &&
                          dirs[TRT_PE_DIR_RELOC].size != 0;
  // A /DYNAMICBASE image without RELOCS_STRIPPED whose .reloc directory is empty
  // contains zero absolute fixups (pure RIP-relative code) and can safely run
  // off preferred base (critical on Xbox UWP where VirtualAllocFromApp cannot
  // guarantee arbitrary ImageBase).
  const bool can_relocate =
      has_relocs ||
      ((dll_chars & 0x0040u /*IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE*/) &&
       !(file_chars & 0x0001u /*IMAGE_FILE_RELOCS_STRIPPED*/));
  void* base = be->alloc((size_t)size_of_image, preferred);
  if (!base && can_relocate) {        // retry anywhere; relocs (if any) will fix it up
    base = be->alloc((size_t)size_of_image, 0);
    if (base) logf_be(be, "trt: preferred base unavailable, relocated");
  }
  if (!base) {
    // Class of 09 / DELTARUNE (6 mapfail:NO_BASE records): the bare detail
    // named no addresses, so telemetry could not say whether the preferred
    // base was occupied or unusable. Carry pref/size in the detail.
    char d[128];
    snprintf(d, sizeof(d), "VirtualAlloc/map failed pref=0x%llx size=0x%llx",
             (unsigned long long)preferred, (unsigned long long)size_of_image);
    return fail(&img, be, can_relocate ? TRT_ERR_ALLOC : TRT_ERR_NO_BASE, d);
  }
  // the image is real committed memory: charge SizeOfImage (commit + VA)
  // to the guest budget; a refusal releases the reservation and fails the
  // load with a named budget error instead of an uncharged image
  if (trt_mem_budget_charge_va(size_of_image) != 0) {
    be->release(base, (size_t)size_of_image);
    return fail(&img, be, TRT_ERR_ALLOC, "VA budget refused image");
  }
  if (trt_mem_budget_charge_commit(size_of_image) != 0) {
    trt_mem_budget_discharge_va(size_of_image);
    be->release(base, (size_t)size_of_image);
    return fail(&img, be, TRT_ERR_ALLOC, "memory budget refused image");
  }
  memset(base, 0, (size_t)size_of_image);

  img.base = (u8*)base;
  img.preferred_base = preferred;
  img.size_of_image = size_of_image;
  img.entry_rva = entry_rva;
  img.section_count = nsec;
  // exception directory (.pdata) — an array of RUNTIME_FUNCTION sorted by
  // BeginRva; the image copies it verbatim so unwind lookups can binary
  // search it after seal.
  {
    const u64 pd_va = dirs[TRT_PE_DIR_EXCEPTION].virtual_address;
    const u64 pd_sz = dirs[TRT_PE_DIR_EXCEPTION].size;
    if (pd_va && pd_sz >= 12 && pd_va + pd_sz <= size_of_image) {
      img.pdata = img.base + pd_va;
      img.pdata_count = (u32)(pd_sz / 12);
    }
  }

  // ---- 4. headers + sections ----
  if (size_headers > size_of_image || size_headers > file_size)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "SizeOfHeaders out of bounds");
  memcpy(img.base, file, (size_t)size_headers);

  u64 max_end = size_headers;
  for (u32 i = 0; i < nsec; ++i) {
    const trt_section_header* sh =
        (const trt_section_header*)(sec_base + (size_t)i * sizeof(trt_section_header));
    const u64 va = rd32((const u8*)&sh->virtual_address);
    const u64 vsize = rd32((const u8*)&sh->virtual_size);
    const u64 rsize = rd32((const u8*)&sh->size_of_raw_data);
    const u64 roff = rd32((const u8*)&sh->pointer_to_raw_data);
    const u64 mem_sz = vsize ? vsize : rsize;
    if (va + mem_sz > size_of_image)
      return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "section VA+VSize > SizeOfImage");
    if (rsize) {
      if (roff + rsize > file_size)
        return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "section raw data out of file");
      // SizeOfRawData is FileAlignment-padded on disk and can exceed VirtualSize
      // (and SizeOfImage) on the last section; PE loaders map at most mem_sz bytes.
      u64 copy_sz = (vsize && rsize > vsize) ? vsize : rsize;
      if (copy_sz > size_of_image - va) copy_sz = size_of_image - va;
      memcpy(img.base + va, file + roff, (size_t)copy_sz);
    }
    // BSS tail already zero from memset
    if (va + mem_sz > max_end) max_end = va + mem_sz;
    char line[96];
    snprintf(line, sizeof(line), "trt: sec[%u] %.8s va=%llx sz=%llx%s",
             i, (const char*)sh->name, (unsigned long long)va,
             (unsigned long long)vsize, (rd32((const u8*)&sh->characteristics) & TRT_SCN_MEM_EXEC) ? " exec" : "");
    logf_be(be, line);
  }
  if (max_end > size_of_image)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "sections exceed SizeOfImage");

  const u64 delta = (u64)(uintptr_t)img.base - preferred;

  // ---- 5. relocations (only when loaded off preferred base) ----
  if (delta != 0) {
    if (!can_relocate) {
      char d[160];
      snprintf(d, sizeof(d),
               "delta != 0 and no reloc directory pref=0x%llx got=0x%llx size=0x%llx",
               (unsigned long long)preferred,
               (unsigned long long)(uintptr_t)img.base,
               (unsigned long long)size_of_image);
      return fail(&img, be, TRT_ERR_NO_BASE, d);
    }
    if (!has_relocs) {
      logf_be(be, "trt: dynamic-base image has empty .reloc (0 fixups); relocated");
    } else {
      const u64 dir_va = dirs[TRT_PE_DIR_RELOC].virtual_address;
      const u64 dir_sz = dirs[TRT_PE_DIR_RELOC].size;
    if (dir_va + dir_sz > size_of_image)
      return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "reloc dir out of image");
    u64 off = 0;
    u32 n_fixed = 0;
    while (off + 8 <= dir_sz) {
      const u8* blk = img.base + dir_va + off;
      const u32 page_rva = rd32(blk);
      const u32 block_size = rd32(blk + 4);
      if (block_size < 8 || off + block_size > dir_sz)
        return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "reloc block size corrupt");
      const u32 n_entries = (block_size - 8) / 2;
      for (u32 e = 0; e < n_entries; ++e) {
        const u16 entry = rd16(blk + 8 + (size_t)e * 2);
        const u32 type = entry >> 12;
        const u32 fo = entry & 0x0FFF;
        if (type == TRT_RELOC_ABSOLUTE) continue;
        const u64 tgt_rva = page_rva + fo;
        if (tgt_rva >= size_of_image)
          return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "reloc target out of image");
        u8* p = img.base + tgt_rva;
        if (type == TRT_RELOC_DIR64) {
          if (tgt_rva + 8 > size_of_image)
            return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "reloc target out of image");
          u64 v = rd64(p); v += delta; memcpy(p, &v, 8);
        } else if (type == TRT_RELOC_HIGHLOW) {
          if (tgt_rva + 4 > size_of_image)
            return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "HIGHLOW out of image");
          u32 v = rd32(p); v += (u32)delta; memcpy(p, &v, 4);
        } else {
          char d[64]; snprintf(d, sizeof(d), "reloc type %u unsupported", type);
          return fail(&img, be, TRT_ERR_RELOC_BADTYPE, d);
        }
        ++n_fixed;
      }
      off += block_size;
    }
      img.reloc_fixups = n_fixed;
      char line[96];
      snprintf(line, sizeof(line), "trt: reloc delta=%llx fixed=%u",
               (unsigned long long)delta, n_fixed);
      logf_be(be, line);
    }
  } else {
    logf_be(be, "trt: loaded at preferred base, no reloc pass");
  }

  // An import can resolve an export from this image without executing it.
  if (exports) *exports = &img;
  // ---- 6. imports ----
  const u64 imp_va = dirs[TRT_PE_DIR_IMPORT].virtual_address;
  const u64 imp_sz = dirs[TRT_PE_DIR_IMPORT].size;
  u32 n_modules = 0, n_symbols = 0;
  if (imp_va && imp_sz) {
    if (imp_va + imp_sz > size_of_image)
      return fail(&img, be, TRT_ERR_IMPORT, "import dir out of image");
    for (u64 d = 0; d + sizeof(trt_import_descriptor) <= imp_sz;
         d += sizeof(trt_import_descriptor)) {
      const trt_import_descriptor* desc =
          (const trt_import_descriptor*)(img.base + imp_va + d);
      if (!desc->first_thunk && !desc->name) break;  // terminator
      if (!desc->name || !desc->first_thunk ||
          desc->name >= size_of_image || desc->first_thunk >= size_of_image)
        return fail(&img, be, TRT_ERR_IMPORT, "import descriptor out of image");
      if (!pe_cstr_in_image(img.base, desc->name, size_of_image, 256))
        return fail(&img, be, TRT_ERR_IMPORT, "import module name not terminated");
      const char* mod_name = (const char*)(img.base + desc->name);
      const u64 int_rva = desc->original_first_thunk ? desc->original_first_thunk
                                                     : desc->first_thunk;
      const u64 iat_rva = desc->first_thunk;
      if (int_rva >= size_of_image)
        return fail(&img, be, TRT_ERR_IMPORT, "import INT RVA out of image");
      u32 bound = 0;
      for (u64 t = iat_rva;; t += 8) {
        const u64 lt = int_rva + (t - iat_rva);
        if (t + 8 > size_of_image || lt + 8 > size_of_image)
          return fail(&img, be, TRT_ERR_IMPORT, "IAT runs off image");
        const u64 thunk = rd64(img.base + lt);
        if (thunk == 0) break;  // terminator
        const char* sym_name = nullptr;
        u16 ordinal = 0;
        if (thunk >> 63) {
          ordinal = (u16)(thunk & 0xFFFF);
        } else {
          if (thunk + 2 >= size_of_image)
            return fail(&img, be, TRT_ERR_IMPORT, "hint/name out of image");
          if (!pe_cstr_in_image(img.base, thunk + 2, size_of_image, 256))
            return fail(&img, be, TRT_ERR_IMPORT, "symbol name not terminated");
          sym_name = (const char*)(img.base + thunk + 2);
        }
        // Never synthesize engine-entrypoint imports (e.g. UnityPlayer.dll!UnityMain /
        // UnityMain2): binding them to a stub returning 0 causes Unity launcher EXEs
        // to exit 0 immediately with no error instead of reporting the missing engine DLL.
        auto is_non_synthesizable_engine_mod = [](const char* mod) -> bool {
          if (!mod) return false;
          const char* base = mod;
          for (const char* p = mod; *p; ++p) {
            if (*p == '/' || *p == '\\') base = p + 1;
          }
          auto ieq_ci = [](const char* a, const char* b) -> bool {
            while (*a && *b) {
              char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a - 'A' + 'a') : *a;
              char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b - 'A' + 'a') : *b;
              if (ca != cb) return false;
              ++a; ++b;
            }
            return *a == *b;
          };
          return ieq_ci(base, "unityplayer.dll") || ieq_ci(base, "unityplayer");
        };
        void* fn = rs->resolve(rs->user, mod_name, sym_name, ordinal);
        if (!fn) record_import_miss(mod_name, sym_name, ordinal);
        if (!fn && !strict && !trt_runtime_depot_has_source(mod_name) &&
            !is_non_synthesizable_engine_mod(mod_name)) {
          // R1: bind an honest-fail thunk (named failure at call time)
          fn = trt_dynamic_synthesize_api(mod_name, sym_name, ordinal);
        }
        if (!fn) {
          char det[224];
          char symbuf[16];
          snprintf(det, sizeof(det), "%s!%s", mod_name,
                   pe_sym_display(sym_name, ordinal, symbuf, sizeof(symbuf)));
          return fail(&img, be, TRT_ERR_IMPORT, det);
        }
        memcpy(img.base + t, &fn, 8);  // bind IAT
        {  // .151 diagnostic: log EVERY bind (was first-symbol-only),
           // so a hanging DllMain's import surface is visible.
           // .152: print the ordinal value for ordinal imports.
          char line[256];
          char symbuf[16];
          snprintf(line, sizeof(line), "trt: bind %s!%s -> %p", mod_name,
                   pe_sym_display(sym_name, ordinal, symbuf, sizeof(symbuf)),
                   fn);
          logf_be(be, line);
        }
        ++bound; ++n_symbols;
      }
      char line[160];
      snprintf(line, sizeof(line), "trt: import %s bound=%u", mod_name, bound);
      logf_be(be, line);
      ++n_modules;
    }
  } else {
    logf_be(be, "trt: no import directory");
  }
  (void)n_modules; (void)n_symbols;

  // ---- 7. TLS callbacks (collected; caller runs them after seal) ----
  const u64 tls_va = dirs[TRT_PE_DIR_TLS].virtual_address;
  if (tls_va) {
    if (tls_va + sizeof(trt_tls_directory64) > size_of_image)
      return fail(&img, be, TRT_ERR_TLS_BOUNDS, "tls dir out of image");
    const trt_tls_directory64* tls = (const trt_tls_directory64*)(img.base + tls_va);
    // A TLS directory with AddressOfCallbacks == 0 is legal (TLS data, no
    // callbacks): zero callbacks, NOT a load failure. Without this guard
    // the VA math below underflows to a huge rva and dies TLS_BOUNDS.
    if (tls->address_of_callbacks == 0) {
      img.tls_callback_count = 0;
      logf_be(be, "trt: tls dir: AddressOfCallbacks==0, no callbacks");
    } else {
      // callbacks array is addressed by VA; after relocation it points at the
      // RUNTIME image (new base + rva), so translate through the actual base —
      // NOT the preferred ImageBase. Subtracting `preferred` only worked when
      // the image loaded at its preferred base (delta==0); the first relocated
      // TLS-bearing DLL (baselib.dll inside GameAssembly's run) produced a
      // huge bogus rva and died TLS_BOUNDS. STAGE 6 run-depth found it.
      const u64 base_va = (u64)(uintptr_t)img.base;
      if ((u64)tls->address_of_callbacks < base_va)
        return fail(&img, be, TRT_ERR_TLS_BOUNDS, "tls callback array below image base");
      const u64 arr_rva = (u64)tls->address_of_callbacks - base_va;
      if (arr_rva >= size_of_image || size_of_image - arr_rva < 8)
        return fail(&img, be, TRT_ERR_TLS_BOUNDS, "tls callback array out of image");
      u64 c = arr_rva;
      for (; c <= size_of_image - 8 &&
             img.tls_callback_count < TRT_MAX_TLS_CALLBACKS; c += 8) {
        const u64 cb = rd64(img.base + c);
        if (cb == 0) break;
        if (cb < base_va)
          return fail(&img, be, TRT_ERR_TLS_BOUNDS, "tls callback below image base");
        const u64 cb_rva = cb - base_va;
        if (cb_rva >= size_of_image)
          return fail(&img, be, TRT_ERR_TLS_BOUNDS, "tls callback out of image");
        img.tls_callback_rvas[img.tls_callback_count++] = cb_rva;
      }
      // the cap is a real limit, not a silent drop: say so when entries remain
      if (img.tls_callback_count >= TRT_MAX_TLS_CALLBACKS &&
          c + 8 <= size_of_image && rd64(img.base + c) != 0) {
        char capline[128];
        snprintf(capline, sizeof(capline),
                 "trt: tls callbacks truncated at cap=%d (more entries present)",
                 TRT_MAX_TLS_CALLBACKS);
        logf_be(be, capline);
      }
    }
    char line[96];
    snprintf(line, sizeof(line), "trt: tls callbacks=%d", img.tls_callback_count);
    logf_be(be, line);

    // ---- 7b. guest TLS array (STAGE 7): Windows stores a per-thread pointer
    // to an array of module TLS blocks at gs:[0x58] (the TEB's
    // ThreadLocalStoragePointer), and the module's TLS *index* at the
    // address_of_index slot. Guest code compiled with __declspec(thread)
    // reads its block as gs:[0x58] -> array -> array[index]. Without gs
    // pointing at a TEB, the first such access faults (measured live under
    // gdb: UnityPlayer.dll DllMain, mov %gs:0x58,%rax). We build the real
    // structure: index slot = the next free TLS slot, block = the raw TLS
    // data (copy + zero-fill) in a never-freed allocation, TEB slot = the
    // array. trt_tls_set_gs_base() installs the TEB as the guest gs base
    // before the entry runs (host gs must be preserved, so the guest gs
    // base is set per-call in trt_call_guest and restored after).
    {
      struct tls_dir_full {
        u64 start, end, index_va, callbacks_va;
        u32 zero_fill, chars;
      };
      const tls_dir_full* tf = (const tls_dir_full*)(img.base + tls_va);
      const u64 base_va = (u64)(uintptr_t)img.base;
      const bool raw_range_valid =
          tf->start >= base_va && tf->end >= tf->start;
      const u64 raw_start_rva = raw_range_valid ? ((u64)tf->start - base_va) : 0;
      const u64 raw_end_rva = raw_range_valid ? ((u64)tf->end - base_va) : 0;
      const u64 raw_size =
          (raw_range_valid && raw_end_rva > raw_start_rva)
              ? (raw_end_rva - raw_start_rva)
              : 0;
      const u64 block_size = raw_size + (u64)tf->zero_fill;
      const bool index_in_image =
          tf->index_va >= base_va &&
          ((u64)tf->index_va - base_va) <= size_of_image - 4;
      const u64 index_rva =
          tf->index_va >= base_va ? ((u64)tf->index_va - base_va) : ~(u64)0;
      char probe[160];
      snprintf(probe, sizeof(probe),
               "trt: tls dir probe: start_rva=%llx end_rva=%llx index_rva=%llx zero_fill=%u block=%llu",
               (unsigned long long)raw_start_rva,
               (unsigned long long)raw_end_rva,
               (unsigned long long)index_rva, tf->zero_fill,
               (unsigned long long)block_size);
      logf_be(be, probe);
      const bool raw_in_image = !raw_size ||
          (raw_start_rva < size_of_image && raw_size <= size_of_image - raw_start_rva);
      constexpr u64 k_max_tls_block_bytes = 64ULL * 1024ULL * 1024ULL;
      if (index_in_image && raw_in_image && block_size > 0 &&
          block_size <= k_max_tls_block_bytes) {
        u32 tls_index = 0;
        const u8* raw_ptr = raw_size ? (img.base + raw_start_rva) : nullptr;
        if (trt_guest_tls_register(raw_ptr, (size_t)raw_size,
                                   (size_t)block_size, &tls_index) == 0) {
          img.guest_teb = ensure_shared_teb();
          img.tls_template_slot = tls_index + 1;
          *(u32*)(img.base + index_rva) = tls_index;
          char tline[160];
          snprintf(tline, sizeof(tline),
                   "trt: tls block size=%llu index=%u (per-thread TEB templates)",
                   (unsigned long long)block_size, tls_index);
          logf_be(be, tline);
        }
      }
    }
  }

  // ---- 8. delay imports (delay-load directory) ----
  // Games delay-load optional DLLs (d3dcompiler_47, xaudio2_9, ...) and
  // expect absence to fail at first call, not at load. Each slot is
  // armed LAZY: the IAT entry points at a per-slot trampoline, the
  // module-handle slot starts NULL, and nothing is resolved, loaded, or
  // synthesized here -- the delay DLL's DllMain runs at first call, as
  // on Windows (see delay_load.h). A missing delay DLL/proc, strict
  // mode and engine entrypoints included, never fails this load.
  if (dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address) {
    const u64 dd_va = dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address;
    const u64 dd_sz = dirs[TRT_PE_DIR_DELAY_IMPORT].size;
    u32 n_delay_mods = 0, n_delay_armed = 0, n_delay_skipped = 0;
    for (u64 d = 0; d + sizeof(trt_delayload_descriptor) <= (dd_sz ? dd_sz : 4096);
         d += sizeof(trt_delayload_descriptor)) {
      if (dd_va + d + sizeof(trt_delayload_descriptor) > size_of_image) break;
      const trt_delayload_descriptor* dd =
          (const trt_delayload_descriptor*)(img.base + dd_va + d);
      if (!dd->name_rva && !dd->iat_rva) break;  // terminator
      const int rva_based = (dd->attributes & 1u) != 0;
      // attributes bit0 set: every field is an RVA. Clear (legacy VC6-era
      // linkers): fields are VAs - the guest base (post-reloc) or the
      // preferred base (no fixups cover them). Some linkers clear the bit
      // yet still emit RVAs, so a raw value that is an in-image RVA below
      // every possible VA base is accepted as one too.
      auto to_rva = [&](u32 field) -> u64 {
        if (rva_based) return field;
        const u64 rg = (u64)field - (u64)(uintptr_t)img.base;
        if (rg < size_of_image) return rg;
        const u64 rp = (u64)field - preferred;
        if (rp < size_of_image) return rp;
        if (field < size_of_image && (u64)field < preferred) return field;
        return rp;
      };
      const u64 name_rva = to_rva(dd->name_rva);
      const u64 iat_rva = to_rva(dd->iat_rva);
      const u64 int_rva = to_rva(dd->int_rva);
      const u64 mod_rva = dd->module_handle_rva ? to_rva(dd->module_handle_rva) : 0;
      if (name_rva == 0 || iat_rva == 0 || int_rva == 0 ||
          name_rva >= size_of_image || iat_rva >= size_of_image ||
          int_rva >= size_of_image) {
        // Structurally unusable descriptor: name the fields, bind nothing,
        // leave every slot of it untouched (the guest's own lazy helper
        // still owns them) and keep loading - a delay import must never
        // be what kills the whole load.
        char bad[224];
        snprintf(bad, sizeof(bad),
                 "trt: DELAY descriptor #%u unusable (attr=%x name=%x iat=%x int=%x"
                 " -> rva name=%llx iat=%llx int=%llx image=%llx); left to the"
                 " guest's lazy delay-load helper",
                 (unsigned)(d / sizeof(trt_delayload_descriptor)), dd->attributes, dd->name_rva, dd->iat_rva,
                 dd->int_rva, (unsigned long long)name_rva,
                 (unsigned long long)iat_rva, (unsigned long long)int_rva,
                 (unsigned long long)size_of_image);
        logf_be(be, bad);
        ++n_delay_skipped;
        continue;
      }
      const char* mod_name = (const char*)(img.base + name_rva);
      const u64 name_room = size_of_image - name_rva < 256 ? size_of_image - name_rva : 256;
      if (memchr(mod_name, 0, (size_t)name_room) == nullptr) {
        char bad[160];
        snprintf(bad, sizeof(bad),
                 "trt: DELAY descriptor #%u dll name unterminated (rva=%llx);"
                 " left to the guest's lazy delay-load helper",
                 (unsigned)(d / sizeof(trt_delayload_descriptor)),
                 (unsigned long long)name_rva);
        logf_be(be, bad);
        ++n_delay_skipped;
        continue;
      }
      void** mod_slot = nullptr;
      if (mod_rva && mod_rva + 8 <= size_of_image) {
        mod_slot = (void**)(img.base + mod_rva);
        const u64 zero = 0;  // NULL until the delay DLL actually loads;
        memcpy(mod_slot, &zero, 8);  // never a fake/sentinel handle
      }
      u32 n_armed_mod = 0;
      for (u64 t = 0;; t += 8) {
        if (int_rva + t + 8 > size_of_image || iat_rva + t + 8 > size_of_image)
          break;
        const u64 thunk = rd64(img.base + int_rva + t);
        if (thunk == 0) break;
        const char* sym_name = nullptr;
        u16 ordinal = 0;
        if (thunk >> 63) {
          ordinal = (u16)(thunk & 0xFFFF);
        } else {
          if (thunk + 2 >= size_of_image) break;
          if (!pe_cstr_in_image(img.base, thunk + 2, size_of_image, 256)) break;
          sym_name = (const char*)(img.base + thunk + 2);
        }
        void** iat_slot = (void**)(img.base + iat_rva + t);
        void* tramp = delay_arm(be, rs, img.base, size_of_image, preferred,
                                dd, mod_name, sym_name, ordinal, iat_slot,
                                mod_slot);
        if (tramp) {
          memcpy(iat_slot, &tramp, 8);
          ++n_armed_mod;
          ++n_delay_armed;
        } else {
          // No trampoline page: leave the guest's own delay thunk in the
          // slot (its helper may still bind via LoadLibrary/GetProcAddress)
          // and name it. The load still succeeds.
          char symbuf[16];
          char bad[256];
          snprintf(bad, sizeof(bad),
                   "trt: DELAY %s!%s could not arm lazy trampoline "
                   "(allocation failed); left to the guest's delay helper",
                   mod_name,
                   pe_sym_display(sym_name, ordinal, symbuf, sizeof(symbuf)));
          logf_be(be, bad);
          ++n_delay_skipped;
        }
      }
      char line[160];
      snprintf(line, sizeof(line),
               "trt: DELAY import %s armed=%u (lazy, binds at first call)",
               mod_name, n_armed_mod);
      logf_be(be, line);
      ++n_delay_mods;
    }
    char line[128];
    snprintf(line, sizeof(line),
             "trt: delay imports modules=%u armed=%u skipped=%u (lazy)",
             n_delay_mods, n_delay_armed, n_delay_skipped);
    logf_be(be, line);
  }

  *out = (trt_image*)malloc(sizeof(trt_image));
  if (!*out) return fail(&img, be, TRT_ERR_ALLOC, "image struct alloc");
  memcpy(*out, &img, sizeof(img));
  char line[160];
  snprintf(line, sizeof(line),
           "trt: MAPPED base=%llx preferred=%llx size=%llx entry=%llx",
           (unsigned long long)(uintptr_t)img.base,
           (unsigned long long)preferred,
           (unsigned long long)size_of_image, (unsigned long long)entry_rva);
  logf_be(be, line);
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
  // ASan cannot see mmap-backed guest memory: every legitimate guest write
  // into its own image reads as a wild "unknown-crash" (measured: the D3D
  // surface memsets at the image base). Unpoison the whole image so ASan
  // supervises guest writes as valid memory — real overflows past the image
  // are still caught.
  if (asan_unpoison) asan_unpoison(img.base, size_of_image);
#  endif
#endif
  return TRT_OK;
}

extern "C" int trt_map_pe_for_dll(const trt_backend* be, const trt_resolver* rs,
                                  const u8* file, size_t file_size, trt_image** out,
                                  const trt_image** exports) {
  return map_pe_for_dll(be, rs, file, file_size, out, exports, false);
}

extern "C" int trt_map_pe64_for_dll_strict(const trt_backend* be, const trt_resolver* rs,
                                        const u8* file, size_t file_size, trt_image** out,
                                        const trt_image** exports) {
  return map_pe_for_dll(be, rs, file, file_size, out, exports, true);
}

// ---------------------------------------------------------------------------
// M7 Phase 1: PE32 (32-bit) mapping. Same stages as trt_map_pe, with the
// 32-bit differences called out at each stage:
//   headers:  trt_nt_headers32 (ImageBase/stack/heap are u32; dirs at +96)
//   alloc:    host mapping anywhere; the GUEST base is reserved separately
//             (preferred guest base first, else the lowest free 64 KiB slot
//             at/above 0x10000000) — relocation is a guest-space concept
//   relocs:   HIGHLOW only (DIR64 in a PE32 image is malformed); the delta
//             is guest_base - preferred, NOT host_base - preferred
//   imports:  4-byte thunks, ordinal flag bit 31; a resolved import binds
//             to a sibling export's GUEST VA or to a reserved trap address
//   TLS:      32-bit TLS directory; callbacks collected as RVAs; the TLS
//             template is RECORDED (tls_*_rva fields) and the index slot
//             left unwritten — the Phase 2 emulator assigns FS-based TLS
//   seal:     trt_seal_image handles PE32 (no .pdata unwind registration)
// LOAD-ONLY: the entry point and TLS callbacks are never called here.
// ---------------------------------------------------------------------------
extern "C" int trt_map_pe32(const trt_backend* be, const trt_resolver* rs,
                            const u8* file, size_t file_size, trt_image** out) {
  if (!be || !rs || !file || !out || file_size < sizeof(trt_dos_header))
    return TRT_ERR_BAD_ARGS;
  *out = nullptr;

  trt_image img;
  memset(&img, 0, sizeof(img));
  img.is_pe32 = 1;

  // ---- 1. DOS header ----
  const trt_dos_header* dos = (const trt_dos_header*)file;
  if (rd16(file) != 0x5A4D) return fail(&img, be, TRT_ERR_BAD_DOS, "no MZ");
  u64 nt_off = dos->e_lfanew;
  if (nt_off < sizeof(trt_dos_header) || nt_off + sizeof(trt_nt_headers32) > file_size)
    return fail(&img, be, TRT_ERR_BAD_DOS, "e_lfanew out of file");

  // ---- 2. NT headers (PE32) ----
  const trt_nt_headers32* nt = (const trt_nt_headers32*)(file + nt_off);
  if (rd32((const u8*)&nt->signature) != 0x00004550)
    return fail(&img, be, TRT_ERR_BAD_PE, "no PE\\0\\0");
  if (rd16((const u8*)&nt->file_header.machine) != TRT_PE_MACHINE_I386 ||
      rd16((const u8*)&nt->optional_header.magic) != TRT_PE_OPT32_MAGIC)
    return fail(&img, be, TRT_ERR_NOT_PE64, "not PE32 (0x014c/0x010b) on this path");
  // The optional header must at least cover its fixed part (96 bytes) plus
  // the data directories it claims; otherwise the directory reads below
  // would silently consume section-header bytes as RVAs.
  const u16 opt_size = rd16((const u8*)&nt->file_header.size_of_optional_header);
  if (opt_size < 96)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "optional header < 96 bytes");
  const u32 num_dirs = rd32((const u8*)&nt->optional_header.number_of_rva_and_sizes);
  if (num_dirs > TRT_PE_NUM_DIRECTORIES ||
      (u32)opt_size < 96 + 8 * num_dirs)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS,
                "optional header too small for data directories");
  u32 nsec = rd16((const u8*)&nt->file_header.number_of_sections);
  if (nsec == 0 || nsec > 96)
    return fail(&img, be, TRT_ERR_NO_SECTIONS, "section count 0 or >96");
  u64 size_of_image = rd32((const u8*)&nt->optional_header.size_of_image);
  u64 section_alignment = rd32((const u8*)&nt->optional_header.section_alignment);
  if (size_of_image == 0 || size_of_image > TRT_PE_MAX_IMAGE_BYTES ||
      section_alignment < 4096)
    return fail(&img, be, TRT_ERR_SIZE_OVERFLOW, "SizeOfImage/alignment insane");

  const u32 preferred32 = rd32((const u8*)&nt->optional_header.image_base);
  const u64 preferred = preferred32;
  const u64 entry_rva = rd32((const u8*)&nt->optional_header.address_of_entry_point);
  const u64 size_headers = rd32((const u8*)&nt->optional_header.size_of_headers);
  // Directories beyond number_of_rva_and_sizes do not exist: copy the
  // claimed entries into a zeroed local array so a short directory table
  // can never be misread as section-header bytes.
  trt_data_directory dirs_buf[TRT_PE_NUM_DIRECTORIES];
  memset(dirs_buf, 0, sizeof(dirs_buf));
  memcpy(dirs_buf, nt->optional_header.directories,
         sizeof(trt_data_directory) * num_dirs);
  const trt_data_directory* dirs = dirs_buf;

  // section headers live right after optional header, in the file
  const u8* sec_base = (const u8*)&nt->optional_header + opt_size;
  if ((size_t)(sec_base - file) + (size_t)nsec * sizeof(trt_section_header) > file_size)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "section headers out of file");

  // ---- 3. allocate (host) + reserve (guest) ----
  const u16 file_chars = rd16((const u8*)&nt->file_header.characteristics);
  const u16 dll_chars = rd16((const u8*)&nt->optional_header.dll_characteristics);
  const bool has_relocs = dirs[TRT_PE_DIR_RELOC].virtual_address != 0 &&
                          dirs[TRT_PE_DIR_RELOC].size != 0;
  const bool can_relocate =
      has_relocs ||
      ((dll_chars & 0x0040u /*IMAGE_DLLCHARACTERISTICS_DYNAMIC_BASE*/) &&
       !(file_chars & 0x0001u /*IMAGE_FILE_RELOCS_STRIPPED*/));
  // PE32 host allocation NEVER requests a fixed address: the host mapping
  // address is arbitrary (all fixups use the guest-VA delta, and 32-bit
  // code never executes on the host). Requesting the preferred base would
  // be actively dangerous — 0x400000 is both the classic PE32 EXE base
  // AND the Linux non-PIE load address, so a MAP_FIXED there overwrites
  // the running process (segfault, found by the Celeste.exe corpus run).
  // The guest base is reserved independently below.
  void* base = be->alloc((size_t)size_of_image, 0);
  if (!base)
    return fail(&img, be, TRT_ERR_ALLOC, "VirtualAlloc/map failed");
  if (trt_mem_budget_charge_va(size_of_image) != 0) {
    be->release(base, (size_t)size_of_image);
    return fail(&img, be, TRT_ERR_ALLOC, "VA budget refused image");
  }
  if (trt_mem_budget_charge_commit(size_of_image) != 0) {
    trt_mem_budget_discharge_va(size_of_image);
    be->release(base, (size_t)size_of_image);
    return fail(&img, be, TRT_ERR_ALLOC, "memory budget refused image");
  }
  memset(base, 0, (size_t)size_of_image);

  img.base = (u8*)base;
  img.preferred_base = preferred;
  img.size_of_image = size_of_image;
  img.entry_rva = entry_rva;
  img.section_count = nsec;

  // Guest-VA reservation: independent of the host mapping. Two DLLs that
  // share a preferred base (every 0x10000000 DLL in the Celeste corpus)
  // get distinct guest bases; the loser relocates (HIGHLOW pass below).
  u32 guest_base = 0;
  if (pe32_guest_reserve((u8*)base, size_of_image, preferred32, &guest_base) != 0)
    return fail(&img, be, TRT_ERR_ALLOC, "guest VA space exhausted (PE32)");
  img.guest_base = guest_base;
  // PE32 has no .pdata unwind tables (SEH is the FS:0 chain); leave pdata
  // null so no caller tries to register unwind ranges for this image.
  img.pdata = nullptr;
  img.pdata_count = 0;

  // ---- 4. headers + sections (section headers are width-agnostic) ----
  if (size_headers > size_of_image || size_headers > file_size)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "SizeOfHeaders out of bounds");
  memcpy(img.base, file, (size_t)size_headers);

  u64 max_end = size_headers;
  for (u32 i = 0; i < nsec; ++i) {
    const trt_section_header* sh =
        (const trt_section_header*)(sec_base + (size_t)i * sizeof(trt_section_header));
    const u64 va = rd32((const u8*)&sh->virtual_address);
    const u64 vsize = rd32((const u8*)&sh->virtual_size);
    const u64 rsize = rd32((const u8*)&sh->size_of_raw_data);
    const u64 roff = rd32((const u8*)&sh->pointer_to_raw_data);
    const u64 mem_sz = vsize ? vsize : rsize;
    if (va + mem_sz > size_of_image)
      return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "section VA+VSize > SizeOfImage");
    if (rsize) {
      if (roff + rsize > file_size)
        return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "section raw data out of file");
      u64 copy_sz = (vsize && rsize > vsize) ? vsize : rsize;
      if (copy_sz > size_of_image - va) copy_sz = size_of_image - va;
      memcpy(img.base + va, file + roff, (size_t)copy_sz);
    }
    // BSS tail already zero from memset
    if (va + mem_sz > max_end) max_end = va + mem_sz;
    char line[96];
    snprintf(line, sizeof(line), "trt: PE32 sec[%u] %.8s va=%llx sz=%llx%s",
             i, (const char*)sh->name, (unsigned long long)va,
             (unsigned long long)vsize, (rd32((const u8*)&sh->characteristics) & TRT_SCN_MEM_EXEC) ? " exec" : "");
    logf_be(be, line);
  }
  if (max_end > size_of_image)
    return fail(&img, be, TRT_ERR_SECTION_BOUNDS, "sections exceed SizeOfImage");

  // The relocation delta is a GUEST-space delta: the host mapping address
  // is invisible to guest code, so a host-side relocation needs no fixups.
  const u32 delta32 = guest_base - preferred32;

  // ---- 5. relocations (only when the guest base differs from preferred) ----
  if (delta32 != 0) {
    if (!can_relocate) {
      char d[160];
      snprintf(d, sizeof(d),
               "guest delta != 0 and no reloc directory pref=0x%x got=0x%x size=0x%llx",
               preferred32, guest_base, (unsigned long long)size_of_image);
      return fail(&img, be, TRT_ERR_NO_BASE, d);
    }
    if (!has_relocs) {
      logf_be(be, "trt: PE32 dynamic-base image has empty .reloc (0 fixups); relocated");
    } else {
      const u64 dir_va = dirs[TRT_PE_DIR_RELOC].virtual_address;
      const u64 dir_sz = dirs[TRT_PE_DIR_RELOC].size;
      if (dir_va + dir_sz > size_of_image)
        return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "reloc dir out of image");
      u64 off = 0;
      u32 n_fixed = 0;
      while (off + 8 <= dir_sz) {
        const u8* blk = img.base + dir_va + off;
        const u32 page_rva = rd32(blk);
        const u32 block_size = rd32(blk + 4);
        if (block_size < 8 || off + block_size > dir_sz)
          return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "reloc block size corrupt");
        const u32 n_entries = (block_size - 8) / 2;
        for (u32 e = 0; e < n_entries; ++e) {
          const u16 entry = rd16(blk + 8 + (size_t)e * 2);
          const u32 type = entry >> 12;
          const u32 fo = entry & 0x0FFF;
          if (type == TRT_RELOC_ABSOLUTE) continue;
          const u64 tgt_rva = page_rva + fo;
          if (tgt_rva + 4 > size_of_image)
            return fail(&img, be, TRT_ERR_RELOC_BOUNDS, "reloc target out of image");
          u8* p = img.base + tgt_rva;
          if (type == TRT_RELOC_HIGHLOW) {
            u32 v = rd32(p); v += delta32; memcpy(p, &v, 4);
          } else if (type == TRT_RELOC_DIR64) {
            return fail(&img, be, TRT_ERR_RELOC_BADTYPE,
                        "DIR64 reloc in a PE32 image (malformed)");
          } else {
            char d[64]; snprintf(d, sizeof(d), "reloc type %u unsupported", type);
            return fail(&img, be, TRT_ERR_RELOC_BADTYPE, d);
          }
          ++n_fixed;
        }
        off += block_size;
      }
      img.reloc_fixups = n_fixed;
      char line[96];
      snprintf(line, sizeof(line), "trt: PE32 reloc guest_delta=%x fixed=%u",
               delta32, n_fixed);
      logf_be(be, line);
    }
  } else {
    logf_be(be, "trt: PE32 loaded at preferred guest base, no reloc pass");
  }

  // Publish the allocated, section-mapped, relocated image to *out BEFORE
  // walking imports so circular DLL dependencies can resolve exports
  // against this in-progress image without re-entering trt_map_pe.
  *out = (trt_image*)malloc(sizeof(trt_image));
  if (!*out) return fail(&img, be, TRT_ERR_ALLOC, "image struct alloc");
  memcpy(*out, &img, sizeof(img));
  auto fail_out = [&](int code, const char* detail) -> int {
    if (*out) {
      free(*out);
      *out = nullptr;
    }
    return fail(&img, be, code, detail);
  };

  // ---- 6. imports (4-byte thunks; ordinal flag is bit 31) ----
  const u64 imp_va = dirs[TRT_PE_DIR_IMPORT].virtual_address;
  const u64 imp_sz = dirs[TRT_PE_DIR_IMPORT].size;
  u32 n_modules = 0, n_symbols = 0;
  if (imp_va && imp_sz) {
    if (imp_va + imp_sz > size_of_image)
      return fail_out(TRT_ERR_IMPORT, "import dir out of image");
    for (u64 d = 0; d + sizeof(trt_import_descriptor) <= imp_sz;
         d += sizeof(trt_import_descriptor)) {
      const trt_import_descriptor* desc =
          (const trt_import_descriptor*)(img.base + imp_va + d);
      if (!desc->first_thunk && !desc->name) break;  // terminator
      if (!desc->name || !desc->first_thunk ||
          desc->name >= size_of_image || desc->first_thunk >= size_of_image)
        return fail_out(TRT_ERR_IMPORT, "import descriptor out of image");
      if (!pe_cstr_in_image(img.base, desc->name, size_of_image, 256))
        return fail_out(TRT_ERR_IMPORT, "import module name not terminated");
      const char* mod_name = (const char*)(img.base + desc->name);
      const u64 int_rva = desc->original_first_thunk ? desc->original_first_thunk
                                                     : desc->first_thunk;
      const u64 iat_rva = desc->first_thunk;
      if (int_rva >= size_of_image)
        return fail_out(TRT_ERR_IMPORT, "import INT RVA out of image");
      u32 bound = 0;
      for (u64 t = iat_rva;; t += 4) {
        const u64 lt = int_rva + (t - iat_rva);
        if (t + 4 > size_of_image || lt + 4 > size_of_image)
          return fail_out(TRT_ERR_IMPORT, "IAT runs off image");
        const u32 thunk = rd32(img.base + lt);
        if (thunk == 0) break;  // terminator
        const char* sym_name = nullptr;
        u16 ordinal = 0;
        if (thunk & 0x80000000u) {
          ordinal = (u16)(thunk & 0xFFFF);
        } else {
          if (thunk + 2 >= size_of_image)
            return fail_out(TRT_ERR_IMPORT, "hint/name out of image");
          if (!pe_cstr_in_image(img.base, thunk + 2, size_of_image, 256))
            return fail_out(TRT_ERR_IMPORT, "symbol name not terminated");
          sym_name = (const char*)(img.base + thunk + 2);
        }
        void* fn = rs->resolve(rs->user, mod_name, sym_name, ordinal);
        if (!fn && !ordinal) fn = trt_pe32_crt_intrinsic(mod_name, sym_name);
        if (!fn) record_import_miss(mod_name, sym_name, ordinal);
        if (!fn) {
          // Keep unused gaps mappable. Stop in the interpreter if reached.
          char line[256];
          char symbuf[16];
          snprintf(line, sizeof(line),
                   "trt: PE32 import %s!%s is a NAMED GAP (guarded if reached)",
                   mod_name,
                   pe_sym_display(sym_name, ordinal, symbuf, sizeof(symbuf)));
          logf_be(be, line);
          fn = &trt_pe32_missing_import_marker;
        }
        u32 slot = 0;
        int is_trap = 0;
        if (pe32_bind_value(fn, mod_name, sym_name, ordinal, 0, &slot, &is_trap) != 0)
          return fail_out(TRT_ERR_IMPORT, "PE32 trap table full");
        memcpy(img.base + t, &slot, 4);  // bind IAT (4 bytes)
        if (is_trap) ++img.pe32_trap_count; else ++img.pe32_guestva_count;
        if (n_symbols == 0) {
          char line[256];
          char symbuf[16];
          snprintf(line, sizeof(line), "trt: PE32 bind %s!%s -> %08x%s",
                   mod_name,
                   pe_sym_display(sym_name, ordinal, symbuf, sizeof(symbuf)),
                   slot,
                   is_trap ? " (trap)" : " (guest VA)");
          logf_be(be, line);
        }
        ++bound; ++n_symbols;
      }
      char line[160];
      snprintf(line, sizeof(line), "trt: PE32 import %s bound=%u", mod_name, bound);
      logf_be(be, line);
      ++n_modules;
    }
  } else {
    logf_be(be, "trt: PE32 no import directory");
  }
  (void)n_modules; (void)n_symbols;

  // ---- 7. TLS (32-bit directory; callbacks collected as RVAs) ----
  const u64 tls_va = dirs[TRT_PE_DIR_TLS].virtual_address;
  if (tls_va) {
    if (tls_va + sizeof(trt_tls_directory32) > size_of_image)
      return fail_out(TRT_ERR_TLS_BOUNDS, "tls dir out of image");
    const trt_tls_directory32* tls = (const trt_tls_directory32*)(img.base + tls_va);
    // The TLS directory's VAs are GUEST VAs: the reloc pass above already
    // adjusted them by delta32 (when fixups cover them), so translate
    // through the guest base — never the host base.
    const u32 cb_va = tls->address_of_callbacks;
    if (cb_va == 0) {
      img.tls_callback_count = 0;
      logf_be(be, "trt: PE32 tls dir: AddressOfCallbacks==0, no callbacks");
    } else {
      if (cb_va < guest_base)
        return fail_out(TRT_ERR_TLS_BOUNDS, "tls callback array below guest base");
      const u64 arr_rva = (u64)cb_va - (u64)guest_base;
      if (arr_rva >= size_of_image || size_of_image - arr_rva < 4)
        return fail_out(TRT_ERR_TLS_BOUNDS, "tls callback array out of image");
      u64 c = arr_rva;
      for (; c <= size_of_image - 4 &&
             img.tls_callback_count < TRT_MAX_TLS_CALLBACKS; c += 4) {
        const u32 cb = rd32(img.base + c);
        if (cb == 0) break;
        if (cb < guest_base)
          return fail_out(TRT_ERR_TLS_BOUNDS, "tls callback below guest base");
        const u64 cb_rva = (u64)cb - (u64)guest_base;
        if (cb_rva >= size_of_image)
          return fail_out(TRT_ERR_TLS_BOUNDS, "tls callback out of image");
        img.tls_callback_rvas[img.tls_callback_count++] = cb_rva;
      }
      if (img.tls_callback_count >= TRT_MAX_TLS_CALLBACKS &&
          c + 4 <= size_of_image && rd32(img.base + c) != 0) {
        logf_be(be, "trt: PE32 tls callbacks truncated at cap (more entries present)");
      }
    }
    // TLS template: RECORDED for the Phase 2 emulator's FS-based TLS
    // (32-bit code reads fs:[0x2C], not gs:[0x58]). The index slot is
    // LEFT UNWRITTEN — the 64-bit gs-based TEB machinery is the wrong
    // model here, and writing a 64-bit TLS index into a 32-bit image
    // would be a lie the emulator would have to undo.
    {
      const bool has_raw =
          tls->start_address_of_raw_data != 0 || tls->end_address_of_raw_data != 0;
      const bool raw_valid = !has_raw ||
          (tls->start_address_of_raw_data >= guest_base &&
           tls->end_address_of_raw_data >= tls->start_address_of_raw_data);
      const u64 raw_start_rva = has_raw && raw_valid
          ? (u64)tls->start_address_of_raw_data - (u64)guest_base : 0;
      const u64 raw_size = has_raw && raw_valid
          ? (u64)tls->end_address_of_raw_data - (u64)tls->start_address_of_raw_data : 0;
      const bool index_valid =
          tls->address_of_index >= guest_base &&
          ((u64)tls->address_of_index - (u64)guest_base) <= size_of_image - 4;
      const bool raw_in_image = !has_raw ||
          (raw_valid && raw_start_rva <= size_of_image &&
           raw_size <= size_of_image - raw_start_rva);
      if (raw_in_image && index_valid) {
        img.tls_data_rva = (u32)raw_start_rva;
        img.tls_data_size = (u32)raw_size;
        img.tls_zero_fill = tls->size_of_zero_fill;
        img.tls_index_rva = (u32)((u64)tls->address_of_index - (u64)guest_base);
      }
    }
    char line[128];
    snprintf(line, sizeof(line),
             "trt: PE32 tls callbacks=%d data_rva=%x size=%u zerofill=%u",
             img.tls_callback_count, img.tls_data_rva, img.tls_data_size,
             img.tls_zero_fill);
    logf_be(be, line);
  }

  // ---- 8. delay imports (4-byte thunks; lazy trap, never fatal) ----
  // Same lazy discipline as the 64-bit path: the trap arms unresolved
  // (host_fn NULL, resolver captured) and the x86 dispatcher resolves on
  // first call, patching the trap. The module-handle slot starts 0 --
  // the old 0x1000 sentinel made GetProcAddress(handle) probes lie.
  // A delay import never fails the load.
  if (dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address) {
    const u64 dd_va = dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address;
    const u64 dd_sz = dirs[TRT_PE_DIR_DELAY_IMPORT].size;
    u32 n_delay_mods = 0, n_delay_armed = 0, n_delay_skipped = 0;
    for (u64 d = 0; d + sizeof(trt_delayload_descriptor) <= (dd_sz ? dd_sz : 4096);
         d += sizeof(trt_delayload_descriptor)) {
      if (dd_va + d + sizeof(trt_delayload_descriptor) > size_of_image) break;
      const trt_delayload_descriptor* dd =
          (const trt_delayload_descriptor*)(img.base + dd_va + d);
      if (!dd->name_rva && !dd->iat_rva) break;  // terminator
      const int rva_based = (dd->attributes & 1u) != 0;
      // Legacy descriptors store VAs, not RVAs. The value read from the
      // mapped image is post-reloc: a guest VA when fixups cover the
      // field, a preferred-base VA when they do not. Try the guest base
      // first, fall back to the preferred base; the bounds check below
      // rejects anything that lands outside the image either way.
      // Some linkers clear attributes bit0 yet still emit RVAs: an in-image
      // raw value below every possible VA base is accepted as an RVA.
      auto va_to_rva = [&](u32 field) -> u64 {
        if (rva_based) return field;
        const u64 rg = (u64)field - (u64)guest_base;
        if (rg < size_of_image) return rg;
        const u64 rp = (u64)field - preferred;
        if (rp < size_of_image) return rp;
        if (field < size_of_image && (u64)field < preferred &&
            (u64)field < (u64)guest_base)
          return field;
        return rp;
      };
      const u64 name_rva = va_to_rva(dd->name_rva);
      const u64 iat_rva = va_to_rva(dd->iat_rva);
      const u64 int_rva = va_to_rva(dd->int_rva);
      const u64 mod_rva = dd->module_handle_rva ? va_to_rva(dd->module_handle_rva) : 0;
      if (name_rva == 0 || iat_rva == 0 || int_rva == 0 ||
          name_rva >= size_of_image || iat_rva >= size_of_image ||
          int_rva >= size_of_image) {
        // Structurally unusable descriptor: name the fields, bind nothing,
        // leave every slot of it untouched (the guest's own lazy helper
        // still owns them) and keep loading - a delay import must never
        // be what kills the whole load.
        char bad[224];
        snprintf(bad, sizeof(bad),
                 "trt: PE32 DELAY descriptor #%u unusable (attr=%x name=%x iat=%x"
                 " int=%x -> rva name=%llx iat=%llx int=%llx image=%llx); left to"
                 " the guest's lazy delay-load helper",
                 (unsigned)(d / sizeof(trt_delayload_descriptor)), dd->attributes,
                 dd->name_rva, dd->iat_rva, dd->int_rva,
                 (unsigned long long)name_rva, (unsigned long long)iat_rva,
                 (unsigned long long)int_rva, (unsigned long long)size_of_image);
        logf_be(be, bad);
        ++n_delay_skipped;
        continue;
      }
      const char* mod_name = (const char*)(img.base + name_rva);
      const u64 name_room = size_of_image - name_rva < 256 ? size_of_image - name_rva : 256;
      if (memchr(mod_name, 0, (size_t)name_room) == nullptr) {
        char bad[160];
        snprintf(bad, sizeof(bad),
                 "trt: PE32 DELAY descriptor #%u dll name unterminated (rva=%llx);"
                 " left to the guest's lazy delay-load helper",
                 (unsigned)(d / sizeof(trt_delayload_descriptor)),
                 (unsigned long long)name_rva);
        logf_be(be, bad);
        ++n_delay_skipped;
        continue;
      }
      u32 n_armed_mod = 0;
      for (u64 t = 0;; t += 4) {
        if (int_rva + t + 4 > size_of_image || iat_rva + t + 4 > size_of_image)
          break;
        const u32 thunk = rd32(img.base + int_rva + t);
        if (thunk == 0) break;
        const char* sym_name = nullptr;
        u16 ordinal = 0;
        if (thunk & 0x80000000u) {
          ordinal = (u16)(thunk & 0xFFFF);
        } else {
          if (thunk + 2 >= size_of_image) break;
          if (!pe_cstr_in_image(img.base, thunk + 2, size_of_image, 256)) break;
          sym_name = (const char*)(img.base + thunk + 2);
        }
        u32 slot = 0;
        if (pe32_trap_alloc_delay(mod_name, sym_name, ordinal, rs, &slot) != 0) {
          // Trap table full: name it and keep loading -- a delay import
          // must never be what kills the load. The slot keeps the guest's
          // own delay thunk value.
          char symbuf[16];
          char bad[256];
          snprintf(bad, sizeof(bad),
                   "trt: PE32 DELAY %s!%s could not arm lazy trap "
                   "(trap table full); left to the guest's delay helper",
                   mod_name,
                   pe_sym_display(sym_name, ordinal, symbuf, sizeof(symbuf)));
          logf_be(be, bad);
          ++n_delay_skipped;
          continue;
        }
        memcpy(img.base + iat_rva + t, &slot, 4);
        ++img.pe32_trap_count;
        ++n_armed_mod;
        ++n_delay_armed;
      }
      // Module-handle slot starts 0 (NULL): set only when the delay DLL
      // actually loads. Never a sentinel.
      if (mod_rva && mod_rva + 4 <= size_of_image) {
        const u32 zero = 0;
        memcpy(img.base + mod_rva, &zero, 4);
      }
      char line[160];
      snprintf(line, sizeof(line),
               "trt: PE32 DELAY import %s armed=%u (lazy, binds at first call)",
               mod_name, n_armed_mod);
      logf_be(be, line);
      ++n_delay_mods;
    }
    char line[128];
    snprintf(line, sizeof(line),
             "trt: PE32 delay imports modules=%u armed=%u skipped=%u (lazy)",
             n_delay_mods, n_delay_armed, n_delay_skipped);
    logf_be(be, line);
  }

  memcpy(*out, &img, sizeof(img));
  char line[192];
  snprintf(line, sizeof(line),
           "trt: PE32 MAPPED host=%llx guest=%08x preferred=%08x size=%llx entry=%llx traps=%u guestva=%u",
           (unsigned long long)(uintptr_t)img.base, guest_base, preferred32,
           (unsigned long long)size_of_image, (unsigned long long)entry_rva,
           img.pe32_trap_count, img.pe32_guestva_count);
  logf_be(be, line);
#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
  if (asan_unpoison) asan_unpoison(img.base, size_of_image);
#  endif
#endif
  return TRT_OK;
}

// Undo the W^X seal: every section back to RW. Needed by the ONLY code path
// that writes into a sealed image -- the 32-bit legacy runner
// (trt_x86_run_cdecl), which executes on a private copy and copies the
// guest's data writes back afterwards. Writing into RX pages there is a host
// SIGSEGV, so the copy-back requires the pre-seal protection. The seal is
// re-applied immediately after, so the image is never RWX.
static const u8* mapped_section_table(const trt_image* img) {
  if (!img || !img->base || img->size_of_image < sizeof(trt_dos_header))
    return nullptr;
  const u64 nt_off = rd32(img->base + 0x3C);
  if (nt_off < sizeof(trt_dos_header) || nt_off + 24 > img->size_of_image)
    return nullptr;
  const u16 opt_size = rd16(img->base + nt_off + 20);
  const u64 sec_off = nt_off + 24 + opt_size;
  const u64 sec_bytes = (u64)img->section_count * sizeof(trt_section_header);
  if (sec_off > img->size_of_image || sec_bytes > img->size_of_image - sec_off)
    return nullptr;
  return img->base + sec_off;
}

extern "C" int trt_unseal_image(const trt_backend* be, trt_image* img) {
  if (!be || !img || !img->base) return TRT_ERR_BAD_ARGS;
  const u8* sec_base = mapped_section_table(img);
  if (!sec_base)
    return fail(img, be, TRT_ERR_SEAL, "unseal section table out of image");
  for (u32 i = 0; i < img->section_count; ++i) {
    const trt_section_header* sh =
        (const trt_section_header*)(sec_base + (size_t)i * sizeof(trt_section_header));
    const u64 va = rd32((const u8*)&sh->virtual_address);
    const u64 vsize = rd32((const u8*)&sh->virtual_size);
    const u64 rsize = rd32((const u8*)&sh->size_of_raw_data);
    u64 prot_sz = vsize ? vsize : rsize;
    if (prot_sz == 0 || va >= img->size_of_image) continue;
    if (prot_sz > img->size_of_image - va) prot_sz = img->size_of_image - va;
    if (be->protect(img->base + va, (size_t)prot_sz,
                    TRT_PROT_R | TRT_PROT_W)) {
      char d[96];
      snprintf(d, sizeof(d), "unseal protect failed on section %u", i);
      return fail(img, be, TRT_ERR_SEAL, d);
    }
  }
  return TRT_OK;
}

extern "C" int trt_protect_image(const trt_backend* be, trt_image* img) {
  if (!be || !img || !img->base) return TRT_ERR_BAD_ARGS;
  // walk section table in the mapped copy of the headers (NT headers sit at
  // e_lfanew, not at offset 0 — the DOS header occupies the page start)
  const u8* sec_base = mapped_section_table(img);
  if (!sec_base)
    return fail(img, be, TRT_ERR_SEAL, "protect section table out of image");
  for (u32 i = 0; i < img->section_count; ++i) {
    const trt_section_header* sh =
        (const trt_section_header*)(sec_base + (size_t)i * sizeof(trt_section_header));
    const u32 ch = rd32((const u8*)&sh->characteristics);
    const u64 va = rd32((const u8*)&sh->virtual_address);
    const u64 vsize = rd32((const u8*)&sh->virtual_size);
    const u64 rsize = rd32((const u8*)&sh->size_of_raw_data);
    u64 prot_sz = vsize ? vsize : rsize;
    if (prot_sz == 0 || va >= img->size_of_image) continue;
    if (prot_sz > img->size_of_image - va) prot_sz = img->size_of_image - va;
    const bool exec = (ch & TRT_SCN_MEM_EXEC) != 0;
    const unsigned prot = section_prot(exec);
    if (be->protect(img->base + va, (size_t)prot_sz, prot)) {
      char d[96];
      snprintf(d, sizeof(d), "protect failed on section %u (prot=%u)", i, prot);
      return fail(img, be, TRT_ERR_SEAL, d);
    }
  }
  logf_be(be, "trt: SEALED (W^X: code pages now RX, no RWX ever)");

  return TRT_OK;
}

extern "C" void trt_register_image_unwind(const trt_backend* be, trt_image* img) {
  if (img->is_pe32) {
    logf_be(be, "trt: PE32: no .pdata unwind (SEH is the FS:0 chain; Phase 2 owns it)");
    return;
  }
  if (!img->pdata || !img->pdata_count || img->unwind_registered) return;
  if (!be->register_unwind) {
    logf_be(be, "trt: NOTE .pdata present but backend cannot register unwind "
                 "(exceptions in guest code will be fatal)");
    return;
  }
  const int rc = be->register_unwind(img->base, img->pdata, img->pdata_count);
  img->unwind_registered = rc == 0;
  char line[128];
  snprintf(line, sizeof(line),
           "trt: unwind .pdata registered funcs=%u rc=%d (RtlAddFunctionTable)",
           img->pdata_count, rc);
  logf_be(be, line);
}

extern "C" int trt_seal_image(const trt_backend* be, trt_image* img) {
  const int rc = trt_protect_image(be, img);
  if (rc == TRT_OK) trt_register_image_unwind(be, img);
  return rc;
}

extern "C" void trt_unmap(const trt_backend* be, trt_image* img) {
  if (!be || !img) return;
  if (release_image_mapping(be, img)) free(img);
}

// ---------------------------------------------------------------------------
// Boot audit: parse import + delay-import tables IN FILE SPACE and push
// every module!symbol through the REAL resolver. No mapping, no execution,
// the file bytes are never modified. This is the offline gate for real
// games: it converts "should boot" into a measured, named list.
// ---------------------------------------------------------------------------
namespace {
// file-space RVA -> file offset (headers only; no allocation)
struct file_view {
  const u8* file;
  size_t size;
  u64 sec_off;   // file offset of section headers
  u32 nsec;
};

bool fv_rva2off(const file_view& fv, u64 rva, u64* out_off) {
  if (fv.sec_off > fv.size ||
      (u64)fv.nsec * 40ULL > fv.size - fv.sec_off)
    return false;
  for (u32 s = 0; s < fv.nsec; ++s) {
    const u8* sh = fv.file + fv.sec_off + (size_t)s * 40;
    const u64 vsize = rd32(sh + 8);
    const u64 vaddr = rd32(sh + 12);
    const u64 rawsz = rd32(sh + 16);
    const u64 raw = rd32(sh + 20);
    const u64 span = vsize ? vsize : rawsz;
    if (rva >= vaddr && rva - vaddr < span) {
      const u64 delta = rva - vaddr;
      if (delta >= rawsz) return false;  // unbacked .bss or virtual padding
      if (raw >= fv.size || delta >= fv.size - raw) return false;
      *out_off = raw + delta;
      return true;
    }
  }
  return false;
}

bool fv_cstr_bounded(const u8* file, size_t file_size, u64 off, size_t max_len) {
  if (off >= file_size) return false;
  const size_t room = std::min<size_t>(max_len, file_size - (size_t)off);
  return memchr(file + off, 0, room) != nullptr;
}
}  // namespace

using ::trt_resolve_module;

// Width-parameterized audit core: is_pe32 selects 4-byte thunks (ordinal
// flag bit 31) and the PE32 header layout; otherwise 8-byte thunks
// (ordinal flag bit 63) and PE64. The resolver is width-independent:
// bindability of a module!symbol does not depend on the caller's width.
// The audit allocates NO trap addresses (it is side-effect-free file
// inspection; traps are allocated at map time).
static int audit_imports_impl(const u8* file, size_t file_size,
                              std::vector<std::string>* missing, int is_pe32) {
  const trt_dos_header* dos = (const trt_dos_header*)file;
  const u64 nt_off = dos->e_lfanew;
  // Machine/magic were validated by the dispatcher; the optional header
  // starts at nt_off + 24 in both widths. SizeOfImage is at optional + 56
  // in both; ImageBase is at +28 (PE32, u32) vs +24 (PE64, u64).
  const u8* opt = file + nt_off + 24;
  const u16 magic = is_pe32 ? TRT_PE_OPT32_MAGIC : TRT_PE_OPT64_MAGIC;
  const u32 nsec = rd16(file + nt_off + 6);  // number_of_sections
  if (nsec == 0 || nsec > 96) return TRT_ERR_NO_SECTIONS;
  const u16 opt_size = rd16(file + nt_off + 20);
  const u32 dirs_off = is_pe32 ? TRT_PE32_OPT_DIRS_OFF : TRT_PE64_OPT_DIRS_OFF;
  if (opt_size < dirs_off || nt_off + 24 + opt_size > file_size)
    return TRT_ERR_SECTION_BOUNDS;
  const u64 size_of_image = rd32(opt + 56);
  const u64 preferred = is_pe32 ? rd32(opt + 28) : rd64(opt + 24);
  const u32 num_dirs = is_pe32 ? rd32(opt + 92) : rd32(opt + 108);
  if (num_dirs > TRT_PE_NUM_DIRECTORIES ||
      (u32)opt_size < dirs_off + 8u * num_dirs)
    return TRT_ERR_SECTION_BOUNDS;
  trt_data_directory dirs_buf[TRT_PE_NUM_DIRECTORIES];
  memset(dirs_buf, 0, sizeof(dirs_buf));
  if (num_dirs > 0) {
    memcpy(dirs_buf, trt_pe_directories(opt, magic),
           sizeof(trt_data_directory) * num_dirs);
  }
  const trt_data_directory* dirs = dirs_buf;
  // Managed (.NET) assemblies never reach import bind: the CLR header is
  // the verdict.
  if (dirs[TRT_PE_DIR_COM_DESCRIPTOR].virtual_address != 0)
    return TRT_ERR_MANAGED;
  const u64 sec_off = nt_off + 24 + opt_size;
  if (sec_off > file_size || (u64)nsec * 40ULL > file_size - sec_off)
    return TRT_ERR_SECTION_BOUNDS;
  file_view fv{file, file_size, sec_off, nsec};

  // the real resolver — identical to trt_map_pe's import bind
  trt_resolver rs;
  trt_resolver_default(&rs);

  u64 total = 0, resolved = 0;
  char line[256];

  // ---- regular imports (these are hard: the loader fails the map) ----
  const u64 imp_va = dirs[TRT_PE_DIR_IMPORT].virtual_address;
  const u64 imp_sz = dirs[TRT_PE_DIR_IMPORT].size;
  if (imp_va && imp_sz) {
    for (u64 d = 0; d + sizeof(trt_import_descriptor) <= imp_sz;
         d += sizeof(trt_import_descriptor)) {
      u64 doff;
      if (!fv_rva2off(fv, imp_va + d, &doff)) break;
      if (doff + sizeof(trt_import_descriptor) > file_size) break;
      const trt_import_descriptor desc = [&] {
        trt_import_descriptor v;
        memcpy(&v, file + doff, sizeof(v));
        return v;
      }();
      if (!desc.first_thunk && !desc.name) break;
      u64 name_off;
      if (!desc.name || !fv_rva2off(fv, desc.name, &name_off)) {
        missing->push_back("<bad>DLL-name-unreadable");
        continue;
      }
      if (!fv_cstr_bounded(file, file_size, name_off, 256)) break;
      const char* mod_name = (const char*)(file + name_off);
      const u32 ilt_rva = desc.original_first_thunk ? desc.original_first_thunk
                                                    : desc.first_thunk;
      const u64 stride = is_pe32 ? 4 : 8;
      for (u64 t = 0;; t += stride) {
        u64 toff;
        if (!fv_rva2off(fv, ilt_rva + t, &toff)) break;
        if (toff + stride > file_size) break;
        const u64 thunk = is_pe32 ? rd32(file + toff) : rd64(file + toff);
        if (thunk == 0) break;
        const char* sym_name = nullptr;
        u16 ordinal = 0;
        if (is_pe32 ? (thunk & 0x80000000u) : (thunk >> 63)) {
          ordinal = (u16)(thunk & 0xFFFF);
        } else {
          u64 hoff;
          if (!fv_rva2off(fv, thunk & 0x7fffffffULL, &hoff) ||
              hoff + 2 >= file_size ||
              !fv_cstr_bounded(file, file_size, hoff + 2, 256))
            break;
          sym_name = (const char*)(file + hoff + 2);
        }
        ++total;
        // resolve WITHOUT a system loader (the console g_system_load is
        // set at runtime; offline we audit bridges + module defaults)
        void* fn = trt_resolve_module(nullptr, mod_name, sym_name, ordinal);
        if (fn) {
          ++resolved;
        } else {
          snprintf(line, sizeof(line), "%s!%s", mod_name,
                   sym_name ? sym_name : "#ordinal");
          missing->push_back(line);
        }
      }
    }
  }

  // ---- delay imports (soft: the loader stubs these fail-visibly) ----
  const u64 dd_va = dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address;
  const u64 dd_sz = dirs[TRT_PE_DIR_DELAY_IMPORT].size;
  if (dd_va && dd_sz) {
    u64 delay_missing = 0;
    for (u64 d = 0; d + sizeof(trt_delayload_descriptor) <= (dd_sz ? dd_sz : 4096);
         d += sizeof(trt_delayload_descriptor)) {
      u64 doff;
      if (!fv_rva2off(fv, dd_va + d, &doff)) break;
      if (doff + sizeof(trt_delayload_descriptor) > file_size) break;
      trt_delayload_descriptor dd;
      memcpy(&dd, file + doff, sizeof(dd));
      if (!dd.name_rva && !dd.iat_rva) break;
      const int rva_based = (dd.attributes & 1u) != 0;
      const u64 name_rva = rva_based ? dd.name_rva
                                     : (u64)dd.name_rva - preferred;
      const u64 int_rva = rva_based ? dd.int_rva
                                    : (u64)dd.int_rva - preferred;
      u64 name_off;
      if (name_rva == 0 || name_rva >= size_of_image ||
          !fv_rva2off(fv, name_rva, &name_off) ||
          !fv_cstr_bounded(file, file_size, name_off, 256))
        break;
      const char* mod_name = (const char*)(file + name_off);
      const u64 stride = is_pe32 ? 4 : 8;
      for (u64 t = 0;; t += stride) {
        u64 toff;
        if (!fv_rva2off(fv, int_rva + t, &toff)) break;
        if (toff + stride > file_size) break;
        const u64 thunk = is_pe32 ? rd32(file + toff) : rd64(file + toff);
        if (thunk == 0) break;
        const char* sym_name = nullptr;
        u16 ordinal = 0;
        if (is_pe32 ? (thunk & 0x80000000u) : (thunk >> 63)) {
          ordinal = (u16)(thunk & 0xFFFF);
        } else {
          u64 hoff;
          if (!fv_rva2off(fv, thunk & 0x7fffffffULL, &hoff) ||
              hoff + 2 >= file_size ||
              !fv_cstr_bounded(file, file_size, hoff + 2, 256))
            break;
          sym_name = (const char*)(file + hoff + 2);
        }
        ++total;
        // delay imports get fail-visible stubs at load: never a boot blocker
        if (trt_resolve_module(nullptr, mod_name, sym_name, ordinal))
          ++resolved;
        else
          ++delay_missing;
      }
    }
    if (delay_missing) {
      snprintf(line, sizeof(line),
               "(delay imports unresolved: %llu — stubbed fail-visible at "
               "load, not boot-blocking)",
               (unsigned long long)delay_missing);
      missing->push_back(line);
    }
  }

  snprintf(line, sizeof(line), "audit%s: %llu/%llu imports resolve",
           is_pe32 ? " (PE32)" : "",
           (unsigned long long)resolved, (unsigned long long)total);
  trt_core_log(line);
  return TRT_OK;
}

extern "C" int trt_audit_imports(const u8* file, size_t file_size,
                                  void* missing_out) {
  if (!file || file_size < sizeof(trt_dos_header) || !missing_out)
    return TRT_ERR_BAD_ARGS;
  std::vector<std::string>* missing = (std::vector<std::string>*)missing_out;
  missing->clear();

  const trt_dos_header* dos = (const trt_dos_header*)file;
  if (rd16(file) != 0x5A4D) return TRT_ERR_BAD_DOS;
  const u64 nt_off = dos->e_lfanew;
  if (nt_off < sizeof(trt_dos_header) || nt_off + sizeof(trt_nt_headers64) > file_size)
    return TRT_ERR_BAD_DOS;
  const trt_nt_headers64* nt = (const trt_nt_headers64*)(file + nt_off);
  if (rd32((const u8*)&nt->signature) != 0x00004550) return TRT_ERR_BAD_PE;
  const u16 machine = rd16((const u8*)&nt->file_header.machine);
  const u16 magic = rd16((const u8*)&nt->optional_header.magic);
  if (machine == TRT_PE_MACHINE_X64 && magic == TRT_PE_OPT64_MAGIC)
    return audit_imports_impl(file, file_size, missing, 0);
  if (machine == TRT_PE_MACHINE_I386 && magic == TRT_PE_OPT32_MAGIC)
    return audit_imports_impl(file, file_size, missing, 1);
  return TRT_ERR_NOT_PE64;
}

// ---------------------------------------------------------------------------
// Universal engine: import-surface enumeration (Phase 2)
// ---------------------------------------------------------------------------
// Reads a PE file from disk and fills a bounded trt_universal_profile with
// one entry per importable symbol (direct + delay-load). Module/symbol names
// are lower-cased; entries are sorted by module, symbol, ordinal. Read-only:
// no mapping, no execution, the file bytes are never modified. This is the
// "pull APIs" feed for the universal engine / PC-to-Xbox translator.
// ---------------------------------------------------------------------------
extern "C" int trt_pe_enumerate_imports(const char* path,
                                        trt_universal_profile* up,
                                        uint32_t up_cap) {
  if (!path || !path[0] || !up || up_cap == 0) return -1;
  memset(up, 0, sizeof(*up));

  std::ifstream f(path, std::ios::binary);
  if (!f) return -1;
  std::vector<u8> buf((std::istreambuf_iterator<char>(f)),
                      std::istreambuf_iterator<char>());
  if (buf.size() < sizeof(trt_dos_header)) return -1;
  const u8* file = buf.data();
  const size_t file_size = buf.size();

  const trt_dos_header* dos = (const trt_dos_header*)file;
  if (rd16(file) != 0x5A4D) return -1;
  const u64 nt = (u64)dos->e_lfanew;
  if (nt < sizeof(trt_dos_header) || nt + 24 > file_size) return -1;
  if (rd32(file + nt) != 0x00004550u) return -1;
  const u16 machine = rd16(file + nt + 4);
  const u32 nsec = rd16(file + nt + 6);
  const u16 opt_size = rd16(file + nt + 20);
  if (nsec == 0 || nsec > 96) return -1;
  if (opt_size < TRT_PE64_OPT_DIRS_OFF || nt + 24 + opt_size > file_size) return -1;
  const u8* opt = file + nt + 24;
  const u16 magic = rd16(opt);
  if (machine != TRT_PE_MACHINE_X64 || magic != TRT_PE_OPT64_MAGIC)
    return -1;  // PE32 support joins in Phase 3
  const u64 preferred = rd64(opt + 24);
  const u32 size_of_image = rd32(opt + 56);
  const u32 num_dirs = rd32(opt + 108);
  if (num_dirs > TRT_PE_NUM_DIRECTORIES ||
      (u32)opt_size < TRT_PE64_OPT_DIRS_OFF + 8u * num_dirs)
    return -1;
  trt_data_directory dirs_buf[TRT_PE_NUM_DIRECTORIES];
  memset(dirs_buf, 0, sizeof(dirs_buf));
  if (num_dirs > 0) {
    memcpy(dirs_buf, trt_pe_directories(opt, magic),
           sizeof(trt_data_directory) * num_dirs);
  }
  const trt_data_directory* dirs = dirs_buf;

  const u64 sec_off = nt + 24 + opt_size;
  if (sec_off > file_size || (u64)nsec * 40ULL > file_size - sec_off) return -1;
  file_view fv{file, file_size, sec_off, nsec};

  up->machine = machine;
  up->is_managed = (dirs[TRT_PE_DIR_COM_DESCRIPTOR].virtual_address != 0);

  auto ub_lower = [](char c) -> char {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
  };
  auto ub_copy = [&](char* dst, uint32_t cap, const char* src) {
    const size_t n = std::min((size_t)(cap - 1), strnlen(src, 255));
    for (size_t i = 0; i < n; ++i) dst[i] = ub_lower(src[i]);
    dst[n] = '\0';
    return n;
  };

  std::string cur_mod;
  auto add_imp = [&](const char* sym, uint16_t ord, size_t sym_off) {
    if (up->import_count >= up_cap) return;
    trt_universal_import* imp = &up->imports[up->import_count];
    memset(imp, 0, sizeof(*imp));
    if (sym) {
      const size_t sl = ub_copy(imp->symbol, sizeof(imp->symbol), sym);
      ub_copy(imp->module, sizeof(imp->module), cur_mod.c_str());
      imp->symbol_offset = (sym_off >= file_size) ? 0 : (uint32_t)sym_off;
      imp->name_len = (uint32_t)sl;
    } else {
      ub_copy(imp->module, sizeof(imp->module), cur_mod.c_str());
      imp->name_len = (uint32_t)strnlen(imp->module, sizeof(imp->module));
      imp->ordinal = ord;
    }
    up->import_count++;
  };

  // Walk an INT thunk stream at RVA `tbase`; one entry per symbol; stops at
  // the terminator (0) or on any read failure.
  auto walk_thunks = [&](u64 tbase) {
    for (u64 t = 0;; t += 8) {
      u64 toff;
      if (!fv_rva2off(fv, tbase + t, &toff)) break;
      if (toff + 8 > file_size) break;
      const u64 thunk = rd64(file + toff);
      if (thunk == 0) break;
      if (thunk & 0x8000000000000000ULL) {
        add_imp(nullptr, (uint16_t)(thunk & 0xFFFFULL), 0);
      } else {
        u64 hoff;
        if (!fv_rva2off(fv, thunk & 0x7fffffffffffULL, &hoff) ||
            hoff + 2 >= file_size ||
            !fv_cstr_bounded(file, file_size, hoff + 2, 255))
          break;
        add_imp((const char*)(file + hoff + 2), 0, hoff + 2);
      }
    }
  };

  // ---- direct imports (IMAGE_DIRECTORY_ENTRY_IMPORT = 1) ----
  const u32 imp_rva = dirs[TRT_PE_DIR_IMPORT].virtual_address;
  const u64 imp_sz = dirs[TRT_PE_DIR_IMPORT].size;
  for (u64 d = 0; d + sizeof(trt_import_descriptor) <= imp_sz;
       d += sizeof(trt_import_descriptor)) {
    u64 doff;
    if (!fv_rva2off(fv, imp_rva + d, &doff) ||
        doff + sizeof(trt_import_descriptor) > file_size)
      break;
    const trt_import_descriptor* desc =
        (const trt_import_descriptor*)(file + doff);
    if (!desc->name && !desc->original_first_thunk && !desc->first_thunk) break;
    u64 name_off;
    if (!fv_rva2off(fv, desc->name, &name_off) || name_off >= file_size)
      continue;
    char mod[256] = {0};
    const size_t cap = std::min((size_t)255, file_size - name_off);
    size_t n = 0;
    while (n < cap && file[name_off + n] != '\0') {
      mod[n] = (char)file[name_off + n];
      ++n;
    }
    mod[n] = '\0';
    if (!mod[0]) continue;
    cur_mod = mod;
    const u32 ilt_rva =
        desc->original_first_thunk ? desc->original_first_thunk
                                   : desc->first_thunk;
    if (ilt_rva) walk_thunks(ilt_rva);
  }

  // ---- delay imports (IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT = 13) ----
  const u32 dl_rva = dirs[TRT_PE_DIR_DELAY_IMPORT].virtual_address;
  const u64 dl_sz = dirs[TRT_PE_DIR_DELAY_IMPORT].size;
  for (u64 d = 0; d + sizeof(trt_delayload_descriptor) <= dl_sz;
       d += sizeof(trt_delayload_descriptor)) {
    u64 doff;
    if (!fv_rva2off(fv, dl_rva + d, &doff) ||
        doff + sizeof(trt_delayload_descriptor) > file_size)
      break;
    const trt_delayload_descriptor* dd =
        (const trt_delayload_descriptor*)(file + doff);
    if (!dd->name_rva && !dd->iat_rva && !dd->int_rva) break;
    if (!(dd->attributes & 1u) || !dd->name_rva) continue;  // RVA-based only
    const bool rva_based = (dd->attributes & 1u) != 0;
    const u64 name_rva = rva_based ? dd->name_rva : dd->name_rva - preferred;
    if (name_rva >= size_of_image) break;
    u64 name_off;
    if (!fv_rva2off(fv, name_rva, &name_off) || name_off >= file_size) break;
    char mod[256] = {0};
    const size_t cap = std::min((size_t)255, file_size - name_off);
    size_t n = 0;
    while (n < cap && file[name_off + n] != '\0') {
      mod[n] = (char)file[name_off + n];
      ++n;
    }
    mod[n] = '\0';
    if (!mod[0]) continue;
    cur_mod = mod;
    const u64 int_rva = rva_based ? dd->int_rva : dd->int_rva - preferred;
    if (int_rva) walk_thunks(int_rva);
  }

  std::sort(up->imports, up->imports + up->import_count,
            [](const trt_universal_import& a, const trt_universal_import& b) {
              const int c = strcmp(a.module, b.module);
              if (c) return c < 0;
              const int cs = strcmp(a.symbol, b.symbol);
              if (cs) return cs < 0;
              return a.ordinal < b.ordinal;
            });
  return (int)up->import_count;
}
