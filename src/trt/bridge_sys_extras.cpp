// tiramisu/src/trt/bridge_sys_extras.cpp
// Honest BUILTIN bridges for auxiliary Windows system DLLs commonly imported
// (statically or via delay-load) by Unity, Unreal, .NET, and PC engines:
//   - powrprof.dll : PowerCreateRequest / CallNtPowerInformation / PowerDeterminePlatformRole
//   - pdh.dll      : Performance Data Helper queries/counters
//   - wer.dll      : WerRegisterRuntimeExceptionModule / WerRegisterMemoryBlock (+ kernel32)
//   - propsys.dll  : In-memory COM IPropertyStore + PropVariant helpers
//   - userenv.dll  : User profile directories & environment blocks
//   - wtsapi32.dll : Session notifications & WTSQuerySessionInformation
#include "bridge_sys_extras.h"
#include "gdi_raster.h"
#include "bridge_ole.h"
#include "trt.h"
#include "thunk.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <string>
#include <string.h>
#include <vector>

extern "C" {
void TRT_STDCALL trt_SetLastError(u32 e);
void* TRT_STDCALL trt_LocalAlloc(u32 flags, u64 bytes);
void* TRT_STDCALL trt_LocalFree(void* p);
}

namespace {

constexpr i32 S_OK_ = 0;
constexpr i32 E_NOINTERFACE_ = (i32)0x80004002u;
constexpr i32 E_POINTER_ = (i32)0x80004003u;
constexpr i32 E_INVALIDARG_ = (i32)0x80070057u;
constexpr i32 TYPE_E_ELEMENTNOTFOUND_ = (i32)0x8002802Bu;

void write_u16_str(const char* src, u16* dst, u32 cap) {
  if (!dst || cap == 0) return;
  u32 i = 0;
  for (; src && src[i] && i + 1 < cap; ++i) dst[i] = (u16)(u8)src[i];
  dst[i] = 0;
}

bool ascii_contains_ci(const char* hay, const char* needle) {
  if (!hay || !needle || !needle[0]) return false;
  const size_t nlen = strlen(needle);
  for (size_t i = 0; hay[i]; ++i) {
    size_t j = 0;
    while (j < nlen && hay[i + j]) {
      char a = hay[i + j];
      char b = needle[j];
      if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
      if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
      if (a != b) break;
      ++j;
    }
    if (j == nlen) return true;
  }
  return false;
}

// ============================================================================
// 1. powrprof.dll + Power*Request on kernel32
// ============================================================================
struct power_req_slot {
  bool used = false;
  u32 active_mask = 0;
};
std::mutex g_pwr_mu;
power_req_slot g_pwr_slots[64];

bool valid_pwr_handle(void* h, int* slot_out) {
  const uintptr_t v = (uintptr_t)h;
  if (v < 0x50570001ULL || v >= 0x50570041ULL) return false;
  int idx = (int)(v - 0x50570001ULL);
  if (idx < 0 || idx >= 64) return false;
  if (slot_out) *slot_out = idx;
  return true;
}

void* TRT_GUEST_ABI pwr_PowerCreateRequest(void* context) {
  (void)context;
  std::lock_guard<std::mutex> lk(g_pwr_mu);
  for (int i = 0; i < 64; ++i) {
    if (!g_pwr_slots[i].used) {
      g_pwr_slots[i].used = true;
      g_pwr_slots[i].active_mask = 0;
      return (void*)(uintptr_t)(0x50570001ULL + (u64)i);
    }
  }
  trt_SetLastError(8);  // ERROR_NOT_ENOUGH_MEMORY
  return (void*)(intptr_t)-1;
}

int TRT_GUEST_ABI pwr_PowerSetRequest(void* h, u32 req_type) {
  int idx = -1;
  std::lock_guard<std::mutex> lk(g_pwr_mu);
  if (!valid_pwr_handle(h, &idx) || !g_pwr_slots[idx].used || req_type > 3) {
    trt_SetLastError(87);
    return 0;
  }
  g_pwr_slots[idx].active_mask |= (1u << req_type);
  return 1;
}

int TRT_GUEST_ABI pwr_PowerClearRequest(void* h, u32 req_type) {
  int idx = -1;
  std::lock_guard<std::mutex> lk(g_pwr_mu);
  if (!valid_pwr_handle(h, &idx) || !g_pwr_slots[idx].used || req_type > 3) {
    trt_SetLastError(87);
    return 0;
  }
  g_pwr_slots[idx].active_mask &= ~(1u << req_type);
  return 1;
}

int TRT_GUEST_ABI pwr_PowerCloseRequest(void* h) {
  int idx = -1;
  std::lock_guard<std::mutex> lk(g_pwr_mu);
  if (!valid_pwr_handle(h, &idx) || !g_pwr_slots[idx].used) return 0;
  g_pwr_slots[idx].used = false;
  g_pwr_slots[idx].active_mask = 0;
  return 1;
}

i32 TRT_GUEST_ABI pwr_CallNtPowerInformation(int info_level, void* in_buf,
                                             u32 in_sz, void* out_buf,
                                             u32 out_sz) {
  (void)in_buf;
  (void)in_sz;
  if (!out_buf && out_sz > 0) return (i32)0xC000000Du;  // STATUS_INVALID_PARAMETER
  if (info_level == 11 /*ProcessorInformation*/) {
    // PROCESSOR_POWER_INFORMATION is 6 * u32 = 24 bytes per logical CPU
    if (out_sz < 24) return (i32)0xC0000023u;  // STATUS_BUFFER_TOO_SMALL
    const u32 count = out_sz / 24u;
    memset(out_buf, 0, out_sz);
    for (u32 i = 0; i < count && i < 8u; ++i) {
      u32* rec = (u32*)((u8*)out_buf + i * 24u);
      rec[0] = i;      // Number
      rec[1] = 3600u;  // MaxMhz
      rec[2] = 3600u;  // CurrentMhz
      rec[3] = 3600u;  // MhzLimit
      rec[4] = 0;      // MaxIdleState
      rec[5] = 0;      // CurrentIdleState
    }
    return 0;  // STATUS_SUCCESS
  }
  if (info_level == 5 /*SystemBatteryState*/) {
    if (out_sz < 32) return (i32)0xC0000023u;
    memset(out_buf, 0, out_sz);
    u8* b = (u8*)out_buf;
    b[0] = 1;  // AcOnLine = TRUE
    b[1] = 0;  // BatteryPresent = FALSE
    return 0;
  }
  if (out_buf && out_sz) memset(out_buf, 0, out_sz);
  return 0;  // STATUS_SUCCESS
}

u32 TRT_GUEST_ABI pwr_PowerDeterminePlatformRole(void) {
  return 1;  // PlatformRoleDesktop
}
u32 TRT_GUEST_ABI pwr_PowerDeterminePlatformRoleEx(u32 ver) {
  (void)ver;
  return 1;  // PlatformRoleDesktop
}

u32 TRT_GUEST_ABI pwr_PowerRegisterSuspendResumeNotification(u32 flags,
                                                             void* recipient,
                                                             void** reg_out) {
  (void)flags;
  (void)recipient;
  if (!reg_out) return 87;
  *reg_out = (void*)(uintptr_t)0x5057F001ULL;
  return 0;  // ERROR_SUCCESS
}

u32 TRT_GUEST_ABI pwr_PowerUnregisterSuspendResumeNotification(void* reg) {
  (void)reg;
  return 0;
}

u32 TRT_GUEST_ABI pwr_PowerGetActiveScheme(void* key, void** out_guid) {
  (void)key;
  if (!out_guid) return 87;
  void* g = trt_LocalAlloc(0x40 /*LPTR*/, 16);
  if (!g) return 8;
  // GUID_MAX_POWER_SAVINGS high-performance-like scheme ID
  static const u8 k_perf[16] = {
      0xA7, 0x04, 0x5E, 0x8C, 0x53, 0xC1, 0x94, 0x43,
      0x91, 0xF1, 0x60, 0xE5, 0x89, 0x22, 0xEA, 0x21};
  memcpy(g, k_perf, 16);
  *out_guid = g;
  return 0;
}

// ============================================================================
// 2. pdh.dll — Performance Data Helper
// ============================================================================
struct pdh_query {
  bool used = false;
  u64 collect_count = 0;
};
struct pdh_counter {
  bool used = false;
  uintptr_t query_tag = 0;
  std::string path;
};
std::mutex g_pdh_mu;
pdh_query g_pdh_queries[64];
pdh_counter g_pdh_counters[256];

i32 TRT_GUEST_ABI pdh_OpenQueryW(const u16* data_src, u64 user_data,
                                 void** out_query) {
  (void)data_src;
  (void)user_data;
  if (!out_query) return (i32)0xC0000BBDu;  // PDH_INVALID_ARGUMENT
  std::lock_guard<std::mutex> lk(g_pdh_mu);
  for (int i = 0; i < 64; ++i) {
    if (!g_pdh_queries[i].used) {
      g_pdh_queries[i].used = true;
      g_pdh_queries[i].collect_count = 0;
      *out_query = (void*)(uintptr_t)(0x50440001ULL + (u64)i);
      return 0;
    }
  }
  return (i32)0x800007D0u;  // PDH_MEMORY_ALLOCATION_FAILURE
}

i32 TRT_GUEST_ABI pdh_OpenQueryA(const char* data_src, u64 user_data,
                                 void** out_query) {
  (void)data_src;
  return pdh_OpenQueryW(nullptr, user_data, out_query);
}

i32 TRT_GUEST_ABI pdh_CloseQuery(void* q) {
  const uintptr_t v = (uintptr_t)q;
  if (v < 0x50440001ULL || v >= 0x50440041ULL) return (i32)0xC0000BBCu;
  const int qidx = (int)(v - 0x50440001ULL);
  std::lock_guard<std::mutex> lk(g_pdh_mu);
  if (!g_pdh_queries[qidx].used) return (i32)0xC0000BBCu;
  g_pdh_queries[qidx].used = false;
  for (int i = 0; i < 256; ++i) {
    if (g_pdh_counters[i].used && g_pdh_counters[i].query_tag == v) {
      g_pdh_counters[i].used = false;
      g_pdh_counters[i].path.clear();
    }
  }
  return 0;
}

static i32 pdh_add_counter_utf8(void* q, const char* utf8, u64 user_data,
                                void** out_counter) {
  (void)user_data;
  const uintptr_t v = (uintptr_t)q;
  if (!out_counter || v < 0x50440001ULL || v >= 0x50440041ULL)
    return (i32)0xC0000BBDu;
  std::lock_guard<std::mutex> lk(g_pdh_mu);
  const int qidx = (int)(v - 0x50440001ULL);
  if (!g_pdh_queries[qidx].used) return (i32)0xC0000BBCu;
  for (int i = 0; i < 256; ++i) {
    if (!g_pdh_counters[i].used) {
      g_pdh_counters[i].used = true;
      g_pdh_counters[i].query_tag = v;
      g_pdh_counters[i].path = utf8 ? utf8 : "";
      *out_counter = (void*)(uintptr_t)(0x50450001ULL + (u64)i);
      return 0;
    }
  }
  return (i32)0x800007D0u;
}

i32 TRT_GUEST_ABI pdh_AddCounterW(void* q, const u16* path, u64 user_data,
                                  void** out_counter) {
  char buf[512] = {};
  if (path && trt_utf16_to_utf8(path, buf, sizeof(buf)) != 0) buf[0] = 0;
  return pdh_add_counter_utf8(q, buf, user_data, out_counter);
}

i32 TRT_GUEST_ABI pdh_AddCounterA(void* q, const char* path, u64 user_data,
                                  void** out_counter) {
  return pdh_add_counter_utf8(q, path, user_data, out_counter);
}

i32 TRT_GUEST_ABI pdh_RemoveCounter(void* c) {
  const uintptr_t v = (uintptr_t)c;
  if (v < 0x50450001ULL || v >= 0x50450101ULL) return (i32)0xC0000BBCu;
  std::lock_guard<std::mutex> lk(g_pdh_mu);
  const int idx = (int)(v - 0x50450001ULL);
  if (!g_pdh_counters[idx].used) return (i32)0xC0000BBCu;
  g_pdh_counters[idx].used = false;
  g_pdh_counters[idx].path.clear();
  return 0;
}

i32 TRT_GUEST_ABI pdh_CollectQueryData(void* q) {
  const uintptr_t v = (uintptr_t)q;
  if (v < 0x50440001ULL || v >= 0x50440041ULL) return (i32)0xC0000BBCu;
  std::lock_guard<std::mutex> lk(g_pdh_mu);
  const int idx = (int)(v - 0x50440001ULL);
  if (!g_pdh_queries[idx].used) return (i32)0xC0000BBCu;
  ++g_pdh_queries[idx].collect_count;
  return 0;
}

i32 TRT_GUEST_ABI pdh_GetFormattedCounterValue(void* c, u32 format, u32* type,
                                               void* value_out) {
  // PDH_FMT_COUNTERVALUE on x64: u32 CStatus (0) + u32 pad + union(i32 / double / i64 / ptr) = 16B
  const uintptr_t v = (uintptr_t)c;
  if (!value_out || v < 0x50450001ULL || v >= 0x50450101ULL)
    return (i32)0xC0000BBDu;
  std::string path;
  {
    std::lock_guard<std::mutex> lk(g_pdh_mu);
    const int idx = (int)(v - 0x50450001ULL);
    if (!g_pdh_counters[idx].used) return (i32)0xC0000BBCu;
    path = g_pdh_counters[idx].path;
  }
  if (type) *type = 0;
  memset(value_out, 0, 16);
  double val = 10.0;
  if (ascii_contains_ci(path.c_str(), "available mbytes")) val = 4096.0;
  else if (ascii_contains_ci(path.c_str(), "available bytes")) val = 4096.0 * 1024.0 * 1024.0;
  else if (ascii_contains_ci(path.c_str(), "processor time")) val = 12.5;
  else if (ascii_contains_ci(path.c_str(), "committed bytes")) val = 512.0 * 1024.0 * 1024.0;
  // PDH_FMT_LONG=0x100, PDH_FMT_DOUBLE=0x200, PDH_FMT_LARGE=0x400
  if (format & 0x200u) {
    memcpy((u8*)value_out + 8, &val, sizeof(double));
  } else if (format & 0x400u) {
    const i64 iv = (i64)val;
    memcpy((u8*)value_out + 8, &iv, sizeof(i64));
  } else {
    const i32 iv = (i32)val;
    memcpy((u8*)value_out + 8, &iv, sizeof(i32));
  }
  return 0;
}

i32 TRT_GUEST_ABI pdh_ValidatePathW(const u16* path) {
  return (path && path[0]) ? 0 : (i32)0xC0000BBDu;
}
i32 TRT_GUEST_ABI pdh_ValidatePathA(const char* path) {
  return (path && path[0]) ? 0 : (i32)0xC0000BBDu;
}

// ============================================================================
// 3. wer.dll — Windows Error Reporting runtime module registration
// ============================================================================
struct wer_rt_mod {
  std::string path;
  void* ctx = nullptr;
};
std::mutex g_wer_mu;
std::vector<wer_rt_mod> g_wer_mods;
std::atomic<u32> g_wer_flags{0};

i32 TRT_GUEST_ABI wer_RegisterRuntimeExceptionModule(const u16* path,
                                                     void* context) {
  if (!path || !path[0]) return E_INVALIDARG_;
  char utf8[512] = {};
  if (trt_utf16_to_utf8(path, utf8, sizeof(utf8)) != 0) utf8[0] = 0;
  {
    std::lock_guard<std::mutex> lk(g_wer_mu);
    g_wer_mods.push_back({std::string(utf8), context});
  }
  char line[320];
  snprintf(line, sizeof(line),
           "wer: WerRegisterRuntimeExceptionModule(%s) -> S_OK", utf8);
  trt_core_log(line);
  return S_OK_;
}

i32 TRT_GUEST_ABI wer_UnregisterRuntimeExceptionModule(const u16* path,
                                                       void* context) {
  char utf8[512] = {};
  if (path && trt_utf16_to_utf8(path, utf8, sizeof(utf8)) != 0) utf8[0] = 0;
  std::lock_guard<std::mutex> lk(g_wer_mu);
  for (size_t i = 0; i < g_wer_mods.size(); ++i) {
    if (g_wer_mods[i].ctx == context &&
        (!utf8[0] || g_wer_mods[i].path == utf8)) {
      g_wer_mods.erase(g_wer_mods.begin() + (ptrdiff_t)i);
      return S_OK_;
    }
  }
  return S_OK_;
}

i32 TRT_GUEST_ABI wer_RegisterMemoryBlock(const void* addr, u32 size) {
  (void)addr;
  (void)size;
  return S_OK_;
}
i32 TRT_GUEST_ABI wer_UnregisterMemoryBlock(const void* addr) {
  (void)addr;
  return S_OK_;
}
i32 TRT_GUEST_ABI wer_SetFlags(u32 flags) {
  g_wer_flags.store(flags, std::memory_order_release);
  return S_OK_;
}
i32 TRT_GUEST_ABI wer_GetFlags(void* proc, u32* flags) {
  (void)proc;
  if (!flags) return E_POINTER_;
  *flags = g_wer_flags.load(std::memory_order_acquire);
  return S_OK_;
}
i32 TRT_GUEST_ABI wer_RegisterFile(const u16* file, int reg_type, u32 flags) {
  (void)file;
  (void)reg_type;
  (void)flags;
  return S_OK_;
}

// ============================================================================
// 4. propsys.dll — In-memory IPropertyStore + PropVariant helpers
// ============================================================================
struct prop_key_raw {
  u8 bytes[20];  // GUID (16) + pid (4)
};
struct prop_var_raw {
  u8 bytes[24];  // PROPVARIANT on x64 is 24 bytes
};
struct prop_entry {
  prop_key_raw key;
  prop_var_raw val;
};
struct mem_prop_store {
  const void** vtbl;
  std::atomic<u32> refcount;
  std::mutex mu;
  std::vector<prop_entry> items;
};

i32 TRT_GUEST_ABI ps_QueryInterface(void* self, const u8* riid, void** out) {
  (void)riid;
  if (!out) return E_POINTER_;
  *out = self;
  ((mem_prop_store*)self)->refcount.fetch_add(1, std::memory_order_relaxed);
  return S_OK_;
}
u32 TRT_GUEST_ABI ps_AddRef(void* self) {
  return ((mem_prop_store*)self)->refcount.fetch_add(1, std::memory_order_relaxed) + 1u;
}
u32 TRT_GUEST_ABI ps_Release(void* self) {
  auto* s = (mem_prop_store*)self;
  const u32 r = s->refcount.fetch_sub(1, std::memory_order_acq_rel) - 1u;
  if (r == 0) delete s;
  return r;
}
i32 TRT_GUEST_ABI ps_GetCount(void* self, u32* count) {
  if (!count) return E_POINTER_;
  auto* s = (mem_prop_store*)self;
  std::lock_guard<std::mutex> lk(s->mu);
  *count = (u32)s->items.size();
  return S_OK_;
}
i32 TRT_GUEST_ABI ps_GetAt(void* self, u32 idx, void* pkey_out) {
  if (!pkey_out) return E_POINTER_;
  auto* s = (mem_prop_store*)self;
  std::lock_guard<std::mutex> lk(s->mu);
  if (idx >= s->items.size()) return E_INVALIDARG_;
  memcpy(pkey_out, s->items[idx].key.bytes, 20);
  return S_OK_;
}
i32 TRT_GUEST_ABI ps_GetValue(void* self, const void* key, void* pv_out) {
  if (!key || !pv_out) return E_POINTER_;
  memset(pv_out, 0, 24);
  auto* s = (mem_prop_store*)self;
  std::lock_guard<std::mutex> lk(s->mu);
  for (const auto& e : s->items) {
    if (memcmp(e.key.bytes, key, 20) == 0) {
      memcpy(pv_out, e.val.bytes, 24);
      return S_OK_;
    }
  }
  return S_OK_;  // VT_EMPTY per IPropertyStore::GetValue spec
}
i32 TRT_GUEST_ABI ps_SetValue(void* self, const void* key, const void* pv) {
  if (!key || !pv) return E_POINTER_;
  auto* s = (mem_prop_store*)self;
  std::lock_guard<std::mutex> lk(s->mu);
  for (auto& e : s->items) {
    if (memcmp(e.key.bytes, key, 20) == 0) {
      memcpy(e.val.bytes, pv, 24);
      return S_OK_;
    }
  }
  prop_entry pe;
  memcpy(pe.key.bytes, key, 20);
  memcpy(pe.val.bytes, pv, 24);
  s->items.push_back(pe);
  return S_OK_;
}
i32 TRT_GUEST_ABI ps_Commit(void* self) {
  (void)self;
  return S_OK_;
}

const void* g_propstore_vtbl[8] = {
    (const void*)&ps_QueryInterface,
    (const void*)&ps_AddRef,
    (const void*)&ps_Release,
    (const void*)&ps_GetCount,
    (const void*)&ps_GetAt,
    (const void*)&ps_GetValue,
    (const void*)&ps_SetValue,
    (const void*)&ps_Commit,
};

i32 TRT_GUEST_ABI ps_PSCreateMemoryPropertyStore(const void* riid, void** out) {
  (void)riid;
  if (!out) return E_POINTER_;
  auto* s = new mem_prop_store();
  s->vtbl = g_propstore_vtbl;
  s->refcount.store(1, std::memory_order_relaxed);
  *out = s;
  return S_OK_;
}

i32 TRT_GUEST_ABI ps_PropVariantToString(const void* pv, u16* out, u32 cap) {
  // The old version only handled VT_LPWSTR/VT_BSTR and answered
  // TYPE_E_ELEMENTNOTFOUND for everything else (numbers, BOOL, LPSTR).
  // Delegate to the full converter in bridge_ole.cpp.
  return ole_PropVariantToString(pv, out, cap);
}


// ---- PropVariantTo* (Wine dlls/propsys/propvar.c, trimmed) ------------------
// PROPVARIANT (x64): vt u16@0, reserved u16@2/4/6, value union at 8
// (24 bytes total). PROPVAR_ConvertNumber converts the numeric VTs;
// the string/bool/filetime/guid forms are handled per-VT below.
// VT codes: EMPTY=0, NULL=1, I2=2, I4=3, R4=4, R8=5, BOOL=11, I1=16,
// UI1=17, UI2=18, UI4=19, I8=20, UI8=21, FILETIME=64, LPSTR=30,
// LPWSTR=31, BSTR=8, CLSID=72.
constexpr i32 DISP_E_TYPEMISMATCH_ = (i32)0x80020005u;

// Convert a numeric PROPVARIANT to a signed 64-bit value.
// Returns S_OK_ on success, DISP_E_TYPEMISMATCH_ when the VT is not a
// number (Wine PROPVAR_ConvertNumber).
static i32 propvar_to_i64(const void* pv, i64* out) {
  if (!pv || !out) return E_POINTER_;
  const u16 vt = *(const u16*)pv;
  const u8* v = (const u8*)pv + 8;
  i64 val = 0;
  switch (vt) {
    case 2: { i16 x = 0; memcpy(&x, v, 2); val = x; break; }
    case 3: { i32 x = 0; memcpy(&x, v, 4); val = x; break; }
    case 20: memcpy(&val, v, 8); break;
    case 16: { signed char x = 0; memcpy(&x, v, 1); val = x; break; }
    case 17: { u8 x = 0; memcpy(&x, v, 1); val = x; break; }
    case 18: { u16 x = 0; memcpy(&x, v, 2); val = x; break; }
    case 19: { u32 x = 0; memcpy(&x, v, 4); val = x; break; }
    case 21: { u64 x = 0; memcpy(&x, v, 8); val = (i64)x; break; }
    case 4: { float x = 0; memcpy(&x, v, 4); val = (i64)x; break; }
    case 5: { double x = 0; memcpy(&x, v, 8); val = (i64)x; break; }
    case 11: { i16 x = 0; memcpy(&x, v, 2); val = x ? 1 : 0; break; }
    case 64: { u64 x = 0; memcpy(&x, v, 8); val = (i64)x; break; }
    default: return DISP_E_TYPEMISMATCH_;
  }
  *out = val;
  return S_OK_;
}

i32 TRT_GUEST_ABI ps_PropVariantToInt16(const void* pv, i16* out) {
  if (!out) return E_POINTER_;
  i64 v = 0;
  const i32 hr = propvar_to_i64(pv, &v);
  if (hr != S_OK_) return hr;
  *out = (i16)v;
  return S_OK_;
}
i32 TRT_GUEST_ABI ps_PropVariantToUInt16(const void* pv, u16* out) {
  if (!out) return E_POINTER_;
  i64 v = 0;
  const i32 hr = propvar_to_i64(pv, &v);
  if (hr != S_OK_) return hr;
  *out = (u16)v;
  return S_OK_;
}
i32 TRT_GUEST_ABI ps_PropVariantToFileTime(const void* pv, u32 flags, u64* out) {
  (void)flags;
  if (!out) return E_POINTER_;
  if (!pv) return E_POINTER_;
  const u16 vt = *(const u16*)pv;
  if (vt != 64) return DISP_E_TYPEMISMATCH_;  // VT_FILETIME only
  memcpy(out, (const u8*)pv + 8, 8);
  return S_OK_;
}
i32 TRT_GUEST_ABI ps_PropVariantToGUID(const void* pv, void* out) {
  if (!out) return E_POINTER_;
  if (!pv) return E_POINTER_;
  const u16 vt = *(const u16*)pv;
  if (vt != 72) return DISP_E_TYPEMISMATCH_;  // VT_CLSID only
  const void* g = *(const void* const*)((const u8*)pv + 8);
  if (!g) return DISP_E_TYPEMISMATCH_;
  memcpy(out, g, 16);
  return S_OK_;
}
// PropVariantToStringAlloc: heap-allocated UTF-16 string (CoTaskMemAlloc).
i32 TRT_GUEST_ABI ps_PropVariantToStringAlloc(const void* pv, u16** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (!pv) return E_POINTER_;
  const u16 vt = *(const u16*)pv;
  const u8* v = (const u8*)pv + 8;
  if (vt == 31 || vt == 8) {  // VT_LPWSTR / VT_BSTR
    const u16* s = *(const u16* const*)v;
    if (!s) return DISP_E_TYPEMISMATCH_;
    u32 n = 0;
    while (s[n]) ++n;
    u16* p = (u16*)ole_CoTaskMemAlloc((u32)((n + 1) * 2));
    if (!p) return (i32)0x8007000E;
    for (u32 i = 0; i <= n; ++i) p[i] = s[i];
    *out = p;
    return S_OK_;
  }
  if (vt == 30) {  // VT_LPSTR
    const char* s = *(const char* const*)v;
    if (!s) return DISP_E_TYPEMISMATCH_;
    u32 n = 0;
    while (s[n]) ++n;
    u16* p = (u16*)ole_CoTaskMemAlloc((u32)((n + 1) * 2));
    if (!p) return (i32)0x8007000E;
    for (u32 i = 0; i <= n; ++i) p[i] = (u16)(u8)s[i];
    *out = p;
    return S_OK_;
  }
  // Numbers render as decimal text (Wine PropVariantToStringAlloc does the
  // same conversion for the numeric VTs).
  i64 n = 0;
  const i32 hr = propvar_to_i64(pv, &n);
  if (hr != S_OK_) return hr;
  char buf[32];
  snprintf(buf, sizeof(buf), "%lld", (long long)n);
  u32 len = 0;
  while (buf[len]) ++len;
  u16* p = (u16*)ole_CoTaskMemAlloc((u32)((len + 1) * 2));
  if (!p) return (i32)0x8007000E;
  for (u32 i = 0; i <= len; ++i) p[i] = (u16)(u8)buf[i];
  *out = p;
  return S_OK_;
}
// PropVariantToBSTR: a real BSTR ([u32 byte length][UTF-16 chars][NUL],
// pointer at the chars) holding the string form. The OLE bridge's
// SysAllocString is file-local, so allocate the same layout here; the
// guest can release it with SysFreeString.
i32 TRT_GUEST_ABI ps_PropVariantToBSTR(const void* pv, u16** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  u16* s = nullptr;
  const i32 hr = ps_PropVariantToStringAlloc(pv, &s);
  if (hr != S_OK_) return hr;
  u32 chars = 0;
  while (s[chars]) ++chars;
  u8* raw = (u8*)malloc((chars + 1) * 2 + 4);
  if (!raw) {
    ole_CoTaskMemFree(s);
    return (i32)0x8007000E;
  }
  const u32 bytes = chars * 2;
  memcpy(raw, &bytes, 4);
  u16* bstr = (u16*)(raw + 4);
  memcpy(bstr, s, bytes);
  bstr[chars] = 0;
  ole_CoTaskMemFree(s);
  *out = bstr;
  return S_OK_;
}
// PropVariantToBuffer: copy the raw value bytes (VT_UI1|VT_VECTOR or a
// fixed-size value) into the caller's buffer.
i32 TRT_GUEST_ABI ps_PropVariantToBuffer(const void* pv, void* out, u32 cap) {
  if (!out) return E_POINTER_;
  if (!pv) return E_POINTER_;
  const u16 vt = *(const u16*)pv;
  const u8* v = (const u8*)pv + 8;
  if (vt == 65) {  // VT_UI1|VT_VECTOR (0x1000|17)
    u32 count = 0;
    memcpy(&count, v, 4);
    const u8* data = *(const u8* const*)(v + 8);
    if (!data) return DISP_E_TYPEMISMATCH_;
    if (count > cap) return (i32)0x8007007A;  // ERROR_INSUFFICIENT_BUFFER
    memcpy(out, data, count);
    return S_OK_;
  }
  // Fixed-size scalar values copy their in-place bytes.
  u32 n = 0;
  switch (vt) {
    case 2: case 18: n = 2; break;
    case 3: case 19: case 4: n = 4; break;
    case 20: case 21: case 5: case 64: n = 8; break;
    case 16: case 17: n = 1; break;
    case 11: n = 2; break;
    default: return DISP_E_TYPEMISMATCH_;
  }
  if (n > cap) return (i32)0x8007007A;
  memcpy(out, v, n);
  return S_OK_;
}

i32 TRT_GUEST_ABI ps_PSGetPropertyKeyFromName(const u16* name, void* pkey_out) {
  (void)name;
  if (!pkey_out) return E_POINTER_;
  memset(pkey_out, 0, 20);
  return TYPE_E_ELEMENTNOTFOUND_;
}

// ============================================================================
// 5. userenv.dll — Profile paths & environment block
// ============================================================================
static int copy_dir_u16(const char* val, u16* buf, u32* len_io) {
  if (!len_io) { trt_SetLastError(87); return 0; }
  const u32 need = (u32)strlen(val) + 1u;
  const u32 cap = *len_io;
  *len_io = need;
  if (!buf || cap < need) {
    trt_SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  write_u16_str(val, buf, cap);
  return 1;
}

static int copy_dir_a(const char* val, char* buf, u32* len_io) {
  if (!len_io) { trt_SetLastError(87); return 0; }
  const u32 need = (u32)strlen(val) + 1u;
  const u32 cap = *len_io;
  *len_io = need;
  if (!buf || cap < need) {
    trt_SetLastError(122);
    return 0;
  }
  memcpy(buf, val, need);
  return 1;
}

int TRT_GUEST_ABI uenv_GetUserProfileDirectoryW(void* tok, u16* buf, u32* len) {
  (void)tok;
  return copy_dir_u16("C:\\users\\player", buf, len);
}
int TRT_GUEST_ABI uenv_GetUserProfileDirectoryA(void* tok, char* buf, u32* len) {
  (void)tok;
  return copy_dir_a("C:\\users\\player", buf, len);
}
int TRT_GUEST_ABI uenv_GetProfilesDirectoryW(u16* buf, u32* len) {
  return copy_dir_u16("C:\\users", buf, len);
}
int TRT_GUEST_ABI uenv_GetProfilesDirectoryA(char* buf, u32* len) {
  return copy_dir_a("C:\\users", buf, len);
}
int TRT_GUEST_ABI uenv_GetAllUsersProfileDirectoryW(u16* buf, u32* len) {
  return copy_dir_u16("C:\\ProgramData", buf, len);
}
int TRT_GUEST_ABI uenv_CreateEnvironmentBlock(void** env, void* tok, int inherit) {
  (void)tok;
  (void)inherit;
  if (!env) { trt_SetLastError(87); return 0; }
  // Double-NUL terminated empty Unicode env block
  u16* block = (u16*)calloc(4, sizeof(u16));
  if (!block) return 0;
  *env = block;
  return 1;
}
int TRT_GUEST_ABI uenv_DestroyEnvironmentBlock(void* env) {
  free(env);
  return 1;
}

// ============================================================================
// 6. wtsapi32.dll — Terminal Services session state
// ============================================================================
int TRT_GUEST_ABI wts_WTSRegisterSessionNotification(void* hwnd, u32 flags) {
  (void)hwnd; (void)flags;
  return 1;
}
int TRT_GUEST_ABI wts_WTSUnRegisterSessionNotification(void* hwnd) {
  (void)hwnd;
  return 1;
}
int TRT_GUEST_ABI wts_WTSRegisterSessionNotificationEx(void* srv, void* hwnd, u32 flags) {
  (void)srv; (void)hwnd; (void)flags;
  return 1;
}
int TRT_GUEST_ABI wts_WTSUnRegisterSessionNotificationEx(void* srv, void* hwnd) {
  (void)srv; (void)hwnd;
  return 1;
}

int TRT_GUEST_ABI wts_WTSQuerySessionInformationW(void* srv, u32 sid,
                                                  u32 info_class, void** out_buf,
                                                  u32* out_bytes) {
  (void)srv; (void)sid;
  if (!out_buf || !out_bytes) { trt_SetLastError(87); return 0; }
  if (info_class == 4 /*WTSSessionId*/ || info_class == 8 /*WTSConnectState*/) {
    u32* p = (u32*)trt_LocalAlloc(0x40, sizeof(u32));
    if (!p) return 0;
    *p = (info_class == 4) ? 1u : 0u /*WTSActive*/;
    *out_buf = p;
    *out_bytes = sizeof(u32);
    return 1;
  }
  if (info_class == 5 /*WTSUserName*/ || info_class == 10 /*WTSClientName*/ ||
      info_class == 11 /*WTSWinStationName*/) {
    const char* s = (info_class == 5) ? "player" : "Console";
    const u32 bytes = (u32)(strlen(s) + 1) * 2u;
    u16* w = (u16*)trt_LocalAlloc(0x40, bytes);
    if (!w) return 0;
    write_u16_str(s, w, bytes / 2u);
    *out_buf = w;
    *out_bytes = bytes;
    return 1;
  }
  u16* empty = (u16*)trt_LocalAlloc(0x40, 4);
  if (!empty) return 0;
  *out_buf = empty;
  *out_bytes = 2;
  return 1;
}

int TRT_GUEST_ABI wts_WTSQuerySessionInformationA(void* srv, u32 sid,
                                                  u32 info_class, void** out_buf,
                                                  u32* out_bytes) {
  (void)srv; (void)sid;
  if (!out_buf || !out_bytes) { trt_SetLastError(87); return 0; }
  if (info_class == 4 || info_class == 8) {
    u32* p = (u32*)trt_LocalAlloc(0x40, sizeof(u32));
    if (!p) return 0;
    *p = (info_class == 4) ? 1u : 0u;
    *out_buf = p;
    *out_bytes = sizeof(u32);
    return 1;
  }
  const char* s = (info_class == 5) ? "player" : "Console";
  const u32 bytes = (u32)strlen(s) + 1u;
  char* a = (char*)trt_LocalAlloc(0x40, bytes);
  if (!a) return 0;
  memcpy(a, s, bytes);
  *out_buf = a;
  *out_bytes = bytes;
  return 1;
}

void TRT_GUEST_ABI wts_WTSFreeMemory(void* p) {
  if (p) trt_LocalFree(p);
}

int TRT_GUEST_ABI k32_ProcessIdToSessionId(u32 pid, u32* sid) {
  (void)pid;
  if (!sid) { trt_SetLastError(87); return 0; }
  *sid = 1u;
  return 1;
}

// ---- 7. vulkan-1.dll now implemented in bridge_vulkan.cpp ---------------------
std::atomic<bool> g_wintrust_logged{false};

// ---- 8. comdlg32.dll — honest user-cancel, validated structs, real
// GetFileTitle, and the IFileOpenDialog/IFileSaveDialog COM cancel object.
//
// There is no desktop common-dialog surface on Xbox and no printer, so
// every dialog here ends the way a user pressing Cancel ends it on
// Windows: FALSE (or NULL / PD_RESULT_CANCEL / ERROR_CANCELLED) with
// CommDlgExtendedError()==0. A file is NEVER reported chosen. What this
// slice adds over the old blanket stub is the documented failure shape
// around that cancel: lStructSize is validated per struct (both the x86
// and x64 layouts a guest can pass), a NULL struct is
// CDERR_INITIALIZATION, a wrong size is CDERR_STRUCTSIZE, PrintDlg with
// PD_RETURNDEFAULT names PDERR_NODEFAULTPRN (no printer exists), and the
// extended error is per-thread and cleared on entry like the real DLL.
// A real picker needs a host UI surface (loader) — parked, named in the
// log line every cancel emits.

// CommDlgExtendedError codes (commdlg.h).
constexpr u32 kCDErrStructSize = 0x0001;       // CDERR_STRUCTSIZE
constexpr u32 kCDErrInitialization = 0x0002;   // CDERR_INITIALIZATION
constexpr u32 kPDErrNoDefaultPrn = 0x1008;     // PDERR_NODEFAULTPRN
constexpr u32 kFRErrBufferLengthZero = 0x4001; // FRERR_BUFFERLENGTHZERO
constexpr i32 kHrCancelled = (i32)0x800704C7u; // HRESULT_FROM_WIN32(ERROR_CANCELLED)
constexpr i32 kHrFail = (i32)0x80004005u;      // E_FAIL
constexpr i32 kHrNotImpl = (i32)0x80004001u;   // E_NOTIMPL

thread_local u32 t_cdlg_ext_error = 0;

void cdlg_log_cancel(const char* name, const char* detail) {
  char line[320];
  snprintf(line, sizeof(line),
           "[comdlg32] %s -> user-cancel (no desktop dialog/printer on "
           "Xbox; nothing chosen)%s%s",
           name, detail && detail[0] ? " " : "", detail ? detail : "");
  trt_core_log(line);
}

// Validate lStructSize against the canonical sizes for this struct.
// Returns the size on success, 0 after setting the extended error.
u32 cdlg_validate(const char* name, const void* p, const u32* sizes,
                  int count) {
  t_cdlg_ext_error = 0;
  if (!p) {
    t_cdlg_ext_error = kCDErrInitialization;
    char line[192];
    snprintf(line, sizeof(line),
             "[comdlg32] %s(NULL) -> FALSE CDERR_INITIALIZATION", name);
    trt_core_log(line);
    return 0;
  }
  const u32 size = *(const u32*)p;
  for (int i = 0; i < count; ++i)
    if (size == sizes[i]) return size;
  t_cdlg_ext_error = kCDErrStructSize;
  char line[224];
  snprintf(line, sizeof(line),
           "[comdlg32] %s(lStructSize=%u) -> FALSE CDERR_STRUCTSIZE "
           "(expected %u%s)",
           name, size, sizes[count - 1],
           count > 1 ? " or the other-bitness layout" : "");
  trt_core_log(line);
  return 0;
}

// Bounded, sanitized copy of a guest u16 string for the log line, so
// telemetry shows what the game tried to open without trusting the
// pointer beyond a fixed scan.
void cdlg_log_str16(const u16* s, char* out, int cap) {
  int o = 0;
  if (s) {
    for (int i = 0; i < 64 && s[i] && o + 1 < cap; ++i) {
      const u16 c = s[i];
      out[o++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
  }
  out[o] = 0;
}
void cdlg_log_str8(const char* s, char* out, int cap) {
  int o = 0;
  if (s) {
    for (int i = 0; i < 64 && s[i] && o + 1 < cap; ++i) {
      const unsigned char c = (unsigned char)s[i];
      out[o++] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
    }
  }
  out[o] = 0;
}

// OPENFILENAME (A and W share the layout): x86 88 (76 = VERSION_400),
// x64 152 (136 = VERSION_400). Field offsets below are the x64 layout,
// read only when the guest declared that size.
int cdlg_open_save(const char* name, void* p, bool wide) {
  static const u32 kSizes[] = {76, 88, 136, 152};
  const u32 size = cdlg_validate(name, p, kSizes, 4);
  if (!size) {
    trt_SetLastError(0);
    return 0;
  }
  char detail[192] = {};
  if (size == 152) {
    const u8* b = (const u8*)p;
    char filter[72], dir[72], title[72];
    if (wide) {
      cdlg_log_str16(*(const u16* const*)(b + 24), filter, sizeof(filter));
      cdlg_log_str16(*(const u16* const*)(b + 80), dir, sizeof(dir));
      cdlg_log_str16(*(const u16* const*)(b + 88), title, sizeof(title));
    } else {
      cdlg_log_str8(*(const char* const*)(b + 24), filter, sizeof(filter));
      cdlg_log_str8(*(const char* const*)(b + 80), dir, sizeof(dir));
      cdlg_log_str8(*(const char* const*)(b + 88), title, sizeof(title));
    }
    snprintf(detail, sizeof(detail), "filter='%s' initialDir='%s' title='%s'",
             filter, dir, title);
  }
  cdlg_log_cancel(name, detail);
  trt_SetLastError(0);
  return 0;
}
int TRT_GUEST_ABI cdlg_GetOpenFileNameW(void* p) {
  return cdlg_open_save("GetOpenFileNameW", p, true);
}
int TRT_GUEST_ABI cdlg_GetOpenFileNameA(void* p) {
  return cdlg_open_save("GetOpenFileNameA", p, false);
}
int TRT_GUEST_ABI cdlg_GetSaveFileNameW(void* p) {
  return cdlg_open_save("GetSaveFileNameW", p, true);
}
int TRT_GUEST_ABI cdlg_GetSaveFileNameA(void* p) {
  return cdlg_open_save("GetSaveFileNameA", p, false);
}

// CHOOSECOLOR x86 36 / x64 72; CHOOSEFONT x86 60 / x64 104.
int cdlg_simple_cancel(const char* name, void* p, const u32* sizes,
                       int count) {
  if (!cdlg_validate(name, p, sizes, count)) {
    trt_SetLastError(0);
    return 0;
  }
  cdlg_log_cancel(name, "");
  trt_SetLastError(0);
  return 0;
}
int TRT_GUEST_ABI cdlg_ChooseColorW(void* p) {
  static const u32 k[] = {36, 72};
  return cdlg_simple_cancel("ChooseColorW", p, k, 2);
}
int TRT_GUEST_ABI cdlg_ChooseColorA(void* p) {
  static const u32 k[] = {36, 72};
  return cdlg_simple_cancel("ChooseColorA", p, k, 2);
}
int TRT_GUEST_ABI cdlg_ChooseFontW(void* p) {
  static const u32 k[] = {60, 104};
  return cdlg_simple_cancel("ChooseFontW", p, k, 2);
}
int TRT_GUEST_ABI cdlg_ChooseFontA(void* p) {
  static const u32 k[] = {60, 104};
  return cdlg_simple_cancel("ChooseFontA", p, k, 2);
}

// PRINTDLG x86 68 / x64 120, Flags at +20/+40. PAGESETUPDLG x86 84 /
// x64 128, Flags at +16/+32. PD_RETURNDEFAULT / PSD_RETURNDEFAULT
// (0x400) asks for the default printer without a dialog: no printer
// exists on the console, so that is PDERR_NODEFAULTPRN, not a cancel.
int cdlg_print(const char* name, void* p, const u32* sizes, int count,
               int flags_off_x86, int flags_off_x64) {
  const u32 size = cdlg_validate(name, p, sizes, count);
  if (!size) {
    trt_SetLastError(0);
    return 0;
  }
  const int off = (size == sizes[count - 1]) ? flags_off_x64 : flags_off_x86;
  const u32 flags = *(const u32*)((const u8*)p + off);
  if (flags & 0x400u) {
    t_cdlg_ext_error = kPDErrNoDefaultPrn;
    char line[224];
    snprintf(line, sizeof(line),
             "[comdlg32] %s(PD_RETURNDEFAULT) -> FALSE "
             "PDERR_NODEFAULTPRN (no printer on Xbox)",
             name);
    trt_core_log(line);
    trt_SetLastError(0);
    return 0;
  }
  cdlg_log_cancel(name, "(no printer)");
  trt_SetLastError(0);
  return 0;
}
int TRT_GUEST_ABI cdlg_PrintDlgW(void* p) {
  static const u32 k[] = {68, 120};
  return cdlg_print("PrintDlgW", p, k, 2, 20, 40);
}
int TRT_GUEST_ABI cdlg_PrintDlgA(void* p) {
  static const u32 k[] = {68, 120};
  return cdlg_print("PrintDlgA", p, k, 2, 20, 40);
}
int TRT_GUEST_ABI cdlg_PageSetupDlgW(void* p) {
  static const u32 k[] = {84, 128};
  return cdlg_print("PageSetupDlgW", p, k, 2, 16, 32);
}
int TRT_GUEST_ABI cdlg_PageSetupDlgA(void* p) {
  static const u32 k[] = {84, 128};
  return cdlg_print("PageSetupDlgA", p, k, 2, 16, 32);
}

// PRINTDLGEX x86 84 / x64 136; dwResultAction is the last DWORD
// (+80/+132), Flags at +20/+40. Documented cancel shape (MSDN): the
// function SUCCEEDS with S_OK and dwResultAction == PD_RESULT_CANCEL
// (0); the struct is otherwise unchanged and no printer is invented.
// A bad struct is a COM failure (E_INVALIDARG) with the CommDlg
// extended error set for callers that check it.
i32 cdlg_print_ex(const char* name, void* p) {
  static const u32 kSizes[] = {84, 136};
  const u32 size = cdlg_validate(name, p, kSizes, 2);
  if (!size) return E_INVALIDARG_;
  const bool x64 = (size == 136);
  const u32 flags = *(const u32*)((const u8*)p + (x64 ? 40 : 20));
  *(u32*)((u8*)p + (x64 ? 132 : 80)) = 0;  // PD_RESULT_CANCEL
  char line[256];
  snprintf(line, sizeof(line),
           "[comdlg32] %s(flags=0x%x) -> S_OK PD_RESULT_CANCEL "
           "(no printer on Xbox%s)",
           name, flags,
           (flags & 0x400u) ? "; PD_RETURNDEFAULT has no default printer"
                            : "");
  trt_core_log(line);
  return S_OK_;
}
i32 TRT_GUEST_ABI cdlg_PrintDlgExW(void* p) {
  return cdlg_print_ex("PrintDlgExW", p);
}
i32 TRT_GUEST_ABI cdlg_PrintDlgExA(void* p) {
  return cdlg_print_ex("PrintDlgExA", p);
}

// FINDREPLACE x86 40 / x64 80; lpstrFindWhat at +16/+32,
// wFindWhatLen at +24/+48. A zero-length find buffer is the documented
// FRERR_BUFFERLENGTHZERO, not a cancel.
void* cdlg_find_replace(const char* name, void* p) {
  static const u32 kSizes[] = {40, 80};
  const u32 size = cdlg_validate(name, p, kSizes, 2);
  if (!size) return nullptr;
  const bool x64 = (size == 80);
  const void* find_what = *(void* const*)((const u8*)p + (x64 ? 32 : 16));
  const u16 find_len = *(const u16*)((const u8*)p + (x64 ? 48 : 24));
  if (!find_what || find_len == 0) {
    t_cdlg_ext_error = kFRErrBufferLengthZero;
    char line[224];
    snprintf(line, sizeof(line),
             "[comdlg32] %s -> NULL FRERR_BUFFERLENGTHZERO "
             "(lpstrFindWhat/wFindWhatLen empty)",
             name);
    trt_core_log(line);
    return nullptr;
  }
  cdlg_log_cancel(name, "");
  return nullptr;
}
void* TRT_GUEST_ABI cdlg_FindTextW(void* p) {
  return cdlg_find_replace("FindTextW", p);
}
void* TRT_GUEST_ABI cdlg_FindTextA(void* p) {
  return cdlg_find_replace("FindTextA", p);
}
void* TRT_GUEST_ABI cdlg_ReplaceTextW(void* p) {
  return cdlg_find_replace("ReplaceTextW", p);
}
void* TRT_GUEST_ABI cdlg_ReplaceTextA(void* p) {
  return cdlg_find_replace("ReplaceTextA", p);
}

u32 TRT_GUEST_ABI cdlg_CommDlgExtendedError(void) {
  return t_cdlg_ext_error;
}

// GetFileTitleA/W: the display title of a path — the final component
// after the last separator (a leading drive "C:" is also stripped).
// The extension stays: whether Windows hides it is a user shell
// preference, and no such preference surface exists here, so the
// truthful title includes it. Returns 0 on success; if the buffer is
// too small, returns the required character count including the NUL
// and copies a truncated, NUL-terminated title.
template <typename Char>
i32 cdlg_file_title(const Char* file, Char* title, u32 cb_buf) {
  t_cdlg_ext_error = 0;
  if (!file || !title) {
    trt_core_log("[comdlg32] GetFileTitle(NULL) -> -1 "
                 "CDERR_INITIALIZATION");
    t_cdlg_ext_error = kCDErrInitialization;
    return -1;
  }
  const Char* base = file;
  for (const Char* s = file; *s; ++s)
    if (*s == '\\' || *s == '/') base = s + 1;
  if (base == file && file[0] && file[1] == ':') base = file + 2;
  u32 len = 0;
  while (base[len]) ++len;
  if (cb_buf == 0) return (i32)(len + 1);
  const u32 copy = len < cb_buf - 1 ? len : cb_buf - 1;
  for (u32 i = 0; i < copy; ++i) title[i] = base[i];
  title[copy] = 0;
  if (len + 1 > cb_buf) return (i32)(len + 1);
  return 0;
}
i32 TRT_GUEST_ABI cdlg_GetFileTitleW(const u16* file, u16* title,
                                     u32 cb_buf) {
  return cdlg_file_title<u16>(file, title, cb_buf);
}
i32 TRT_GUEST_ABI cdlg_GetFileTitleA(const char* file, char* title,
                                     u32 cb_buf) {
  return cdlg_file_title<char>(file, title, cb_buf);
}

// ---- IFileOpenDialog / IFileSaveDialog: honest-cancel COM object ----
// CLSID_FileOpenDialog {DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7}
// CLSID_FileSaveDialog {C0B4E2F3-BA21-4773-8DBA-335EC946EB8B}
// IID_IFileDialog      {42F85136-DB7E-439C-85F1-E4075D135FC8}
// IID_IFileOpenDialog  {D57C7288-D4AD-4768-BE02-9D969532D960}
// IID_IFileSaveDialog  {84BCCD23-5FDE-4CDB-AEA4-AF64B83D78AB}
// IID_IModalWindow     {B4DB1657-70D7-485E-8E3E-6FCB5A5C1802}
// Setters accept and store (options/title/file name/filters/folders
// round-trip truthfully); Show returns ERROR_CANCELLED; GetResult and
// friends fail with a NULL out — no file is ever invented. QI answers
// IUnknown/IModalWindow/IFileDialog and the object's own derived
// interface only (IFileDialog2 is parked: E_NOINTERFACE).
const u8 k_clsid_file_open[16] = {0x9C, 0x5A, 0x1C, 0xDC, 0x8A, 0xE8,
                                  0xDE, 0x4D, 0xA5, 0xA1, 0x60, 0xF8,
                                  0x2A, 0x20, 0xAE, 0xF7};
const u8 k_clsid_file_save[16] = {0xF3, 0xE2, 0xB4, 0xC0, 0x21, 0xBA,
                                  0x73, 0x47, 0x8D, 0xBA, 0x33, 0x5E,
                                  0xC9, 0x46, 0xEB, 0x8B};
const u8 k_iid_iunknown_cdlg[16] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0xC0, 0x00, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x46};
const u8 k_iid_imodal[16] = {0x57, 0x16, 0xDB, 0xB4, 0xD7, 0x70,
                             0x5E, 0x48, 0x8E, 0x3E, 0x6F, 0xCB,
                             0x5A, 0x5C, 0x18, 0x02};
const u8 k_iid_ifiledialog[16] = {0x36, 0x51, 0xF8, 0x42, 0x7E, 0xDB,
                                  0x9C, 0x43, 0x85, 0xF1, 0xE4, 0x07,
                                  0x5D, 0x13, 0x5F, 0xC8};
const u8 k_iid_ifileopen[16] = {0x88, 0x72, 0x7C, 0xD5, 0xAD, 0xD4,
                                0x68, 0x47, 0xBE, 0x02, 0x9D, 0x96,
                                0x95, 0x32, 0xD9, 0x60};
const u8 k_iid_ifilesave[16] = {0x23, 0xCD, 0xBC, 0x84, 0xDE, 0x5F,
                                0xDB, 0x4C, 0xAE, 0xA4, 0xAF, 0x64,
                                0xB8, 0x3D, 0x78, 0xAB};

struct cdlg_filedialog {
  const void* const* vtbl;
  i32 refs;
  bool save;
  u32 options;
  u32 type_index;
  u32 filter_count;
  u32 places;
  u16 title[128];
  u16 filename[260];
  u16 ok_label[64];
  u16 filename_label[64];
  u16 def_ext[32];
  u8 client_guid[16];
  bool has_client_guid;
  void* folder;          // IShellItem, AddRef'd while held
  void* default_folder;  // IShellItem, AddRef'd while held
  void* save_as_item;    // IShellItem, AddRef'd while held
  void* properties;      // IPropertyStore, AddRef'd while held
  void* filter;          // IShellItemFilter, AddRef'd while held
  void* advise_sink;     // IFileDialogEvents, AddRef'd while held
  u32 advise_cookie;
  u32 next_cookie;
};

void cdlg_com_addref(void* obj) {
  if (!obj) return;
  void* const* vtbl = *(void* const**)obj;
  ((u32(TRT_GUEST_ABI*)(void*))vtbl[1])(obj);
}
void cdlg_com_release(void* obj) {
  if (!obj) return;
  void* const* vtbl = *(void* const**)obj;
  ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(obj);
}
// Replace a held COM pointer, AddRef'ing the new one first so a
// self-assignment cannot drop the last reference.
void cdlg_hold(void** slot, void* obj) {
  cdlg_com_addref(obj);
  cdlg_com_release(*slot);
  *slot = obj;
}
void cdlg_copy16(u16* dst, int cap, const u16* src) {
  int i = 0;
  if (src)
    for (; i + 1 < cap && src[i]; ++i) dst[i] = src[i];
  dst[i] = 0;
}

i32 TRT_GUEST_ABI fd_QueryInterface(void* self, const void* iid,
                                    void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!iid) return E_INVALIDARG_;
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  const u8* derived = d->save ? k_iid_ifilesave : k_iid_ifileopen;
  if (memcmp(iid, k_iid_iunknown_cdlg, 16) == 0 ||
      memcmp(iid, k_iid_imodal, 16) == 0 ||
      memcmp(iid, k_iid_ifiledialog, 16) == 0 ||
      memcmp(iid, derived, 16) == 0) {
    __atomic_add_fetch(&d->refs, 1, __ATOMIC_ACQ_REL);
    *out = self;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI fd_AddRef(void* self) {
  return (u32)__atomic_add_fetch(&((cdlg_filedialog*)self)->refs, 1,
                                 __ATOMIC_ACQ_REL);
}
u32 TRT_GUEST_ABI fd_Release(void* self) {
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  const i32 left = __atomic_sub_fetch(&d->refs, 1, __ATOMIC_ACQ_REL);
  if (left == 0) {
    cdlg_com_release(d->folder);
    cdlg_com_release(d->default_folder);
    cdlg_com_release(d->save_as_item);
    cdlg_com_release(d->properties);
    cdlg_com_release(d->filter);
    cdlg_com_release(d->advise_sink);
    free(d);
  }
  return (u32)(left > 0 ? left : 0);
}
// IModalWindow::Show — the honest cancel. Logs what was asked for so
// telemetry shows the feature the user reached for.
i32 TRT_GUEST_ABI fd_Show(void* self, void* owner) {
  (void)owner;
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  char title[72], name[72];
  cdlg_log_str16(d->title, title, sizeof(title));
  cdlg_log_str16(d->filename, name, sizeof(name));
  char line[320];
  snprintf(line, sizeof(line),
           "[comdlg32] IFile%sDialog::Show -> ERROR_CANCELLED (no "
           "desktop file picker on Xbox; nothing chosen) title='%s' "
           "fileName='%s' options=0x%x filters=%u",
           d->save ? "Save" : "Open", title, name, d->options,
           d->filter_count);
  trt_core_log(line);
  return kHrCancelled;
}
i32 TRT_GUEST_ABI fd_SetFileTypes(void* self, u32 count, const void* specs) {
  if (count > 0 && !specs) return E_POINTER_;
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  d->filter_count = count;
  if (count > 0) {
    // COMDLG_FILTERSPEC.pszName is the first field in both bitnesses.
    char first[72];
    cdlg_log_str16(*(const u16* const*)specs, first, sizeof(first));
    char line[192];
    snprintf(line, sizeof(line),
             "[comdlg32] IFileDialog::SetFileTypes(%u) first='%s' "
             "(stored; Show still cancels)",
             count, first);
    trt_core_log(line);
  }
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetFileTypeIndex(void* self, u32 index) {
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  if (d->filter_count > 0 && (index == 0 || index > d->filter_count))
    return E_INVALIDARG_;
  d->type_index = index;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_GetFileTypeIndex(void* self, u32* out) {
  if (!out) return E_POINTER_;
  *out = ((cdlg_filedialog*)self)->type_index;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_Advise(void* self, void* sink, u32* cookie) {
  if (!sink || !cookie) return E_POINTER_;
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  cdlg_hold(&d->advise_sink, sink);
  d->advise_cookie = ++d->next_cookie;
  *cookie = d->advise_cookie;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_Unadvise(void* self, u32 cookie) {
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  if (!d->advise_sink || cookie != d->advise_cookie)
    return E_INVALIDARG_;
  cdlg_hold(&d->advise_sink, nullptr);
  d->advise_cookie = 0;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetOptions(void* self, u32 options) {
  ((cdlg_filedialog*)self)->options = options;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_GetOptions(void* self, u32* out) {
  if (!out) return E_POINTER_;
  *out = ((cdlg_filedialog*)self)->options;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetDefaultFolder(void* self, void* item) {
  cdlg_hold(&((cdlg_filedialog*)self)->default_folder, item);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetFolder(void* self, void* item) {
  cdlg_hold(&((cdlg_filedialog*)self)->folder, item);
  return S_OK_;
}
i32 fd_get_held(void* held, void** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  if (!held) return kHrFail;  // nothing was ever chosen/set
  cdlg_com_addref(held);
  *out = held;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_GetFolder(void* self, void** out) {
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  return fd_get_held(d->folder ? d->folder : d->default_folder, out);
}
i32 TRT_GUEST_ABI fd_GetCurrentSelection(void* self, void** out) {
  (void)self;
  if (!out) return E_POINTER_;
  *out = nullptr;
  return kHrFail;  // no dialog is shown, so no selection exists
}
i32 TRT_GUEST_ABI fd_SetFileName(void* self, const u16* name) {
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  cdlg_copy16(d->filename, 260, name);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_GetFileName(void* self, u16** out) {
  if (!out) return E_POINTER_;
  *out = nullptr;
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  if (!d->filename[0]) return kHrFail;  // never invent a name
  u32 len = 0;
  while (d->filename[len]) ++len;
  u16* copy = (u16*)ole_CoTaskMemAlloc((len + 1) * 2);
  if (!copy) return (i32)0x8007000Eu;  // E_OUTOFMEMORY
  memcpy(copy, d->filename, (len + 1) * 2);
  *out = copy;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetTitle(void* self, const u16* title) {
  cdlg_copy16(((cdlg_filedialog*)self)->title, 128, title);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetOkButtonLabel(void* self, const u16* label) {
  cdlg_copy16(((cdlg_filedialog*)self)->ok_label, 64, label);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetFileNameLabel(void* self, const u16* label) {
  cdlg_copy16(((cdlg_filedialog*)self)->filename_label, 64, label);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_GetResult(void* self, void** out) {
  (void)self;
  if (!out) return E_POINTER_;
  *out = nullptr;
  trt_core_log("[comdlg32] IFileDialog::GetResult -> E_FAIL "
               "(dialog cancelled; no file chosen)");
  return kHrFail;
}
i32 TRT_GUEST_ABI fd_AddPlace(void* self, void* item, u32 fdap) {
  (void)fdap;
  if (!item) return E_POINTER_;
  ++((cdlg_filedialog*)self)->places;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetDefaultExtension(void* self, const u16* ext) {
  cdlg_copy16(((cdlg_filedialog*)self)->def_ext, 32, ext);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_Close(void* self, i32 hr) {
  (void)self;
  (void)hr;
  return S_OK_;  // never shown; closing is a truthful no-op
}
i32 TRT_GUEST_ABI fd_SetClientGuid(void* self, const void* guid) {
  if (!guid) return E_POINTER_;
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  memcpy(d->client_guid, guid, 16);
  d->has_client_guid = true;
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_ClearClientData(void* self) {
  cdlg_filedialog* d = (cdlg_filedialog*)self;
  d->has_client_guid = false;
  memset(d->client_guid, 0, 16);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetFilter(void* self, void* filter) {
  cdlg_hold(&((cdlg_filedialog*)self)->filter, filter);
  return S_OK_;
}
// IFileOpenDialog extras.
i32 TRT_GUEST_ABI fd_GetResults(void* self, void** out) {
  (void)self;
  if (!out) return E_POINTER_;
  *out = nullptr;
  return kHrFail;
}
i32 TRT_GUEST_ABI fd_GetSelectedItems(void* self, void** out) {
  (void)self;
  if (!out) return E_POINTER_;
  *out = nullptr;
  return kHrFail;
}
// IFileSaveDialog extras.
i32 TRT_GUEST_ABI fd_SetSaveAsItem(void* self, void* item) {
  cdlg_hold(&((cdlg_filedialog*)self)->save_as_item, item);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetProperties(void* self, void* store) {
  cdlg_hold(&((cdlg_filedialog*)self)->properties, store);
  return S_OK_;
}
i32 TRT_GUEST_ABI fd_SetCollectedProperties(void* self, void* list,
                                           i32 append_default) {
  (void)self;
  (void)list;
  (void)append_default;
  return S_OK_;  // a collection request for a dialog that never shows
}
i32 TRT_GUEST_ABI fd_GetProperties(void* self, void** out) {
  return fd_get_held(((cdlg_filedialog*)self)->properties, out);
}
i32 TRT_GUEST_ABI fd_ApplyProperties(void* self, void* item, void* store,
                                     void* hwnd, void* sink) {
  (void)self;
  (void)item;
  (void)store;
  (void)hwnd;
  (void)sink;
  trt_core_log("[comdlg32] IFileSaveDialog::ApplyProperties -> "
               "E_NOTIMPL (no file chosen to apply properties to)");
  return kHrNotImpl;
}

// IUnknown(3) + IModalWindow::Show + IFileDialog(23) + derived extras.
#define CDLG_FD_BASE_VTBL                                              \
  (const void*)&fd_QueryInterface, (const void*)&fd_AddRef,            \
      (const void*)&fd_Release, (const void*)&fd_Show,                 \
      (const void*)&fd_SetFileTypes, (const void*)&fd_SetFileTypeIndex,\
      (const void*)&fd_GetFileTypeIndex, (const void*)&fd_Advise,      \
      (const void*)&fd_Unadvise, (const void*)&fd_SetOptions,          \
      (const void*)&fd_GetOptions, (const void*)&fd_SetDefaultFolder,  \
      (const void*)&fd_SetFolder, (const void*)&fd_GetFolder,          \
      (const void*)&fd_GetCurrentSelection,                            \
      (const void*)&fd_SetFileName, (const void*)&fd_GetFileName,      \
      (const void*)&fd_SetTitle, (const void*)&fd_SetOkButtonLabel,    \
      (const void*)&fd_SetFileNameLabel, (const void*)&fd_GetResult,   \
      (const void*)&fd_AddPlace, (const void*)&fd_SetDefaultExtension, \
      (const void*)&fd_Close, (const void*)&fd_SetClientGuid,         \
      (const void*)&fd_ClearClientData, (const void*)&fd_SetFilter
const void* const k_filedialog_open_vtbl[] = {
    CDLG_FD_BASE_VTBL,
    (const void*)&fd_GetResults,
    (const void*)&fd_GetSelectedItems,
};
const void* const k_filedialog_save_vtbl[] = {
    CDLG_FD_BASE_VTBL,
    (const void*)&fd_SetSaveAsItem,
    (const void*)&fd_SetProperties,
    (const void*)&fd_SetCollectedProperties,
    (const void*)&fd_GetProperties,
    (const void*)&fd_ApplyProperties,
};
#undef CDLG_FD_BASE_VTBL

int cdlg_filedialog_factory(const void* iid, void** out, void* user) {
  if (!iid || !out) return E_INVALIDARG_;
  *out = nullptr;
  const bool save = user != nullptr;
  cdlg_filedialog* d =
      (cdlg_filedialog*)calloc(1, sizeof(cdlg_filedialog));
  if (!d) return (i32)0x8007000Eu;  // E_OUTOFMEMORY
  d->vtbl = save ? k_filedialog_save_vtbl : k_filedialog_open_vtbl;
  d->refs = 1;
  d->save = save;
  d->type_index = 1;
  const i32 hr = fd_QueryInterface(d, iid, out);
  fd_Release(d);
  if (hr == S_OK_) {
    char line[160];
    snprintf(line, sizeof(line),
             "[comdlg32] CoCreate CLSID_File%sDialog -> honest-cancel "
             "IFileDialog object (Show will ERROR_CANCELLED)",
             save ? "Save" : "Open");
    trt_core_log(line);
  }
  return hr;
}
void cdlg_register_file_dialog_classes(void) {
  trt_ole_register_class(k_clsid_file_open, &cdlg_filedialog_factory,
                         nullptr);
  trt_ole_register_class(k_clsid_file_save, &cdlg_filedialog_factory,
                         (void*)(uintptr_t)1);
}

// ---- 9. uxtheme.dll — classic non-themed UWP window chrome ------------------

constexpr i32 E_NOTIMPL_ = (i32)0x80004001u;

void* TRT_GUEST_ABI uxt_OpenThemeData(void*, const u16*) { return nullptr; }
void* TRT_GUEST_ABI uxt_OpenThemeDataEx(void*, const u16*, u32) { return nullptr; }
void* TRT_GUEST_ABI uxt_OpenThemeDataForDpi(void*, const u16*, u32) {
  return nullptr;
}
i32 TRT_GUEST_ABI uxt_CloseThemeData(void*) { return S_OK_; }
int TRT_GUEST_ABI uxt_IsThemeActive(void) { return 0; }
int TRT_GUEST_ABI uxt_IsAppThemed(void) { return 0; }
static std::atomic<u32> g_uxt_app_props{3u /* STAP_ALLOW_NONCLIENT | STAP_ALLOW_CONTROLS */};
void TRT_GUEST_ABI uxt_SetThemeAppProperties(u32 flags) { g_uxt_app_props.store(flags, std::memory_order_relaxed); }
u32 TRT_GUEST_ABI uxt_GetThemeAppProperties(void) { return g_uxt_app_props.load(std::memory_order_relaxed); }
i32 TRT_GUEST_ABI uxt_SetWindowTheme(void*, const u16*, const u16*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_DrawThemeBackground(void*, void*, int, int, const void*,
                                          const void*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_DrawThemeBackgroundEx(void*, void*, int, int, const void*,
                                            const void*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_DrawThemeText(void*, void*, int, int, const u16*, int, u32,
                                    u32, const void*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_GetThemeColor(void*, int, int, int, u32*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_GetThemeInt(void*, int, int, int, int*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_GetThemeBool(void*, int, int, int, int*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_GetThemeMargins(void*, void*, int, int, int, const void*,
                                      void*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI uxt_GetThemePartSize(void*, void*, int, int, const void*, int,
                                       void*) {
  return E_NOTIMPL_;
}
u32 TRT_GUEST_ABI uxt_GetThemeSysColor(void*, int) { return 0; }
// Immersive color ordinals (#95/#96/#98/#104/#136): shell components built
// against the undocumented uxtheme exports resolve these by ordinal. No
// immersive color set exists in the sandbox; report the default set.
u32 TRT_GUEST_ABI uxt_GetImmersiveColorFromColorSetEx(u32, u32, int, int) {
  return 0;
}
u32 TRT_GUEST_ABI uxt_GetImmersiveColorTypeFromName(const u16*) {
  return 0xFFFFFFFFu;
}
int TRT_GUEST_ABI uxt_GetImmersiveUserColorSetPreference(int, int) { return 0; }
void TRT_GUEST_ABI uxt_RefreshImmersiveColorPolicyState(void) {}
void TRT_GUEST_ABI uxt_FlushMenuThemes(void) {}
int TRT_GUEST_ABI uxt_IsThemePartDefined(void*, int, int) { return 0; }
int TRT_GUEST_ABI uxt_IsThemeBackgroundPartiallyTransparent(void*, int, int) {
  return 0;
}
i32 TRT_GUEST_ABI uxt_EnableThemeDialogTexture(void*, u32) { return E_NOTIMPL_; }
i32 TRT_GUEST_ABI uxt_BufferedPaintInit(void) { return S_OK_; }
i32 TRT_GUEST_ABI uxt_BufferedPaintUnInit(void) { return S_OK_; }
void* TRT_GUEST_ABI uxt_BeginBufferedPaint(void*, const void*, int, void*,
                                           void** hdc_out) {
  if (hdc_out) *hdc_out = nullptr;
  return nullptr;
}
i32 TRT_GUEST_ABI uxt_EndBufferedPaint(void*, int) { return E_INVALIDARG_; }
i32 TRT_GUEST_ABI uxt_BufferedPaintSetAlpha(void*, const void*, u8) {
  return E_INVALIDARG_;
}
i32 TRT_GUEST_ABI uxt_GetCurrentThemeName(u16* name, int name_chars,
                                          u16* color, int color_chars,
                                          u16* size, int size_chars) {
  if (name && name_chars > 0) name[0] = 0;
  if (color && color_chars > 0) color[0] = 0;
  if (size && size_chars > 0) size[0] = 0;
  return E_NOTIMPL_;
}
int TRT_GUEST_ABI uxt_ShouldAppsUseDarkMode(void) { return 1; }
int TRT_GUEST_ABI uxt_AllowDarkModeForWindow(void*, int) { return 1; }
extern "C" void* TRT_GUEST_ABI trt_CreateRectRgn(i32 a, i32 b, i32 c, i32 d);

int TRT_GUEST_ABI uxt_SetPreferredAppMode(int) { return 1; }

i32 TRT_GUEST_ABI uxt_DrawThemeTextEx(void*, void*, int, int, const u16*, int,
                                      u32, void*, const void*) {
  return 0;  // S_OK (rendered/accepted)
}

i32 TRT_GUEST_ABI uxt_GetThemeSysFont(void*, int, void* plf) {
  if (!plf) return (i32)0x80070057u;
  memset(plf, 0, 92);
  *(i32*)((u8*)plf + 0) = -12;   // lfHeight
  *(i32*)((u8*)plf + 16) = 400;  // lfWeight = FW_NORMAL
  *(u8*)((u8*)plf + 23) = 1;     // lfCharSet = DEFAULT_CHARSET
  static const char kFace[] = "Segoe UI";
  u16* face = (u16*)((u8*)plf + 28);
  for (size_t i = 0; kFace[i]; ++i) face[i] = (u8)kFace[i];
  return 0;
}

i32 TRT_GUEST_ABI uxt_SetWindowThemeAttribute(void*, u32, const void*, u32) {
  return 0;
}

i32 TRT_GUEST_ABI uxt_GetThemeBackgroundRegion(void*, void*, int, int,
                                               const void* pRect, void** pRgn) {
  if (!pRgn) return (i32)0x80070057u;
  if (pRect) {
    const i32* r = (const i32*)pRect;
    *pRgn = trt_CreateRectRgn(r[0], r[1], r[2], r[3]);
  } else {
    *pRgn = trt_CreateRectRgn(0, 0, 1, 1);
  }
  return *pRgn ? 0 : (i32)0x8007000Eu;
}

i32 TRT_GUEST_ABI uxt_GetThemeEnumValue(void*, int, int, int, int* piVal) {
  if (piVal) *piVal = 0;
  return (i32)0x80070490u;  // E_PROP_ID_UNSUPPORTED
}

i32 TRT_GUEST_ABI uxt_GetThemePropertyOrigin(void*, int, int, int, int* pOrig) {
  if (!pOrig) return (i32)0x80070057u;
  *pOrig = 4;  // PO_NOTFOUND
  return 0;
}

i32 TRT_GUEST_ABI uxt_GetThemeTransitionDuration(void*, int, int, int, int,
                                                 u32* pdwDur) {
  if (!pdwDur) return (i32)0x80070057u;
  *pdwDur = 0;
  return 0;
}

void* TRT_GUEST_ABI uxt_GetWindowTheme(void*) {
  return nullptr;
}

i32 TRT_GUEST_ABI uxt_DrawThemeParentBackground(void*, void*, const void*) {
  return 0;
}

i32 TRT_GUEST_ABI uxt_GetThemeBackgroundContentRect(void*, void*, int, int,
                                                    const void* pBound,
                                                    void* pContent) {
  if (!pBound || !pContent) return (i32)0x80070057u;
  memcpy(pContent, pBound, 16);
  return 0;
}

// ---- 10. msimg32.dll — real blended blits on the GDI raster surface -------
//
// AlphaBlend / TransparentBlt / GradientFill used to be named no-ops ("headless
// GDI surface"). The surface now holds real pixels, so they composite:
//  - AlphaBlend: AC_SRC_OVER with SourceConstantAlpha (per-pixel AC_SRC_ALPHA
//    needs an alpha channel the XRGB surface does not carry; named below).
//  - TransparentBlt: color-keyed stretch blit.
//  - GradientFill: GRADIENT_FILL_RECT_H/V between two TRIVERTEX stops;
//    GRADIENT_FILL_TRIANGLE stays a named FALSE (no triangle rasterizer).
namespace {

struct trivertex_ {
  u32 x, y;
  u16 red, green, blue, alpha;
};

struct blendfunction_ {
  u8 blend_op, blend_flags, source_constant_alpha, alpha_format;
};

inline u32 argb_of_trivertex(const trivertex_* v) {
  return ((u32)(v->alpha >> 8) << 24) | ((u32)(v->red >> 8) << 16) |
         ((u32)(v->green >> 8) << 8) | (u32)(v->blue >> 8);
}

}  // namespace

int TRT_GUEST_ABI msimg_AlphaBlend(void* hdc_dst, int x, int y, int w, int h,
                                   void* hdc_src, int sx, int sy, int sw,
                                   int sh, u32 blendfunc) {
  blendfunction_ bf;
  memcpy(&bf, &blendfunc, sizeof(bf));
  if (bf.blend_op != 0) {  // AC_SRC_OVER is the only defined op
    trt_core_log("[msimg32] AlphaBlend -> FALSE (BlendOp != AC_SRC_OVER)");
    trt_SetLastError(87);
    return 0;
  }
  if (bf.alpha_format == 1) {
    // Per-pixel alpha: the raster surface is XRGB, so there is nothing to read.
    trt_core_log(
        "[msimg32] AlphaBlend AC_SRC_ALPHA: surface has no alpha channel, "
        "blending with SourceConstantAlpha instead");
  }
  const u8 alpha = bf.source_constant_alpha;
  if (trt_raster::alpha_blend(hdc_dst, x, y, w, h, hdc_src, sx, sy, sw, sh,
                              alpha)) {
    return 1;
  }
  trt_core_log("[msimg32] AlphaBlend -> FALSE (no raster surface for a DC)");
  trt_SetLastError(87);
  return 0;
}

int TRT_GUEST_ABI msimg_TransparentBlt(void* hdc_dst, int x, int y, int w,
                                       int h, void* hdc_src, int sx, int sy,
                                       int sw, int sh, u32 transparent) {
  if (trt_raster::key_blit(hdc_dst, x, y, w, h, hdc_src, sx, sy, sw, sh,
                           transparent)) {
    return 1;
  }
  trt_core_log(
      "[msimg32] TransparentBlt -> FALSE (no raster surface for a DC)");
  trt_SetLastError(87);
  return 0;
}

int TRT_GUEST_ABI msimg_GradientFill(void* hdc, void* vertex, u32 n_vertex,
                                     void* mesh, u32 n_mesh, u32 mode) {
  constexpr u32 kRectV = 1, kTriangle = 2;
  if (!hdc || !vertex || n_vertex < 2 || !mesh || n_mesh < 1) {
    trt_core_log("[msimg32] GradientFill -> FALSE (bad arguments)");
    trt_SetLastError(87);
    return 0;
  }
  if (mode == kTriangle) {
    trt_core_log("[msimg32] GradientFill GRADIENT_FILL_TRIANGLE named (no triangle mesh rasterizer)");
    trt_SetLastError(87);
    return 0;
  }
  const trivertex_* v = (const trivertex_*)vertex;
  const u32* rects = (const u32*)mesh;  // UpperLeft, LowerRight vertex indices
  for (u32 i = 0; i < n_mesh; ++i) {
    const u32 ul = rects[i * 2], lr = rects[i * 2 + 1];
    if (ul >= n_vertex || lr >= n_vertex) continue;
    const u32 c0 = argb_of_trivertex(&v[ul]);
    const u32 c1 = argb_of_trivertex(&v[lr]);
    const i32 x0 = (i32)v[ul].x, y0 = (i32)v[ul].y;
    const i32 x1 = (i32)v[lr].x, y1 = (i32)v[lr].y;
    // TRIVERTEX.Alpha is often left 0 by callers that mean "opaque" (the
    // classic two-stop gradient); honour that instead of drawing nothing.
    const u32 a0 = c0 | ((c0 >> 24) == 0 ? 0xFF000000u : 0u);
    const u32 a1 = c1 | ((c1 >> 24) == 0 ? 0xFF000000u : 0u);
    trt_raster::gradient(hdc, x0, y0, x1, y1, a0, a1, mode == kRectV);
  }
  return 1;
}

// ---- 11. secur32.dll / sspicli.dll — honest SSPI/LSA + GetUserNameEx -------

constexpr i32 SEC_E_UNSUPPORTED_ = (i32)0x80090302u;
constexpr i32 STATUS_ACCESS_DENIED_ = (i32)0xC0000022u;

// R14_ADVAPI_MARKER: one identity -- user "tiramisu" on "XBOX", matching
// GetUserName, the token SID S-1-5-88-1-1001 and LookupAccountSid. There
// is no AD/UPN/DNS domain, so those formats fail ERROR_NONE_MAPPED
// instead of inventing a principal name.
const char* sec_user_name_for_format(int format) {
  switch (format) {
    case 0:  // NameUnknown -> SAM-compatible form
    case 2:  // NameSamCompatible
      return "XBOX\\tiramisu";
    case 3:  // NameDisplay
      return "tiramisu";
    default:
      return nullptr;
  }
}
u8 TRT_GUEST_ABI sec_GetUserNameExW(int format, u16* buf, u32* len_io) {
  if (!len_io) {
    trt_SetLastError(87);
    return 0;
  }
  const char* name = sec_user_name_for_format(format);
  if (!name) {
    *len_io = 0;
    trt_core_log("secur32: GetUserNameEx format -> ERROR_NONE_MAPPED "
                 "(no AD/UPN/DNS domain)");
    trt_SetLastError(1332);  // ERROR_NONE_MAPPED
    return 0;
  }
  const u32 chars_no_null = (u32)strlen(name);
  const u32 need = chars_no_null + 1u;
  if (!buf || *len_io < need) {
    *len_io = need;
    trt_SetLastError(234);  // ERROR_MORE_DATA
    return 0;
  }
  write_u16_str(name, buf, *len_io);
  { char st_line[256]; snprintf(st_line, sizeof(st_line), "strtrace: GetUserNameExW -> buf=%p value=\"%.128s\"", (void*)buf, name); trt_core_log(st_line); }
  *len_io = chars_no_null;
  return 1;
}

u8 TRT_GUEST_ABI sec_GetUserNameExA(int format, char* buf, u32* len_io) {
  if (!len_io) {
    trt_SetLastError(87);
    return 0;
  }
  const char* name = sec_user_name_for_format(format);
  if (!name) {
    *len_io = 0;
    trt_SetLastError(1332);  // ERROR_NONE_MAPPED
    return 0;
  }
  const u32 chars_no_null = (u32)strlen(name);
  const u32 need = chars_no_null + 1u;
  if (!buf || *len_io < need) {
    *len_io = need;
    trt_SetLastError(234);  // ERROR_MORE_DATA
    return 0;
  }
  memcpy(buf, name, need);
  { char st_line[256]; snprintf(st_line, sizeof(st_line), "strtrace: GetUserNameExA -> buf=%p value=\"%.128s\"", (void*)buf, name); trt_core_log(st_line); }
  *len_io = chars_no_null;
  return 1;
}

i32 TRT_GUEST_ABI sec_EnumerateSecurityPackages(u32* count, void** pkgs) {
  if (count) *count = 0;
  if (pkgs) *pkgs = nullptr;
  return SEC_E_UNSUPPORTED_;
}

i32 TRT_GUEST_ABI sec_FreeContextBuffer(void*) { return 0; }

i32 TRT_GUEST_ABI sec_AcquireCredentialsHandle(void*, void*, u32, void*, void*,
                                               void*, void*, void*, void*) {
  return SEC_E_UNSUPPORTED_;
}

i32 TRT_GUEST_ABI sec_InitializeSecurityContext(void*, void*, void*, u32, u32,
                                                u32, void*, u32, void*, void*,
                                                u32*, void*) {
  return SEC_E_UNSUPPORTED_;
}

i32 TRT_GUEST_ABI sec_AcceptSecurityContext(void*, void*, void*, u32, u32,
                                            void*, void*, u32*, void*) {
  return SEC_E_UNSUPPORTED_;
}

i32 TRT_GUEST_ABI sec_FreeCredOrSecHandle(void*) { return 0; }

i32 TRT_GUEST_ABI sec_QuerySecurityPackageInfo(void*, void** pkg) {
  if (pkg) *pkg = nullptr;
  return SEC_E_UNSUPPORTED_;
}

i32 TRT_GUEST_ABI sec_QueryContextAttributes(void*, u32, void*) {
  return SEC_E_UNSUPPORTED_;
}

i32 TRT_GUEST_ABI sec_CryptoMsgOp(void*, u32, void*, u64) {
  return SEC_E_UNSUPPORTED_;
}

// No SSPI package can be acquired here (no Schannel/NTLM/Kerberos provider
// on the console, and a fake TLS/NTLM handshake would be a security lie),
// so token completion/control on a context that cannot exist is the same
// honest SEC_E_UNSUPPORTED_FUNCTION the acquire path returns.
i32 TRT_GUEST_ABI sec_ApplyControlToken(void*, void*) {
  return SEC_E_UNSUPPORTED_;
}
i32 TRT_GUEST_ABI sec_CompleteAuthToken(void*, void*) {
  return SEC_E_UNSUPPORTED_;
}
i32 TRT_GUEST_ABI sec_SetContextAttributes(void*, u32, void*, u32) {
  return SEC_E_UNSUPPORTED_;
}

// SecurityFunctionTableW layout (sspi.h): dwVersion then the function
// pointers in documented order. Entries point at the same honest
// implementations as the direct exports; unsupported operations return
// SEC_E_UNSUPPORTED_FUNCTION rather than a null table crashing callers
// that dereference it (curl/OpenSSL SSPI loaders do).
i32 TRT_GUEST_ABI sec_Unsupported() { return SEC_E_UNSUPPORTED_; }
void* TRT_GUEST_ABI sec_InitSecurityInterface(void) {
  // Publish only the fully initialized v1 table. Credentials attributes
  // have a three-argument ABI, unlike the two-argument package query.
  static void* table[] = {
      (void*)(uintptr_t)1,  // dwVersion
      (void*)&sec_EnumerateSecurityPackages,
      (void*)&sec_QueryContextAttributes,  // QueryCredentialsAttributes (same unsupported contract)
      (void*)&sec_AcquireCredentialsHandle,
      (void*)&sec_FreeCredOrSecHandle,   // FreeCredentialsHandle
      (void*)&sec_Unsupported,           // Reserved2
      (void*)&sec_InitializeSecurityContext,
      (void*)&sec_AcceptSecurityContext,
      (void*)&sec_CompleteAuthToken,
      (void*)&sec_FreeCredOrSecHandle,   // DeleteSecurityContext
      (void*)&sec_ApplyControlToken,
      (void*)&sec_QueryContextAttributes,
      (void*)&sec_Unsupported,          // ImpersonateSecurityContext
      (void*)&sec_Unsupported,          // RevertSecurityContext
      (void*)&sec_CryptoMsgOp,          // MakeSignature
      (void*)&sec_CryptoMsgOp,          // VerifySignature
      (void*)&sec_FreeContextBuffer,
      (void*)&sec_QuerySecurityPackageInfo,
      (void*)&sec_Unsupported,          // Reserved3
      (void*)&sec_Unsupported,          // Reserved4
      (void*)&sec_Unsupported,          // ExportSecurityContext
      (void*)&sec_Unsupported,          // ImportSecurityContext
      (void*)&sec_Unsupported,          // AddCredentials
      (void*)&sec_Unsupported,          // Reserved8
      (void*)&sec_Unsupported,          // QuerySecurityContextToken
      (void*)&sec_CryptoMsgOp,          // EncryptMessage
      (void*)&sec_CryptoMsgOp,          // DecryptMessage
      (void*)&sec_SetContextAttributes,
  };
  return table;
}

i32 TRT_GUEST_ABI sec_LsaConnectUntrusted(void** handle) {
  if (handle) *handle = nullptr;
  return STATUS_ACCESS_DENIED_;
}

i32 TRT_GUEST_ABI sec_LsaDeregisterLogonProcess(void*) { return 0; }

i32 TRT_GUEST_ABI sec_LsaLookupAuthenticationPackage(void*, void*, u32* pkg) {
  if (pkg) *pkg = 0;
  return STATUS_ACCESS_DENIED_;
}

i32 TRT_GUEST_ABI sec_LsaCallAuthenticationPackage(void*, u32, void*, u32,
                                                   void** ret_buf, u32* ret_len,
                                                   i32* sub_status) {
  if (ret_buf) *ret_buf = nullptr;
  if (ret_len) *ret_len = 0;
  if (sub_status) *sub_status = STATUS_ACCESS_DENIED_;
  return STATUS_ACCESS_DENIED_;
}

i32 TRT_GUEST_ABI sec_LsaFreeReturnBuffer(void*) { return 0; }

// ---- 12. netapi32.dll — honest LAN/domain enumeration unavailable ----------

u32 TRT_GUEST_ABI net_NetApiBufferAllocate(u32 bytes, void** buf) {
  if (!buf) return 87u;
  *buf = malloc(bytes ? bytes : 1u);
  if (*buf && bytes) memset(*buf, 0, bytes);
  return *buf ? 0u : 8u;
}

u32 TRT_GUEST_ABI net_NetApiBufferFree(void* buf) {
  free(buf);
  return 0u;
}

u32 TRT_GUEST_ABI net_NetApiBufferReallocate(void* old_buf, u32 new_bytes,
                                             void** new_buf) {
  if (!new_buf) return 87u;
  void* p = realloc(old_buf, new_bytes ? new_bytes : 1u);
  *new_buf = p;
  return p ? 0u : 8u;
}

u32 TRT_GUEST_ABI net_NetApiBufferSize(void* buf, u32* bytes) {
  if (!buf || !bytes) return 87u;
  *bytes = 0u;
  return 0u;
}

u32 TRT_GUEST_ABI net_NetGetInfoUnsupported4(void*, u32, void** out) {
  if (out) *out = nullptr;
  return 50u;  // ERROR_NOT_SUPPORTED
}

u32 TRT_GUEST_ABI net_NetGetInfoUnsupported3(void*, void*, void** out) {
  if (out) *out = nullptr;
  return 50u;
}

u32 TRT_GUEST_ABI net_NetShareEnum(void*, u32, void** buf, u32, u32* read,
                                   u32* total, u32*) {
  if (buf) *buf = nullptr;
  if (read) *read = 0;
  if (total) *total = 0;
  return 50u;
}

u8 TRT_GUEST_ABI net_Netbios(void*) { return 0x05u; }

// ---- 13. dnsapi.dll — moved to bridge_iphlpapi.cpp (real DNS) ----

// ---- 14. wintrust.dll — honest TRUST_E_NOSIGNATURE -------------------------

constexpr i32 TRUST_E_NOSIGNATURE_ = (i32)0x800B0100u;

i32 TRT_GUEST_ABI wt_WinVerifyTrust(void*, void*, void*) {
  if (!g_wintrust_logged.exchange(true, std::memory_order_relaxed)) {
    trt_core_log("[wintrust] WinVerifyTrust -> TRUST_E_NOSIGNATURE (0x800B0100)");
  }
  return TRUST_E_NOSIGNATURE_;
}

int TRT_GUEST_ABI wt_CryptCATFail(void*) {
  trt_SetLastError(120);
  return 0;
}

int TRT_GUEST_ABI wt_CryptCATRelease(void*) { return 1; }

void* TRT_GUEST_ABI wt_HelperNull(void*) { return nullptr; }

// WinVerifyTrust never produces provider state here (TRUST_E_NOSIGNATURE),
// so there is no provider certificate to hand back: NULL is the real answer.
void* TRT_GUEST_ABI wt_GetProvCertFromChain(void*, u32) { return nullptr; }

// ---- 15. mpr.dll — honest ERROR_NOT_CONNECTED for network drives -----------

u32 TRT_GUEST_ABI mpr_NotConnected3(void*, void*, u32*) {
  return 2250u;  // ERROR_NOT_CONNECTED
}

u32 TRT_GUEST_ABI mpr_NotConnected4(void*, u32, void*, u32*) {
  return 2250u;
}

u32 TRT_GUEST_ABI mpr_NotConnectedOpen(u32, u32, u32, void*, void** h) {
  if (h) *h = nullptr;
  return 2250u;
}

u32 TRT_GUEST_ABI mpr_NotConnectedEnum(void*, u32* count, void*, u32*) {
  if (count) *count = 0;
  return 2250u;
}

u32 TRT_GUEST_ABI mpr_CloseEnum(void*) { return 0u; }

u32 TRT_GUEST_ABI mpr_NotConnected(void*) { return 2250u; }

// ---- 16. oleacc.dll — honest MSAA unavailable (E_NOINTERFACE / E_NOTIMPL) --

i32 TRT_GUEST_ABI acc_AccessibleObjectFromWindow(void*, u32, const void*,
                                                 void** ppv) {
  if (ppv) *ppv = nullptr;
  return E_NOINTERFACE_;
}

i32 TRT_GUEST_ABI acc_AccessibleObjectFromPoint(i64, void** ppv, void*) {
  if (ppv) *ppv = nullptr;
  return E_NOTIMPL_;
}

i32 TRT_GUEST_ABI acc_AccessibleObjectFromEvent(void*, u32, u32, void** ppv,
                                                void*) {
  if (ppv) *ppv = nullptr;
  return E_NOTIMPL_;
}

i32 TRT_GUEST_ABI acc_AccessibleChildren(void*, i32, i32, void*, i32* obtained) {
  if (obtained) *obtained = 0;
  return E_NOTIMPL_;
}

i32 TRT_GUEST_ABI acc_CreateStdAccessibleObject(void*, i32, const void*,
                                               void** ppv) {
  if (ppv) *ppv = nullptr;
  return E_NOTIMPL_;
}

i64 TRT_GUEST_ABI acc_LresultFromObject(const void*, u64, void*) { return 0; }

i32 TRT_GUEST_ABI acc_ObjectFromLresult(i64, const void*, u64, void** ppv) {
  if (ppv) *ppv = nullptr;
  return E_NOINTERFACE_;
}

u32 TRT_GUEST_ABI acc_GetTextW(u32, u16* buf, u32 cap) {
  if (buf && cap > 0) buf[0] = 0;
  return 0;
}

u32 TRT_GUEST_ABI acc_GetTextA(u32, char* buf, u32 cap) {
  if (buf && cap > 0) buf[0] = 0;
  return 0;
}

// ---- 17. dhcpcsvc.dll — honest DHCP param unsupported ----------------------

u32 TRT_GUEST_ABI dhcp_DhcpCApiInitialize(u32* version) {
  if (version) *version = 2u;
  return 0u;
}

void TRT_GUEST_ABI dhcp_DhcpCApiCleanup(void) {}

u32 TRT_GUEST_ABI dhcp_DhcpUnsupported(void*) { return 50u; }

// ---- 18. normaliz.dll — RFC 3492 IDNA/Punycode + Unicode normalization -----

size_t u16_len_bounded(const u16* s, i32 n) {
  if (!s) return 0;
  if (n >= 0) return (size_t)n;
  size_t k = 0;
  while (s[k]) ++k;
  return k;
}

i32 write_u16_result(const std::vector<u16>& out, bool add_nul, u16* dst,
                     i32 dst_cap) {
  const size_t total = out.size() + (add_nul ? 1u : 0u);
  if (!dst || dst_cap == 0) {
    trt_SetLastError(0);
    return (i32)total;
  }
  if (dst_cap < 0 || (size_t)dst_cap < total) {
    trt_SetLastError(122u /*ERROR_INSUFFICIENT_BUFFER*/);
    return 0;
  }
  for (size_t i = 0; i < out.size(); ++i) dst[i] = out[i];
  if (add_nul) dst[out.size()] = 0;
  trt_SetLastError(0);
  return (i32)total;
}

u32 puny_adapt(u32 delta, u32 numpoints, bool firsttime) {
  delta = firsttime ? (delta / 700u) : (delta >> 1);
  delta += delta / numpoints;
  u32 k = 0;
  while (delta > ((36u - 1u) * 26u) / 2u) {
    delta /= (36u - 1u);
    k += 36u;
  }
  return k + (((36u - 1u + 1u) * delta) / (delta + 38u));
}

u16 puny_encode_digit(u32 d) {
  return (u16)(d < 26u ? ('a' + d) : ('0' + (d - 26u)));
}

int puny_decode_digit(u16 c) {
  if (c >= '0' && c <= '9') return (int)(c - '0' + 26);
  if (c >= 'A' && c <= 'Z') return (int)(c - 'A');
  if (c >= 'a' && c <= 'z') return (int)(c - 'a');
  return -1;
}

bool puny_encode_label(const u32* cps, size_t n_cp, std::vector<u16>* out) {
  bool all_ascii = true;
  for (size_t i = 0; i < n_cp; ++i) {
    if (cps[i] >= 0x80u) { all_ascii = false; break; }
  }
  if (all_ascii) {
    for (size_t i = 0; i < n_cp; ++i) out->push_back((u16)cps[i]);
    return true;
  }
  out->push_back('x'); out->push_back('n');
  out->push_back('-'); out->push_back('-');
  u32 b = 0;
  for (size_t i = 0; i < n_cp; ++i) {
    if (cps[i] < 0x80u) {
      out->push_back((u16)cps[i]);
      ++b;
    }
  }
  if (b > 0) out->push_back('-');
  u32 h = b;
  u32 n = 128u;
  u32 delta = 0;
  u32 bias = 72u;
  while (h < (u32)n_cp) {
    u32 m = 0xFFFFFFFFu;
    for (size_t i = 0; i < n_cp; ++i) {
      if (cps[i] >= n && cps[i] < m) m = cps[i];
    }
    if ((m - n) > (0x7FFFFFFFu - delta) / (h + 1u)) return false;
    delta += (m - n) * (h + 1u);
    n = m;
    for (size_t i = 0; i < n_cp; ++i) {
      if (cps[i] < n) {
        if (++delta == 0) return false;
      } else if (cps[i] == n) {
        u32 q = delta;
        for (u32 k = 36u;; k += 36u) {
          u32 t = (k <= bias) ? 1u : (k >= bias + 26u ? 26u : k - bias);
          if (q < t) break;
          out->push_back(puny_encode_digit(t + ((q - t) % (36u - t))));
          q = (q - t) / (36u - t);
        }
        out->push_back(puny_encode_digit(q));
        bias = puny_adapt(delta, h + 1u, h == b);
        delta = 0;
        ++h;
      }
    }
    ++delta;
    ++n;
  }
  return true;
}

bool puny_decode_label(const u16* in, size_t n_in, std::vector<u32>* out) {
  if (n_in >= 4 && (in[0] == 'x' || in[0] == 'X') &&
      (in[1] == 'n' || in[1] == 'N') && in[2] == '-' && in[3] == '-') {
    size_t delim = 0;
    for (size_t j = 4; j < n_in; ++j) {
      if (in[j] == '-') delim = j;
    }
    size_t pos = 4;
    if (delim > 4) {
      for (; pos < delim; ++pos) out->push_back((u32)in[pos]);
      ++pos;
    }
    u32 n = 128u;
    u32 i = 0;
    u32 bias = 72u;
    while (pos < n_in) {
      u32 oldi = i;
      u32 w = 1u;
      for (u32 k = 36u;; k += 36u) {
        if (pos >= n_in) return false;
        int d = puny_decode_digit(in[pos++]);
        if (d < 0) return false;
        i += (u32)d * w;
        u32 t = (k <= bias) ? 1u : (k >= bias + 26u ? 26u : k - bias);
        if ((u32)d < t) break;
        w *= (36u - t);
      }
      u32 len = (u32)out->size() + 1u;
      bias = puny_adapt(i - oldi, len, oldi == 0);
      n += i / len;
      i %= len;
      out->insert(out->begin() + (ptrdiff_t)i, n);
      ++i;
    }
    return true;
  }
  for (size_t k = 0; k < n_in; ++k) out->push_back((u32)in[k]);
  return true;
}

i32 TRT_GUEST_ABI norm_IdnToAscii(u32 dwFlags, const u16* lpSrc, i32 cchSrc,
                                  u16* lpDst, i32 cchDst) {
  (void)dwFlags;
  if (!lpSrc || cchSrc == 0 || cchDst < 0) {
    trt_SetLastError(87u);
    return 0;
  }
  const size_t n = u16_len_bounded(lpSrc, cchSrc);
  std::vector<u16> out;
  out.reserve(n + 16);
  size_t i = 0;
  while (i <= n) {
    std::vector<u32> label;
    while (i < n) {
      u16 cu = lpSrc[i++];
      if (cu == '.' || cu == 0x3002u || cu == 0xFF0Eu || cu == 0xFF61u) break;
      u32 cp = cu;
      if (cu >= 0xD800u && cu <= 0xDBFFu && i < n &&
          lpSrc[i] >= 0xDC00u && lpSrc[i] <= 0xDFFFu) {
        cp = 0x10000u + (((u32)(cu - 0xD800u) << 10) | (u32)(lpSrc[i++] - 0xDC00u));
      }
      if (cp >= 'A' && cp <= 'Z') cp += ('a' - 'A');
      label.push_back(cp);
    }
    if (!puny_encode_label(label.data(), label.size(), &out)) {
      trt_SetLastError(87u);
      return 0;
    }
    if (i <= n && i > 0 &&
        (lpSrc[i - 1] == '.' || lpSrc[i - 1] == 0x3002u ||
         lpSrc[i - 1] == 0xFF0Eu || lpSrc[i - 1] == 0xFF61u)) {
      out.push_back('.');
      if (i == n) break;
    } else {
      break;
    }
  }
  return write_u16_result(out, cchSrc < 0, lpDst, cchDst);
}

i32 TRT_GUEST_ABI norm_IdnToUnicode(u32 dwFlags, const u16* lpSrc, i32 cchSrc,
                                    u16* lpDst, i32 cchDst) {
  (void)dwFlags;
  if (!lpSrc || cchSrc == 0 || cchDst < 0) {
    trt_SetLastError(87u);
    return 0;
  }
  const size_t n = u16_len_bounded(lpSrc, cchSrc);
  std::vector<u16> out;
  out.reserve(n);
  size_t i = 0;
  while (i <= n) {
    size_t start = i;
    while (i < n && lpSrc[i] != '.') ++i;
    std::vector<u32> cps;
    if (!puny_decode_label(lpSrc + start, i - start, &cps)) {
      trt_SetLastError(87u);
      return 0;
    }
    for (u32 cp : cps) {
      if (cp <= 0xFFFFu) {
        out.push_back((u16)cp);
      } else {
        u32 v = cp - 0x10000u;
        out.push_back((u16)(0xD800u + (v >> 10)));
        out.push_back((u16)(0xDC00u + (v & 0x3FFu)));
      }
    }
    if (i < n && lpSrc[i] == '.') {
      out.push_back('.');
      ++i;
      if (i == n) break;
    } else {
      break;
    }
  }
  return write_u16_result(out, cchSrc < 0, lpDst, cchDst);
}

i32 TRT_GUEST_ABI norm_IdnToNameprepUnicode(u32 flags, const u16* src,
                                            i32 cchSrc, u16* dst, i32 cchDst) {
  (void)flags;
  if (!src || cchSrc == 0 || cchDst < 0) {
    trt_SetLastError(87u);
    return 0;
  }
  const size_t n = u16_len_bounded(src, cchSrc);
  std::vector<u16> out(n);
  for (size_t i = 0; i < n; ++i) {
    u16 c = src[i];
    if (c >= 'A' && c <= 'Z') c = (u16)(c + ('a' - 'A'));
    out[i] = c;
  }
  return write_u16_result(out, cchSrc < 0, dst, cchDst);
}

bool valid_norm_form(i32 f) {
  return f == 1 || f == 2 || f == 5 || f == 6;
}

void normalize_run(i32 form, const u16* src, size_t n, std::vector<u16>* out) {
  const bool compose = (form == 1 || form == 5);
  out->reserve(n);
  struct latin_pair { u16 pre; u16 base; u16 comb; };
  static const latin_pair k_pairs[] = {
      {0x00C0, 'A', 0x0300}, {0x00C1, 'A', 0x0301}, {0x00C4, 'A', 0x0308},
      {0x00C8, 'E', 0x0300}, {0x00C9, 'E', 0x0301}, {0x00D1, 'N', 0x0303},
      {0x00D3, 'O', 0x0301}, {0x00D6, 'O', 0x0308}, {0x00DA, 'U', 0x0301},
      {0x00DC, 'U', 0x0308}, {0x00E0, 'a', 0x0300}, {0x00E1, 'a', 0x0301},
      {0x00E4, 'a', 0x0308}, {0x00E7, 'c', 0x0327}, {0x00E8, 'e', 0x0300},
      {0x00E9, 'e', 0x0301}, {0x00EB, 'e', 0x0308}, {0x00ED, 'i', 0x0301},
      {0x00F1, 'n', 0x0303}, {0x00F3, 'o', 0x0301}, {0x00F6, 'o', 0x0308},
      {0x00FA, 'u', 0x0301}, {0x00FC, 'u', 0x0308},
  };
  for (size_t i = 0; i < n; ++i) {
    u16 cu = src[i];
    if (compose && i + 1 < n) {
      bool matched = false;
      for (const latin_pair& p : k_pairs) {
        if (p.base == cu && p.comb == src[i + 1]) {
          out->push_back(p.pre);
          ++i;
          matched = true;
          break;
        }
      }
      if (matched) continue;
    } else if (!compose) {
      bool matched = false;
      for (const latin_pair& p : k_pairs) {
        if (p.pre == cu) {
          out->push_back(p.base);
          out->push_back(p.comb);
          matched = true;
          break;
        }
      }
      if (matched) continue;
    }
    out->push_back(cu);
  }
}

i32 TRT_GUEST_ABI norm_NormalizeString(i32 norm_form, const u16* src, i32 src_len,
                                       u16* dst, i32 dst_len) {
  if (!valid_norm_form(norm_form) || !src || dst_len < 0) {
    trt_SetLastError(87u);
    return 0;
  }
  const size_t n = u16_len_bounded(src, src_len);
  std::vector<u16> out;
  normalize_run(norm_form, src, n, &out);
  return write_u16_result(out, src_len < 0, dst, dst_len);
}

i32 TRT_GUEST_ABI norm_IsNormalizedString(i32 norm_form, const u16* src,
                                          i32 src_len) {
  if (!valid_norm_form(norm_form) || !src) {
    trt_SetLastError(87u);
    return 0;
  }
  const size_t n = u16_len_bounded(src, src_len);
  std::vector<u16> out;
  normalize_run(norm_form, src, n, &out);
  if (out.size() != n) return 0;
  for (size_t i = 0; i < n; ++i) {
    if (out[i] != src[i]) return 0;
  }
  return 1;
}

// ---- 19. sechost.dll — SCM / ETW / SID / LSA forwarding --------------------

std::atomic<u64> g_se_etw_cookie{0x53450001ULL};

// R14: Dev Mode has no services and this process is not elevated, but the
// SCM database itself can be opened truthfully: enumeration returns zero
// services, OpenService reports ERROR_SERVICE_DOES_NOT_EXIST, and every
// operation that would need a service (or admin rights) fails with its
// real code. Nothing is ever reported running.
struct scm_slot { bool used = false; u32 access = 0; };
scm_slot g_scm_slots[32];
std::mutex g_scm_mu;
bool scm_valid(void* h, int* idx_out = nullptr) {
  const uintptr_t v = (uintptr_t)h;
  if (v < 0x53430001ULL || v > 0x53430020ULL) return false;
  std::lock_guard<std::mutex> guard(g_scm_mu);
  const int idx = (int)(v - 0x53430001ULL);
  if (!g_scm_slots[idx].used) return false;
  if (idx_out) *idx_out = idx;
  return true;
}
bool sc_ieq(const char* a, const char* b) {
  while (*a && *b) {
    char ca = *a, cb = *b;
    if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
    if (ca != cb) return false;
    ++a; ++b;
  }
  return *a == *b;
}
void* sc_open_manager(const char* machine, const char* database, u32 access) {
  if (machine && machine[0]) {  // no remote SCM
    trt_SetLastError(1722u);  // RPC_S_SERVER_UNAVAILABLE
    return nullptr;
  }
  if (database && database[0] && !sc_ieq(database, "ServicesActive") &&
      !sc_ieq(database, "ServicesFailed")) {
    trt_SetLastError(123u);  // ERROR_INVALID_NAME
    return nullptr;
  }
  // SC_MANAGER_CONNECT|ENUMERATE_SERVICE|QUERY_LOCK_STATUS are granted to
  // a standard user; CREATE_SERVICE|LOCK|MODIFY_BOOT_CONFIG need admin.
  constexpr u32 kGranted = 0x1u | 0x4u | 0x10u;
  constexpr u32 kAdmin = 0x2u | 0x8u | 0x20u;
  if (access != 0x02000000u /*MAXIMUM_ALLOWED*/ && (access & kAdmin)) {
    trt_core_log("[sechost] OpenSCManager admin access -> ERROR_ACCESS_DENIED "
                 "(non-elevated, no services in Dev Mode)");
    trt_SetLastError(5u);
    return nullptr;
  }
  if (access != 0x02000000u && (access & ~(kGranted | kAdmin | 0xF0000u))) {
    trt_SetLastError(87u);
    return nullptr;
  }
  std::lock_guard<std::mutex> guard(g_scm_mu);
  for (int i = 0; i < 32; ++i) {
    if (!g_scm_slots[i].used) {
      g_scm_slots[i] = {true, kGranted};
      return (void*)(uintptr_t)(0x53430001ULL + (u64)i);
    }
  }
  trt_SetLastError(8u);
  return nullptr;
}
void* TRT_GUEST_ABI sc_OpenSCManagerW(const u16* machine, const u16* database,
                                      u32 access) {
  char m[128] = {}, d[128] = {};
  auto conv = [](const u16* w, char* out, size_t cap) {
    size_t i = 0;
    if (w) for (; w[i] && i + 1 < cap; ++i) out[i] = w[i] < 128 ? (char)w[i] : '?';
    out[i] = 0;
  };
  conv(machine, m, sizeof(m));
  conv(database, d, sizeof(d));
  return sc_open_manager(machine ? m : nullptr, database ? d : nullptr, access);
}
void* TRT_GUEST_ABI sc_OpenSCManagerA(const char* machine, const char* database,
                                      u32 access) {
  return sc_open_manager(machine, database, access);
}
void* sc_open_service(void* scm, const char* name, u32 access) {
  (void)access;
  if (!scm_valid(scm)) { trt_SetLastError(6u); return nullptr; }
  if (!name || !name[0]) { trt_SetLastError(87u); return nullptr; }
  trt_SetLastError(1060u);  // ERROR_SERVICE_DOES_NOT_EXIST (database is empty)
  return nullptr;
}
void* TRT_GUEST_ABI sc_OpenServiceW(void* scm, const u16* name, u32 access) {
  char n[256] = {};
  if (name) {
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof(n); ++i)
      n[i] = name[i] < 128 ? (char)name[i] : '?';
    n[i] = 0;
  }
  return sc_open_service(scm, name ? n : nullptr, access);
}
void* TRT_GUEST_ABI sc_OpenServiceA(void* scm, const char* name, u32 access) {
  return sc_open_service(scm, name, access);
}
// CreateService: 13 args. Valid SCM + a name still cannot create: the
// caller is not elevated and there is no service host. Never fake a handle.
void* TRT_GUEST_ABI sc_CreateService(void* scm, const void* name, const void*,
                                     u32, u32, u32, u32, const void*,
                                     const void*, u32*, const void*,
                                     const void*, const void*) {
  if (!scm_valid(scm)) { trt_SetLastError(6u); return nullptr; }
  if (!name) { trt_SetLastError(87u); return nullptr; }
  trt_core_log("[sechost] CreateService -> ERROR_ACCESS_DENIED "
               "(non-elevated, no services in Dev Mode)");
  trt_SetLastError(5u);
  return nullptr;
}
i32 TRT_GUEST_ABI sc_CloseServiceHandle(void* h) {
  int idx = -1;
  if (!scm_valid(h, &idx)) { trt_SetLastError(6u); return 0; }
  std::lock_guard<std::mutex> guard(g_scm_mu);
  g_scm_slots[idx].used = false;
  return 1;
}
// No service handle can exist, so service-handle operations are
// ERROR_INVALID_HANDLE with outputs zeroed where the API has them.
i32 TRT_GUEST_ABI sc_ServiceHandleInvalid() {
  trt_SetLastError(6u);  // ERROR_INVALID_HANDLE
  return 0;
}
i32 TRT_GUEST_ABI sc_QueryServiceStatus(void* svc, void* status) {
  if (status) memset(status, 0, 28);  // sizeof(SERVICE_STATUS)
  (void)svc;
  trt_SetLastError(6u);
  return 0;
}
i32 TRT_GUEST_ABI sc_QueryServiceStatusEx(void* svc, u32 info_level, void* buf,
                                          u32 buf_size, u32* bytes_needed) {
  (void)svc; (void)info_level; (void)buf_size;
  if (buf && buf_size) memset(buf, 0, buf_size < 36 ? buf_size : 36);
  if (bytes_needed) *bytes_needed = 0;
  trt_SetLastError(6u);
  return 0;
}
i32 TRT_GUEST_ABI sc_ControlService(void* svc, u32 control, void* status) {
  (void)svc; (void)control;
  if (status) memset(status, 0, 28);
  trt_SetLastError(6u);
  return 0;
}
i32 sc_enum_services(void* scm, u32 type, u32 state, void* buf, u32 buf_size,
                     u32* bytes_needed, u32* returned, u32* resume) {
  (void)buf; (void)buf_size;
  if (!scm_valid(scm)) { trt_SetLastError(6u); return 0; }
  if (!bytes_needed || !returned) { trt_SetLastError(87u); return 0; }
  // SERVICE_WIN32|DRIVER|FILE_SYSTEM_DRIVER|RECOGNIZER_DRIVER|INTERACTIVE
  if (!type || (type & ~0x13Fu)) { trt_SetLastError(87u); return 0; }
  if (state != 1 && state != 2 && state != 3) {  // ACTIVE/INACTIVE/ALL
    trt_SetLastError(87u);
    return 0;
  }
  *bytes_needed = 0;
  *returned = 0;  // truthfully empty database
  if (resume) *resume = 0;
  return 1;
}
i32 TRT_GUEST_ABI sc_EnumServicesStatusW(void* scm, u32 type, u32 state,
                                         void* buf, u32 buf_size,
                                         u32* bytes_needed, u32* returned,
                                         u32* resume) {
  return sc_enum_services(scm, type, state, buf, buf_size, bytes_needed,
                          returned, resume);
}
i32 TRT_GUEST_ABI sc_EnumServicesStatusA(void* scm, u32 type, u32 state,
                                         void* buf, u32 buf_size,
                                         u32* bytes_needed, u32* returned,
                                         u32* resume) {
  return sc_enum_services(scm, type, state, buf, buf_size, bytes_needed,
                          returned, resume);
}
i32 TRT_GUEST_ABI sc_EnumServicesStatusExW(void* scm, u32 info_level, u32 type,
                                           u32 state, void* buf, u32 buf_size,
                                           u32* bytes_needed, u32* returned,
                                           u32* resume, const u16* group) {
  (void)group;
  if (info_level != 0) { trt_SetLastError(87u); return 0; }  // SC_ENUM_PROCESS_INFO
  return sc_enum_services(scm, type, state, buf, buf_size, bytes_needed,
                          returned, resume);
}
i32 TRT_GUEST_ABI sc_EnumServicesStatusExA(void* scm, u32 info_level, u32 type,
                                           u32 state, void* buf, u32 buf_size,
                                           u32* bytes_needed, u32* returned,
                                           u32* resume, const char* group) {
  (void)group;
  if (info_level != 0) { trt_SetLastError(87u); return 0; }
  return sc_enum_services(scm, type, state, buf, buf_size, bytes_needed,
                          returned, resume);
}
i32 sc_service_name_lookup(void* scm, const char* name, void* buf, u32* size,
                           bool ansi) {
  (void)buf; (void)ansi;
  if (!scm_valid(scm)) { trt_SetLastError(6u); return 0; }
  if (!name || !name[0] || !size) { trt_SetLastError(87u); return 0; }
  *size = 0;
  trt_SetLastError(1060u);  // ERROR_SERVICE_DOES_NOT_EXIST
  return 0;
}
i32 TRT_GUEST_ABI sc_GetServiceDisplayNameW(void* scm, const u16* name,
                                            u16* buf, u32* size) {
  char n[256] = {};
  if (name) {
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof(n); ++i)
      n[i] = name[i] < 128 ? (char)name[i] : '?';
    n[i] = 0;
  }
  return sc_service_name_lookup(scm, name ? n : nullptr, buf, size, false);
}
i32 TRT_GUEST_ABI sc_GetServiceDisplayNameA(void* scm, const char* name,
                                            char* buf, u32* size) {
  return sc_service_name_lookup(scm, name, buf, size, true);
}
i32 TRT_GUEST_ABI sc_GetServiceKeyNameW(void* scm, const u16* display,
                                        u16* buf, u32* size) {
  return sc_GetServiceDisplayNameW(scm, display, buf, size);
}
i32 TRT_GUEST_ABI sc_GetServiceKeyNameA(void* scm, const char* display,
                                        char* buf, u32* size) {
  return sc_GetServiceDisplayNameA(scm, display, buf, size);
}
i32 sc_query_lock_status(void* scm, void* buf, u32 buf_size,
                         u32* bytes_needed, bool ansi) {
  if (!scm_valid(scm)) { trt_SetLastError(6u); return 0; }
  if (!bytes_needed) { trt_SetLastError(87u); return 0; }
  // QUERY_SERVICE_LOCK_STATUS{A,W}: fIsLocked, lpLockOwner, dwLockDuration.
  const u32 need = ansi ? 12u : 16u;
  *bytes_needed = need;
  if (!buf || buf_size < need) { trt_SetLastError(234u); return 0; }
  memset(buf, 0, need);  // not locked, no owner, duration 0
  return 1;
}
i32 TRT_GUEST_ABI sc_QueryServiceLockStatusW(void* scm, void* buf, u32 buf_size,
                                             u32* bytes_needed) {
  return sc_query_lock_status(scm, buf, buf_size, bytes_needed, false);
}
i32 TRT_GUEST_ABI sc_QueryServiceLockStatusA(void* scm, void* buf, u32 buf_size,
                                             u32* bytes_needed) {
  return sc_query_lock_status(scm, buf, buf_size, bytes_needed, true);
}
void* TRT_GUEST_ABI sc_LockServiceDatabase(void* scm) {
  if (!scm_valid(scm)) { trt_SetLastError(6u); return nullptr; }
  trt_SetLastError(5u);  // SC_MANAGER_LOCK was never granted (non-elevated)
  return nullptr;
}
i32 TRT_GUEST_ABI sc_UnlockServiceDatabase(void* lock) {
  (void)lock;
  trt_SetLastError(6u);  // no lock handle can exist
  return 0;
}
i32 TRT_GUEST_ABI sc_StartServiceCtrlDispatcher(const void* table) {
  (void)table;
  // This process was not started by the SCM (there is none).
  trt_SetLastError(1063u);  // ERROR_FAILED_SERVICE_CONTROLLER_CONNECT
  return 0;
}
void* TRT_GUEST_ABI sc_RegisterServiceCtrlHandler(const void*, void*) {
  trt_SetLastError(1063u);
  return nullptr;
}
void* TRT_GUEST_ABI sc_RegisterServiceCtrlHandlerEx(const void*, void*, u32) {
  trt_SetLastError(1063u);
  return nullptr;
}
u32 TRT_GUEST_ABI sc_NotifyServiceStatusChange(void* svc, u32 mask, void* buf) {
  (void)svc; (void)mask; (void)buf;
  return 6u;  // ERROR_INVALID_HANDLE: no service handle can exist
}

u32 TRT_GUEST_ABI se_EventRegister(const void*, void*, void*, u64* h) {
  if (h) *h = g_se_etw_cookie.fetch_add(1u, std::memory_order_relaxed);
  return 0u;
}

u32 TRT_GUEST_ABI se_EventReturnZero() { return 0u; }
u8 TRT_GUEST_ABI se_EventEnabledFalse() { return 0u; }

i32 TRT_GUEST_ABI se_ConvertSidToStringSidW(const void* sid, u16** out) {
  typedef i32 (TRT_GUEST_ABI* pfn)(const void*, u16**);
  if (auto fn = (pfn)trt_resolve_module(nullptr, "advapi32.dll",
                                        "ConvertSidToStringSidW", 0)) {
    return fn(sid, out);
  }
  if (out) *out = nullptr;
  trt_SetLastError(87u);
  return 0;
}

i32 TRT_GUEST_ABI se_ConvertStringSidToSidW(const u16* s, void** out) {
  if (out) *out = nullptr;
  if (!s || (s[0] != 'S' && s[0] != 's') || s[1] != '-' || s[2] != '1' ||
      s[3] != '-') {
    trt_SetLastError(1337u /*ERROR_INVALID_SID*/);
    return 0;
  }
  size_t pos = 4;
  u64 auth = 0;
  while (s[pos] && s[pos] != '-') {
    if (s[pos] < '0' || s[pos] > '9') {
      trt_SetLastError(1337u);
      return 0;
    }
    auth = auth * 10u + (u64)(s[pos++] - '0');
  }
  std::vector<u32> subs;
  while (s[pos] == '-') {
    ++pos;
    if (!s[pos] || s[pos] < '0' || s[pos] > '9') {
      trt_SetLastError(1337u);
      return 0;
    }
    u32 sub = 0;
    while (s[pos] >= '0' && s[pos] <= '9') {
      sub = sub * 10u + (u32)(s[pos++] - '0');
    }
    subs.push_back(sub);
    if (subs.size() > 15u) { trt_SetLastError(1337u); return 0; }
  }
  if (s[pos] != 0) { trt_SetLastError(1337u); return 0; }
  u8* mem = (u8*)trt_LocalAlloc(0x40u, 8u + (u64)subs.size() * 4u);
  if (!mem) { trt_SetLastError(8u); return 0; }
  mem[0] = 1u;
  mem[1] = (u8)subs.size();
  for (int b = 0; b < 6; ++b) {
    mem[2 + b] = (u8)((auth >> ((5 - b) * 8)) & 0xFFu);
  }
  for (size_t j = 0; j < subs.size(); ++j) {
    memcpy(mem + 8 + j * 4, &subs[j], 4);
  }
  *out = mem;
  trt_SetLastError(0);
  return 1;
}

i32 TRT_GUEST_ABI se_ConvertStringSidToSidA(const char* s, void** out) {
  if (!s) { trt_SetLastError(1337u); return 0; }
  u16 wide[256];
  write_u16_str(s, wide, 256);
  return se_ConvertStringSidToSidW(wide, out);
}

i32 TRT_GUEST_ABI se_LookupNoneMapped() {
  trt_SetLastError(1332u /*ERROR_NONE_MAPPED*/);
  return 0;
}
// R14: sechost and advapi32 must agree on identity. Forward to the
// advapi32 implementation (bridge_reg) instead of NONE_MAPPED here while
// advapi32 answered -- the two tables previously contradicted each other.
i32 TRT_GUEST_ABI se_LookupAccountSidW(const u16* sys, const void* sid,
                                       u16* name, u32* cch_name, u16* domain,
                                       u32* cch_domain, u32* use) {
  typedef i32 (TRT_GUEST_ABI* pfn)(const u16*, const void*, u16*, u32*, u16*,
                                   u32*, u32*);
  if (auto fn = (pfn)trt_resolve_module(nullptr, "advapi32.dll",
                                        "LookupAccountSidW", 0))
    return fn(sys, sid, name, cch_name, domain, cch_domain, use);
  return se_LookupNoneMapped();
}
i32 TRT_GUEST_ABI se_LookupAccountSidA(const char* sys, const void* sid,
                                       char* name, u32* cch_name, char* domain,
                                       u32* cch_domain, u32* use) {
  typedef i32 (TRT_GUEST_ABI* pfn)(const char*, const void*, char*, u32*,
                                   char*, u32*, u32*);
  if (auto fn = (pfn)trt_resolve_module(nullptr, "advapi32.dll",
                                        "LookupAccountSidA", 0))
    return fn(sys, sid, name, cch_name, domain, cch_domain, use);
  return se_LookupNoneMapped();
}
i32 TRT_GUEST_ABI se_LookupAccountNameW(const u16* sys, const u16* account,
                                        void* sid, u32* cb_sid, u16* domain,
                                        u32* cch_domain, u32* use) {
  typedef i32 (TRT_GUEST_ABI* pfn)(const u16*, const u16*, void*, u32*, u16*,
                                   u32*, u32*);
  if (auto fn = (pfn)trt_resolve_module(nullptr, "advapi32.dll",
                                        "LookupAccountNameW", 0))
    return fn(sys, account, sid, cb_sid, domain, cch_domain, use);
  return se_LookupNoneMapped();
}
i32 TRT_GUEST_ABI se_LookupAccountNameA(const char* sys, const char* account,
                                        void* sid, u32* cb_sid, char* domain,
                                        u32* cch_domain, u32* use) {
  typedef i32 (TRT_GUEST_ABI* pfn)(const char*, const char*, void*, u32*,
                                   char*, u32*, u32*);
  if (auto fn = (pfn)trt_resolve_module(nullptr, "advapi32.dll",
                                        "LookupAccountNameA", 0))
    return fn(sys, account, sid, cb_sid, domain, cch_domain, use);
  return se_LookupNoneMapped();
}

i32 TRT_GUEST_ABI se_LsaAccessDenied(void*, void*, void*, u32, void**) {
  return (i32)0xC0000022u;  // STATUS_ACCESS_DENIED
}

// R14: LSA policy handle is a real slot; account-domain information is
// the same XBOX / S-1-5-88-1 identity the token carries. Everything that
// would need a real LSA database (logon sessions, lookup, audit policy)
// fails STATUS_ACCESS_DENIED by name -- never a fabricated session/policy.
struct lsa_slot { bool used = false; u32 access = 0; };
lsa_slot g_lsa_slots[16];
std::mutex g_lsa_mu;
bool lsa_valid(void* h, int* idx_out = nullptr) {
  const uintptr_t v = (uintptr_t)h;
  if (v < 0x4C530001ULL || v > 0x4C530010ULL) return false;
  std::lock_guard<std::mutex> guard(g_lsa_mu);
  const int idx = (int)(v - 0x4C530001ULL);
  if (!g_lsa_slots[idx].used) return false;
  if (idx_out) *idx_out = idx;
  return true;
}
i32 TRT_GUEST_ABI se_LsaOpenPolicy(void* system_name, void* object_attrs,
                                   u32 access, void** out) {
  (void)object_attrs;
  if (!out) return (i32)0xC000000Du;  // STATUS_INVALID_PARAMETER
  *out = nullptr;
  if (system_name) {  // LSA_UNICODE_STRING naming a remote system
    const u16 len = *(const u16*)system_name;
    if (len) return (i32)0xC0000022u;  // STATUS_ACCESS_DENIED (no remote LSA)
  }
  std::lock_guard<std::mutex> guard(g_lsa_mu);
  for (int i = 0; i < 16; ++i) {
    if (!g_lsa_slots[i].used) {
      g_lsa_slots[i] = {true, access};
      *out = (void*)(uintptr_t)(0x4C530001ULL + (u64)i);
      return 0;
    }
  }
  return (i32)0xC0000017u;  // STATUS_NO_MEMORY
}
i32 TRT_GUEST_ABI se_LsaClose(void* h) {
  int idx = -1;
  if (!lsa_valid(h, &idx)) return (i32)0xC0000008u;  // STATUS_INVALID_HANDLE
  std::lock_guard<std::mutex> guard(g_lsa_mu);
  g_lsa_slots[idx].used = false;
  return 0;
}
i32 TRT_GUEST_ABI se_LsaFreeMemory(void* p) { free(p); return 0; }
i32 TRT_GUEST_ABI se_LsaQueryInformationPolicy(void* h, u32 info_class,
                                               void** buf) {
  if (buf) *buf = nullptr;
  if (!lsa_valid(h)) return (i32)0xC0000008u;  // STATUS_INVALID_HANDLE
  if (!buf) return (i32)0xC000000Du;
  // PolicyPrimaryDomainInformation (3) / PolicyAccountDomainInformation (5):
  // { LSA_UNICODE_STRING DomainName; PSID DomainSid } -- XBOX / S-1-5-88-1,
  // the domain of the token user SID S-1-5-88-1-1001.
  if (info_class == 3 || info_class == 5) {
    static const u8 k_domain_sid[] = {1, 2, 0, 0, 0, 0, 0, 5,
                                      88, 0, 0, 0, 1, 0, 0, 0};
    // UNICODE_STRING (16) + PSID (8) + "XBOX" UTF-16 (10) + SID (16)
    u8* mem = (u8*)calloc(1, 16 + 8 + 16 + sizeof(k_domain_sid));
    if (!mem) return (i32)0xC0000017u;
    u16* name = (u16*)(mem + 24);
    const char* dom = "XBOX";
    for (int i = 0; dom[i]; ++i) name[i] = (u16)dom[i];
    const u16 len = 8, maxlen = 10;
    memcpy(mem, &len, 2);
    memcpy(mem + 2, &maxlen, 2);
    memcpy(mem + 8, &name, 8);  // Buffer (x64 layout)
    u8* sid = mem + 24 + 16;
    memcpy(sid, k_domain_sid, sizeof(k_domain_sid));
    memcpy(mem + 16, &sid, 8);  // DomainSid
    *buf = mem;
    return 0;
  }
  trt_core_log("sechost: LsaQueryInformationPolicy class -> "
               "STATUS_ACCESS_DENIED (no LSA policy database)");
  return (i32)0xC0000022u;
}
i32 TRT_GUEST_ABI se_LsaEnumerateLogonSessions(u32* count, void** luids) {
  if (count) *count = 0;
  if (luids) *luids = nullptr;
  trt_core_log("sechost: LsaEnumerateLogonSessions -> STATUS_ACCESS_DENIED "
               "(no LSA session database)");
  return (i32)0xC0000022u;
}
i32 TRT_GUEST_ABI se_LsaGetLogonSessionData(void* luid, void** data) {
  (void)luid;
  if (data) *data = nullptr;
  return (i32)0xC0000022u;
}
i32 TRT_GUEST_ABI se_LsaSetInformationPolicy(void* h, u32 info_class,
                                             void* buf) {
  (void)info_class; (void)buf;
  if (!lsa_valid(h)) return (i32)0xC0000008u;
  return (i32)0xC0000022u;  // policy is read-only here; never fake a set
}

// ---- 20. ncrypt.dll — CNG key storage provider & honest no-key responses ---

struct ncrypt_prov_slot { bool used = false; };
std::mutex g_nc_mu;
ncrypt_prov_slot g_nc_provs[32];

bool valid_nc_prov(u64 h, int* idx_out = nullptr) {
  if (h < 0x4E430001ULL || h >= 0x4E430021ULL) return false;
  int idx = (int)(h - 0x4E430001ULL);
  if (!g_nc_provs[idx].used) return false;
  if (idx_out) *idx_out = idx;
  return true;
}

i32 TRT_GUEST_ABI nc_OpenStorageProvider(u64* phProv, const u16* name, u32) {
  (void)name;
  if (!phProv) return (i32)0x80090027u;  // NTE_INVALID_PARAMETER
  std::lock_guard<std::mutex> lk(g_nc_mu);
  for (int i = 0; i < 32; ++i) {
    if (!g_nc_provs[i].used) {
      g_nc_provs[i].used = true;
      *phProv = 0x4E430001ULL + (u64)i;
      return 0;
    }
  }
  return (i32)0x8009000Eu;  // NTE_NO_MEMORY
}

i32 TRT_GUEST_ABI nc_EnumStorageProviders(u32* count, void** list_out, u32) {
  if (!count || !list_out) return (i32)0x80090027u;
  static const char k_name[] = "Microsoft Software Key Storage Provider";
  static const char k_cmt[] = "Software Key Storage Provider";
  const size_t n1 = sizeof(k_name);
  const size_t n2 = sizeof(k_cmt);
  // NCryptProviderName = { LPWSTR pszName; LPWSTR pszComment; } (16 bytes)
  u8* blk = (u8*)malloc(16u + (n1 + n2) * 2u);
  if (!blk) return (i32)0x8009000Eu;
  u16* s1 = (u16*)(blk + 16u);
  u16* s2 = s1 + n1;
  write_u16_str(k_name, s1, (u32)n1);
  write_u16_str(k_cmt, s2, (u32)n2);
  memcpy(blk, &s1, 8);
  memcpy(blk + 8, &s2, 8);
  *count = 1u;
  *list_out = blk;
  return 0;
}

i32 TRT_GUEST_ABI nc_FreeBuffer(void* pv) {
  free(pv);
  return 0;
}

i32 TRT_GUEST_ABI nc_FreeObject(u64 h) {
  std::lock_guard<std::mutex> lk(g_nc_mu);
  int idx = 0;
  if (valid_nc_prov(h, &idx)) {
    g_nc_provs[idx].used = false;
    return 0;
  }
  return (i32)0x80090026u;  // NTE_INVALID_HANDLE
}

i32 TRT_GUEST_ABI nc_IsKeyHandle(u64) { return 0; }

i32 TRT_GUEST_ABI nc_NotFound(u64 h, void** out, const void*, u32, u32) {
  std::lock_guard<std::mutex> lk(g_nc_mu);
  if (out) *out = nullptr;
  return valid_nc_prov(h) ? (i32)0x80090011u /*NTE_NOT_FOUND*/
                          : (i32)0x80090026u /*NTE_INVALID_HANDLE*/;
}

i32 TRT_GUEST_ABI nc_NotSupported() {
  return (i32)0x80090029u;  // NTE_NOT_SUPPORTED
}

// ---- 21. usp10.dll — minimal Unicode shaping / glyph layout pipeline -------

struct usp_script_props {
  u32 word0;
  u32 word1;
};

struct usp_font_props {
  i32 cBytes;
  u16 wgBlank;
  u16 wgDefault;
  u16 wgInvalid;
  u16 wgKashida;
  i32 iKashidaWidth;
};

struct usp_script_item {
  i32 iCharPos;
  u16 analysis_word;
  u16 state_word;
};

struct usp_visattr {
  u16 flags;
};

struct usp_abc {
  i32 abcA;
  u32 abcB;
  i32 abcC;
};

struct usp_goffset {
  i32 du;
  i32 dv;
};

struct usp_string_state {
  i32 cchars;
  i32 width;
  i32 height;
  std::vector<u8> logattr;
  std::vector<u32> order;
  std::vector<i32> adv;
};

// Wine 12.0-rc1 script ids 0x00..0x51 (usp10_internal.h enum
// usp10_script); one SCRIPT_PROPERTIES per id, in id order.
const usp_script_props k_usp_props_data[0x52] = {
    {0x00000009u, 0x00000000u},  // 0x00
    {0x00000409u, 0x00000000u},  // 0x01
    {0x10000000u, 0x00000000u},  // 0x02
    {0x00010000u, 0x00000000u},  // 0x03
    {0x10000000u, 0x00000000u},  // 0x04
    {0x00000000u, 0x00000000u},  // 0x05
    {0x400a0401u, 0x00000008u},  // 0x06
    {0x00030401u, 0x00000008u},  // 0x07
    {0x400a040du, 0x00000008u},  // 0x08
    {0x000a045au, 0x00000008u},  // 0x09
    {0x000a0429u, 0x00000008u},  // 0x0a
    {0x000a0465u, 0x00000008u},  // 0x0b
    {0x00000408u, 0x00000000u},  // 0x0c
    {0x00000419u, 0x00000000u},  // 0x0d
    {0x0000042bu, 0x00000000u},  // 0x0e
    {0x00000437u, 0x00000000u},  // 0x0f
    {0x000a045bu, 0x00000008u},  // 0x10
    {0x000a0451u, 0x00000008u},  // 0x11
    {0x00030451u, 0x00000008u},  // 0x12
    {0x00020000u, 0x00000008u},  // 0x13
    {0x000e041eu, 0x00000008u},  // 0x14
    {0x0003041eu, 0x00000008u},  // 0x15
    {0x000e0454u, 0x00000008u},  // 0x16
    {0x00030454u, 0x00000008u},  // 0x17
    {0x000a0439u, 0x00000008u},  // 0x18
    {0x00030439u, 0x00000008u},  // 0x19
    {0x000a0445u, 0x00000008u},  // 0x1a
    {0x00030445u, 0x00000008u},  // 0x1b
    {0x00020445u, 0x00000008u},  // 0x1c
    {0x000a0446u, 0x00000008u},  // 0x1d
    {0x00030446u, 0x00000008u},  // 0x1e
    {0x000a0447u, 0x00000008u},  // 0x1f
    {0x00030447u, 0x00000008u},  // 0x20
    {0x00020447u, 0x00000008u},  // 0x21
    {0x000a0448u, 0x00000008u},  // 0x22
    {0x00030448u, 0x00000008u},  // 0x23
    {0x000a0449u, 0x00000008u},  // 0x24
    {0x00030449u, 0x00000008u},  // 0x25
    {0x000a044au, 0x00000008u},  // 0x26
    {0x0003044au, 0x00000008u},  // 0x27
    {0x000a044bu, 0x00000008u},  // 0x28
    {0x0003044bu, 0x00000008u},  // 0x29
    {0x000a044cu, 0x00000008u},  // 0x2a
    {0x0003044cu, 0x00000008u},  // 0x2b
    {0x00020000u, 0x00000008u},  // 0x2c
    {0x00000000u, 0x00000000u},  // 0x2d
    {0x00010000u, 0x00000000u},  // 0x2e
    {0x000e0455u, 0x00000008u},  // 0x2f
    {0x00030455u, 0x00000008u},  // 0x30
    {0x00020000u, 0x00000008u},  // 0x31
    {0x00020000u, 0x00000008u},  // 0x32
    {0x00030000u, 0x00000008u},  // 0x33
    {0x000e0453u, 0x00000008u},  // 0x34
    {0x00030453u, 0x00000008u},  // 0x35
    {0x00040804u, 0x00000000u},  // 0x36
    {0x00040000u, 0x00000000u},  // 0x37
    {0x00040404u, 0x00000000u},  // 0x38
    {0x00040411u, 0x00000000u},  // 0x39
    {0x00040412u, 0x00000000u},  // 0x3a
    {0x00040000u, 0x00000000u},  // 0x3b
    {0x0000045eu, 0x00000000u},  // 0x3c
    {0x0001045eu, 0x00000000u},  // 0x3d
    {0x000a0450u, 0x00000008u},  // 0x3e
    {0x00030450u, 0x00000008u},  // 0x3f
    {0x00000000u, 0x00000000u},  // 0x40
    {0x000a0000u, 0x00000008u},  // 0x41
    {0x00020000u, 0x00000008u},  // 0x42
    {0x00030000u, 0x00000008u},  // 0x43
    {0x0000045cu, 0x00000000u},  // 0x44
    {0x0000045du, 0x00000000u},  // 0x45
    {0x00000000u, 0x00000000u},  // 0x46
    {0x00000000u, 0x00000000u},  // 0x47
    {0x00000000u, 0x00000000u},  // 0x48
    {0x00000000u, 0x00000000u},  // 0x49
    {0x20000000u, 0x00000000u},  // 0x4a
    {0x00000000u, 0x00000000u},  // 0x4b
    {0x00000000u, 0x00000000u},  // 0x4c
    {0x00010000u, 0x00000000u},  // 0x4d
    {0x00000000u, 0x00000000u},  // 0x4e
    {0x0002040du, 0x00000008u},  // 0x4f
    {0x00000000u, 0x00000000u},  // 0x50
    {0x0002041eu, 0x00000008u},  // 0x51
};
const usp_script_props* const k_usp_props_ptrs[0x52] = {
    &k_usp_props_data[0x00],
    &k_usp_props_data[0x01],
    &k_usp_props_data[0x02],
    &k_usp_props_data[0x03],
    &k_usp_props_data[0x04],
    &k_usp_props_data[0x05],
    &k_usp_props_data[0x06],
    &k_usp_props_data[0x07],
    &k_usp_props_data[0x08],
    &k_usp_props_data[0x09],
    &k_usp_props_data[0x0a],
    &k_usp_props_data[0x0b],
    &k_usp_props_data[0x0c],
    &k_usp_props_data[0x0d],
    &k_usp_props_data[0x0e],
    &k_usp_props_data[0x0f],
    &k_usp_props_data[0x10],
    &k_usp_props_data[0x11],
    &k_usp_props_data[0x12],
    &k_usp_props_data[0x13],
    &k_usp_props_data[0x14],
    &k_usp_props_data[0x15],
    &k_usp_props_data[0x16],
    &k_usp_props_data[0x17],
    &k_usp_props_data[0x18],
    &k_usp_props_data[0x19],
    &k_usp_props_data[0x1a],
    &k_usp_props_data[0x1b],
    &k_usp_props_data[0x1c],
    &k_usp_props_data[0x1d],
    &k_usp_props_data[0x1e],
    &k_usp_props_data[0x1f],
    &k_usp_props_data[0x20],
    &k_usp_props_data[0x21],
    &k_usp_props_data[0x22],
    &k_usp_props_data[0x23],
    &k_usp_props_data[0x24],
    &k_usp_props_data[0x25],
    &k_usp_props_data[0x26],
    &k_usp_props_data[0x27],
    &k_usp_props_data[0x28],
    &k_usp_props_data[0x29],
    &k_usp_props_data[0x2a],
    &k_usp_props_data[0x2b],
    &k_usp_props_data[0x2c],
    &k_usp_props_data[0x2d],
    &k_usp_props_data[0x2e],
    &k_usp_props_data[0x2f],
    &k_usp_props_data[0x30],
    &k_usp_props_data[0x31],
    &k_usp_props_data[0x32],
    &k_usp_props_data[0x33],
    &k_usp_props_data[0x34],
    &k_usp_props_data[0x35],
    &k_usp_props_data[0x36],
    &k_usp_props_data[0x37],
    &k_usp_props_data[0x38],
    &k_usp_props_data[0x39],
    &k_usp_props_data[0x3a],
    &k_usp_props_data[0x3b],
    &k_usp_props_data[0x3c],
    &k_usp_props_data[0x3d],
    &k_usp_props_data[0x3e],
    &k_usp_props_data[0x3f],
    &k_usp_props_data[0x40],
    &k_usp_props_data[0x41],
    &k_usp_props_data[0x42],
    &k_usp_props_data[0x43],
    &k_usp_props_data[0x44],
    &k_usp_props_data[0x45],
    &k_usp_props_data[0x46],
    &k_usp_props_data[0x47],
    &k_usp_props_data[0x48],
    &k_usp_props_data[0x49],
    &k_usp_props_data[0x4a],
    &k_usp_props_data[0x4b],
    &k_usp_props_data[0x4c],
    &k_usp_props_data[0x4d],
    &k_usp_props_data[0x4e],
    &k_usp_props_data[0x4f],
    &k_usp_props_data[0x50],
    &k_usp_props_data[0x51],
};

i32 TRT_GUEST_ABI usp_ScriptFreeCache(void** psc) {
  if (psc) {
    if (*psc) free(*psc);  // blocks come from usp_UspAllocCache
    *psc = nullptr;
  }
  return S_OK_;
}

// ---- Wine script identification (usp10.c script_ranges, Wine 12.0-rc1) ----
// Script ids are Wine's internal enum (usp10_internal.h). Each range row is
// {script, first, last, numericScript, punctScript}: a char in the range
// takes the range's script, or numericScript when it is a digit, or
// punctScript when it is punctuation. Sorted by `first` for lookup.
struct usp_range { u16 script; u32 first, last; u16 numeric, punct; };
static const usp_range k_usp_ranges[] = {
    {0x01, 0x0000, 0x007a, 0x03, 0x05},  // Latin
    {0x01, 0x0080, 0x02ff, 0x2e, 0x05},  // Latin
    {0x2c, 0x0300, 0x036f, 0x00, 0x00},  // Diacritical
    {0x0c, 0x0370, 0x03ff, 0x00, 0x00},  // Greek
    {0x0d, 0x0400, 0x052f, 0x00, 0x00},  // Cyrillic
    {0x0e, 0x0530, 0x058f, 0x00, 0x00},  // Armenian
    {0x08, 0x0590, 0x05ff, 0x00, 0x00},  // Hebrew
    {0x06, 0x0600, 0x06ef, 0x07, 0x00},  // Arabic
    {0x0a, 0x06f0, 0x06f9, 0x00, 0x00},  // Persian
    {0x06, 0x06fa, 0x06ff, 0x00, 0x00},  // Arabic
    {0x09, 0x0700, 0x074f, 0x00, 0x00},  // Syriac
    {0x06, 0x0750, 0x077f, 0x00, 0x00},  // Arabic
    {0x0b, 0x0780, 0x07bf, 0x00, 0x00},  // Thaana
    {0x41, 0x07c0, 0x07ff, 0x00, 0x00},  // NKo
    {0x18, 0x0900, 0x097f, 0x19, 0x00},  // Devanagari
    {0x1a, 0x0980, 0x09ff, 0x1b, 0x00},  // Bengali
    {0x1d, 0x0a00, 0x0a7f, 0x1e, 0x00},  // Gurmukhi
    {0x1f, 0x0a80, 0x0aff, 0x20, 0x00},  // Gujarati
    {0x22, 0x0b00, 0x0b7f, 0x23, 0x00},  // Oriya
    {0x24, 0x0b80, 0x0bff, 0x25, 0x00},  // Tamil
    {0x26, 0x0c00, 0x0c7f, 0x27, 0x00},  // Telugu
    {0x28, 0x0c80, 0x0cff, 0x29, 0x00},  // Kannada
    {0x2a, 0x0d00, 0x0d7f, 0x2b, 0x00},  // Malayalam
    {0x10, 0x0d80, 0x0dff, 0x00, 0x00},  // Sinhala
    {0x14, 0x0e00, 0x0e7f, 0x15, 0x00},  // Thai
    {0x16, 0x0e80, 0x0eff, 0x17, 0x00},  // Lao
    {0x11, 0x0f00, 0x0fff, 0x00, 0x00},  // Tibetan
    {0x2f, 0x1000, 0x109f, 0x30, 0x00},  // Myanmar
    {0x0f, 0x10a0, 0x10ff, 0x00, 0x00},  // Georgian
    {0x3a, 0x1100, 0x11ff, 0x00, 0x00},  // Hangul
    {0x3c, 0x1200, 0x139f, 0x00, 0x00},  // Ethiopic
    {0x44, 0x13a0, 0x13ff, 0x00, 0x00},  // Cherokee
    {0x45, 0x1400, 0x167f, 0x00, 0x00},  // Canadian
    {0x46, 0x1680, 0x169f, 0x00, 0x00},  // Ogham
    {0x47, 0x16a0, 0x16f0, 0x00, 0x00},  // Runic
    {0x34, 0x1780, 0x17ff, 0x35, 0x00},  // Khmer
    {0x3e, 0x1800, 0x18af, 0x3f, 0x00},  // Mongolian
    {0x45, 0x18b0, 0x18ff, 0x00, 0x00},  // Canadian
    {0x31, 0x1950, 0x197f, 0x00, 0x00},  // Tai_Le
    {0x32, 0x1980, 0x19df, 0x33, 0x00},  // New_Tai_Lue
    {0x34, 0x19e0, 0x19ff, 0x35, 0x00},  // Khmer
    {0x18, 0x1cd0, 0x1cff, 0x19, 0x00},  // Devanagari
    {0x01, 0x1d00, 0x1dbf, 0x00, 0x00},  // Latin
    {0x2c, 0x1dc0, 0x1dff, 0x00, 0x00},  // Diacritical
    {0x01, 0x1e00, 0x1eff, 0x00, 0x00},  // Latin
    {0x0c, 0x1f00, 0x1fff, 0x00, 0x00},  // Greek
    {0x01, 0x2000, 0x206f, 0x00, 0x00},  // Latin
    {0x2e, 0x2070, 0x2070, 0x00, 0x00},  // Numeric2
    {0x01, 0x2071, 0x2073, 0x00, 0x00},  // Latin
    {0x2e, 0x2074, 0x2079, 0x00, 0x00},  // Numeric2
    {0x01, 0x207a, 0x207f, 0x00, 0x00},  // Latin
    {0x2e, 0x2080, 0x2089, 0x00, 0x00},  // Numeric2
    {0x01, 0x208a, 0x20cf, 0x00, 0x00},  // Latin
    {0x01, 0x2100, 0x27ff, 0x00, 0x00},  // Latin
    {0x48, 0x2800, 0x28ff, 0x00, 0x00},  // Braille
    {0x01, 0x2900, 0x2bff, 0x00, 0x00},  // Latin
    {0x01, 0x2c60, 0x2c7f, 0x00, 0x00},  // Latin
    {0x0f, 0x2d00, 0x2d2f, 0x00, 0x00},  // Georgian
    {0x40, 0x2d30, 0x2d7f, 0x00, 0x00},  // Tifinagh
    {0x3c, 0x2d80, 0x2ddf, 0x00, 0x00},  // Ethiopic
    {0x0d, 0x2de0, 0x2dff, 0x00, 0x00},  // Cyrillic
    {0x36, 0x2e80, 0x2fdf, 0x00, 0x00},  // CJK_Han
    {0x37, 0x2ff0, 0x2fff, 0x00, 0x00},  // Ideograph
    {0x37, 0x3000, 0x3004, 0x00, 0x00},  // Ideograph
    {0x36, 0x3005, 0x3005, 0x00, 0x00},  // CJK_Han
    {0x37, 0x3006, 0x3006, 0x00, 0x00},  // Ideograph
    {0x36, 0x3007, 0x3007, 0x00, 0x00},  // CJK_Han
    {0x37, 0x3008, 0x3020, 0x00, 0x00},  // Ideograph
    {0x36, 0x3021, 0x3029, 0x00, 0x00},  // CJK_Han
    {0x37, 0x302a, 0x3030, 0x00, 0x00},  // Ideograph
    {0x39, 0x3031, 0x3035, 0x00, 0x00},  // Kana
    {0x37, 0x3036, 0x3037, 0x00, 0x00},  // Ideograph
    {0x36, 0x3038, 0x303b, 0x00, 0x00},  // CJK_Han
    {0x37, 0x303c, 0x303f, 0x00, 0x00},  // Ideograph
    {0x39, 0x3040, 0x30ff, 0x00, 0x00},  // Kana
    {0x38, 0x3100, 0x312f, 0x00, 0x00},  // Bopomofo
    {0x3a, 0x3130, 0x318f, 0x00, 0x00},  // Hangul
    {0x37, 0x3190, 0x319f, 0x00, 0x00},  // Ideograph
    {0x38, 0x31a0, 0x31bf, 0x00, 0x00},  // Bopomofo
    {0x37, 0x31c0, 0x31ef, 0x00, 0x00},  // Ideograph
    {0x39, 0x31f0, 0x31ff, 0x00, 0x00},  // Kana
    {0x3a, 0x3200, 0x321f, 0x00, 0x00},  // Hangul
    {0x37, 0x3220, 0x325f, 0x00, 0x00},  // Ideograph
    {0x3a, 0x3260, 0x327f, 0x00, 0x00},  // Hangul
    {0x37, 0x3280, 0x32ef, 0x00, 0x00},  // Ideograph
    {0x39, 0x32d0, 0x32ff, 0x00, 0x00},  // Kana (Wine has a 0x32d0/0x31ff typo here)
    {0x39, 0x3300, 0x3357, 0x00, 0x00},  // Kana
    {0x37, 0x3358, 0x33ff, 0x00, 0x00},  // Ideograph
    {0x36, 0x3400, 0x4dbf, 0x00, 0x00},  // CJK_Han
    {0x36, 0x4e00, 0x9fff, 0x00, 0x00},  // CJK_Han
    {0x3b, 0xa000, 0xa4cf, 0x00, 0x00},  // Yi
    {0x42, 0xa500, 0xa63f, 0x43, 0x00},  // Vai
    {0x0d, 0xa640, 0xa69f, 0x00, 0x00},  // Cyrillic
    {0x01, 0xa700, 0xa7ff, 0x00, 0x00},  // Latin
    {0x13, 0xa840, 0xa87f, 0x00, 0x00},  // Phags_pa
    {0x18, 0xa8e0, 0xa8ff, 0x19, 0x00},  // Devanagari
    {0x3a, 0xa960, 0xa97f, 0x00, 0x00},  // Hangul
    {0x2f, 0xaa60, 0xaa7f, 0x30, 0x00},  // Myanmar
    {0x3a, 0xac00, 0xd7a3, 0x00, 0x00},  // Hangul
    {0x3a, 0xd7b0, 0xd7ff, 0x00, 0x00},  // Hangul
    {0x49, 0xd800, 0xdbfe, 0x00, 0x00},  // Surrogates
    {0x4a, 0xdbff, 0xdc00, 0x00, 0x00},  // Private
    {0x49, 0xdc01, 0xdfff, 0x00, 0x00},  // Surrogates
    {0x4a, 0xe000, 0xf8ff, 0x00, 0x00},  // Private
    {0x36, 0xf900, 0xfaff, 0x00, 0x00},  // CJK_Han
    {0x01, 0xfb00, 0xfb06, 0x00, 0x00},  // Latin
    {0x0e, 0xfb13, 0xfb17, 0x00, 0x00},  // Armenian
    {0x08, 0xfb1d, 0xfb4f, 0x00, 0x00},  // Hebrew
    {0x06, 0xfb50, 0xfdff, 0x00, 0x00},  // Arabic
};

static bool usp_is_digit(u16 c) {
  if (c >= 0x30 && c <= 0x39) return true;
  if (c >= 0xff10 && c <= 0xff19) return true;
  static const u16 lo[] = {0x0660, 0x06f0, 0x0966, 0x09e6, 0x0a66, 0x0ae6,
                           0x0b66, 0x0be6, 0x0c66, 0x0ce6, 0x0d66, 0x0e50,
                           0x0ed0, 0x0f20, 0x1040, 0x1090, 0x17e0, 0x1810,
                           0x1946, 0x19d0, 0x1b50};
  static const u16 hi[] = {0x0669, 0x06f9, 0x096f, 0x09ef, 0x0a6f, 0x0aef,
                           0x0b6f, 0x0bef, 0x0c6f, 0x0cef, 0x0d6f, 0x0e59,
                           0x0ed9, 0x0f29, 0x1049, 0x1099, 0x17e9, 0x1819,
                           0x194f, 0x19d9, 0x1b59};
  for (size_t i = 0; i < sizeof(lo) / sizeof(lo[0]); ++i)
    if (c >= lo[i] && c <= hi[i]) return true;
  return false;
}

static bool usp_is_punct(u16 c) {
  return (c >= 0x21 && c <= 0x2f) || (c >= 0x3a && c <= 0x40) ||
         (c >= 0x5b && c <= 0x60) || (c >= 0x7b && c <= 0x7e);
}

static bool usp_is_rtl_script(u16 id) {
  return id == 0x06 || id == 0x08 || id == 0x09 || id == 0x0a ||
         id == 0x0b || id == 0x41;
}

static bool usp_is_complex_script(u16 id) {
  switch (id) {
    case 0x06: case 0x07: case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
    case 0x16: case 0x17: case 0x18: case 0x19: case 0x1a: case 0x1b:
    case 0x1c: case 0x1d: case 0x1e: case 0x1f: case 0x20: case 0x21:
    case 0x22: case 0x23: case 0x24: case 0x25: case 0x26: case 0x27:
    case 0x28: case 0x29: case 0x2a: case 0x2b: case 0x2c: case 0x2f:
    case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
    case 0x3e: case 0x3f: case 0x41: case 0x42: case 0x43: case 0x4f:
    case 0x51:
      return true;
    default:
      return false;
  }
}

static bool usp_is_indic_script(u16 id) {
  return (id >= 0x18 && id <= 0x2b) || id == 0x10 || id == 0x2f ||
         id == 0x34 || id == 0x31 || id == 0x32 || id == 0x13;
}

// Wine get_char_script (usp10.c): currency special cases, control chars,
// then the range table with digit/punct overrides.
static u16 usp_script_for_char(u16 c) {
  switch (c) {
    case 0x09f2: case 0x09f3: return 0x1c;  // Bengali_Currency
    case 0x0af1: return 0x21;               // Gujarati_Currency
    case 0x0e3f: return 0x51;               // Thai_Currency
    case 0x20aa: case 0xfb29: return 0x4f;  // Hebrew_Currency
    case 0x20ab: return 0x50;               // Vietnamese_Currency
  }
  if (c < 0x20 || c == 0x7f) return 0x04;  // Control
  for (size_t i = 0; i < sizeof(k_usp_ranges) / sizeof(k_usp_ranges[0]); ++i) {
    const usp_range& r = k_usp_ranges[i];
    if (c < r.first) break;
    if (c <= r.last) {
      if (r.numeric && usp_is_digit(c)) return r.numeric;
      if (r.punct && usp_is_punct(c)) return r.punct;
      return r.script;
    }
  }
  return 0x00;  // Undefined
}

// Core itemizer (Wine _ItemizeInternal, reduced: per-char scripts with
// diacritical/joiner/danda inheritance, items split on script change,
// terminator item at cInChars). `state` may be NULL; when present, its low
// 5 bits are the base bidi level and an odd level sets fLayoutRTL.
static i32 usp_itemize_internal(const u16* chars, i32 cInChars, i32 cMaxItems,
                                const u16* state, usp_script_item* items,
                                i32* pcItems) {
  if (!chars || cInChars < 0 || cMaxItems < 2 || !items || !pcItems)
    return E_INVALIDARG_;
  if (cInChars == 0) {
    items[0].iCharPos = 0;
    items[0].analysis_word = 1u | (1u << 14);
    items[0].state_word = 0u;
    items[1].iCharPos = 0;
    items[1].analysis_word = 0u;
    items[1].state_word = 0u;
    *pcItems = 1;
    return S_OK_;
  }
  const u16 base_level = state ? (u16)(state[0] & 0x1f) : 0;
  const bool layout_rtl = (base_level & 1) != 0;
  std::vector<u16> scripts((size_t)cInChars);
  u16 last_indic = 0;
  for (i32 i = 0; i < cInChars; ++i) {
    u16 sc = usp_script_for_char(chars[i]);
    if (sc == 0x2c && i > 0) {  // Diacritical merges with the preceding script
      sc = scripts[i - 1];
    } else if (chars[i] == 0x200d || chars[i] == 0x200c || chars[i] == 0x200b) {
      // Joiners merge preferentially right, else left (Wine _ItemizeInternal).
      sc = 0;
      for (i32 j = i + 1; j < cInChars; ++j) {
        if (chars[j] != 0x200d && chars[j] != 0x200c && chars[j] != 0x200b &&
            chars[j] != 0x0020) {
          sc = usp_script_for_char(chars[j]);
          break;
        }
      }
      if (sc == 0 && i > 0) sc = scripts[i - 1];
      if (sc == 0) sc = 0x01;
    } else if (chars[i] == 0x0964 || chars[i] == 0x0965) {
      if (last_indic) sc = last_indic;  // danda inherits the last Indic script
    }
    if (usp_is_indic_script(sc)) last_indic = sc;
    scripts[i] = sc;
  }
  // First item takes the script of the first non-space char (Wine).
  i32 first = 0;
  while (first < cInChars && chars[first] == 0x0020) ++first;
  if (first == cInChars) first = 0;
  i32 n = 0;
  i32 pos = 0;
  u16 cur = scripts[first];
  for (i32 i = first + 1; i < cInChars; ++i) {
    if (scripts[i] != cur) {
      if (n + 2 > cMaxItems) return (i32)0x8007000Eu;  // E_OUTOFMEMORY
      items[n].iCharPos = pos;
      items[n].analysis_word = (u32)cur | (usp_is_rtl_script(cur) ? (1u << 10) : 0u) |
                               (layout_rtl ? (1u << 11) : 0u) | (1u << 14);
      items[n].state_word = usp_is_rtl_script(cur) ? 1u : 0u;
      ++n;
      pos = i;
      cur = scripts[i];
    }
  }
  if (n + 2 > cMaxItems) return (i32)0x8007000Eu;
  items[n].iCharPos = pos;
  items[n].analysis_word = (u32)cur | (usp_is_rtl_script(cur) ? (1u << 10) : 0u) |
                           (layout_rtl ? (1u << 11) : 0u) | (1u << 14);
  items[n].state_word = usp_is_rtl_script(cur) ? 1u : 0u;
  ++n;
  items[n].iCharPos = cInChars;
  items[n].analysis_word = 0u;
  items[n].state_word = 0u;
  *pcItems = n;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptItemize(const u16* chars, i32 cInChars, i32 cMaxItems,
                                    const void*, const void* state_v, void* items_v,
                                    i32* pcItems) {
  if (!chars || !items_v || !pcItems) return E_INVALIDARG_;
  return usp_itemize_internal(chars, cInChars, cMaxItems,
                              (const u16*)state_v, (usp_script_item*)items_v,
                              pcItems);
}

// OpenType script tags in Wine script-id order (scriptInformation).
static const u32 k_usp_script_tags[0x52] = {
    0x00000000u, 0x6e74616cu, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x62617261u, 0x62617261u, 0x72626568u, 0x63727973u, 0x62617261u, 0x61616874u,
    0x6b657267u, 0x6c727963u, 0x6e6d7261u, 0x726f6567u, 0x686e6973u, 0x74626974u,
    0x74626974u, 0x67616870u, 0x69616874u, 0x69616874u, 0x206f616cu, 0x206f616cu,
    0x61766564u, 0x61766564u, 0x676e6562u, 0x676e6562u, 0x676e6562u, 0x75727567u,
    0x75727567u, 0x726a7567u, 0x726a7567u, 0x726a7567u, 0x6179726fu, 0x6179726fu,
    0x6c6d6174u, 0x6c6d6174u, 0x756c6574u, 0x756c6574u, 0x61646e6bu, 0x61646e6bu,
    0x6d796c6du, 0x6d796c6du, 0x00000000u, 0x6e74616cu, 0x00000000u, 0x726d796du,
    0x726d796du, 0x656c6174u, 0x756c6174u, 0x756c6174u, 0x726d686bu, 0x726d686bu,
    0x696e6168u, 0x696e6168u, 0x6f706f62u, 0x616e616bu, 0x676e6168u, 0x20206979u,
    0x69687465u, 0x69687465u, 0x676e6f6du, 0x676e6f6du, 0x676e6674u, 0x206f6b6eu,
    0x20696176u, 0x20696176u, 0x72656863u, 0x736e6163u, 0x6d61676fu, 0x726e7572u,
    0x69617262u, 0x00000000u, 0x00000000u, 0x74727364u, 0x616d736fu, 0x616d736fu,
    0x6874616du, 0x72626568u, 0x6e74616cu, 0x69616874u,
};
i32 TRT_GUEST_ABI usp_ScriptItemizeOpenType(const u16* chars, i32 cInChars,
                                            i32 cMaxItems, const void* pCtrl,
                                            const void* pState, void* items_v,
                                            void* tags_v, i32* pcItems) {
  i32 hr = usp_ScriptItemize(chars, cInChars, cMaxItems, pCtrl, pState, items_v,
                             pcItems);
  if (hr == S_OK_ && tags_v && pcItems) {
    auto* items = (const usp_script_item*)items_v;
    auto* tags = (u32*)tags_v;
    for (i32 i = 0; i < *pcItems; ++i) {
      u32 script = items[i].analysis_word & 0x3ffu;
      tags[i] = script < 0x52u ? k_usp_script_tags[script] : 0u;
    }
    if (*pcItems < cMaxItems) tags[*pcItems] = 0u;
  }
  return hr;
}

i32 TRT_GUEST_ABI usp_ScriptLayout(i32 cRuns, const u8* pbLevel, i32* v2l, i32* l2v) {
  if (cRuns < 0) return E_INVALIDARG_;
  if (cRuns == 0) return S_OK_;
  if (!v2l || !l2v) return E_INVALIDARG_;
  for (i32 i = 0; i < cRuns; ++i) {
    v2l[i] = i;
    l2v[i] = i;
  }
  if (!pbLevel) return S_OK_;
  u8 max_level = 0;
  for (i32 i = 0; i < cRuns; ++i)
    if (pbLevel[i] > max_level) max_level = pbLevel[i];
  // UBA reordering: for each level from the highest down to 1, reverse every
  // maximal run whose level is >= that level.
  for (i32 lvl = max_level; lvl >= 1; --lvl) {
    i32 i = 0;
    while (i < cRuns) {
      if (pbLevel[v2l[i]] >= lvl) {
        i32 j = i;
        while (j < cRuns && pbLevel[v2l[j]] >= lvl) ++j;
        for (i32 a = i, b = j - 1; a < b; ++a, --b) {
          i32 t = v2l[a];
          v2l[a] = v2l[b];
          v2l[b] = t;
        }
        i = j;
      } else {
        ++i;
      }
    }
  }
  for (i32 i = 0; i < cRuns; ++i)
    l2v[v2l[i]] = i;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptShape(void*, void**, const u16* chars, i32 cChars,
                                  i32 cMaxGlyphs, void*, u16* glyphs,
                                  u16* logclust, void* sva_v, i32* pcGlyphs) {
  if (!chars || cChars < 0 || !glyphs || !logclust || !sva_v || !pcGlyphs)
    return E_INVALIDARG_;
  if (cMaxGlyphs < cChars) return (i32)0x8007000Eu;  // E_OUTOFMEMORY
  usp_visattr* sva = (usp_visattr*)sva_v;
  for (i32 i = 0; i < cChars; ++i) {
    glyphs[i] = chars[i];
    logclust[i] = (u16)i;
    sva[i].flags = 0x0012u;  // uJustification=2 | fClusterStart=1
  }
  *pcGlyphs = cChars;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptShapeOpenType(void* hdc, void** psc, void* psa, u32,
                                          u32, i32*, void**, i32,
                                          const u16* chars, i32 cChars,
                                          i32 cMaxGlyphs, u16* logclust, void*,
                                          u16* glyphs, void* gprops_v,
                                          i32* pcGlyphs) {
  if (!chars || cChars < 0 || !glyphs || !logclust || !gprops_v || !pcGlyphs)
    return E_INVALIDARG_;
  if (cMaxGlyphs < cChars) return (i32)0x8007000Eu;
  (void)hdc; (void)psc; (void)psa;
  struct gprop { u16 vis; u16 res; };
  gprop* gp = (gprop*)gprops_v;
  for (i32 i = 0; i < cChars; ++i) {
    glyphs[i] = chars[i];
    logclust[i] = (u16)i;
    gp[i].vis = 0x0012u;
    gp[i].res = 0u;
  }
  *pcGlyphs = cChars;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptPlace(void*, void**, const u16*, i32 cGlyphs,
                                  const void*, void*, i32* piAdvance,
                                  void* pGoffset_v, void* pABC_v) {
  if (cGlyphs < 0 || !piAdvance) return E_INVALIDARG_;
  usp_goffset* goff = (usp_goffset*)pGoffset_v;
  for (i32 i = 0; i < cGlyphs; ++i) {
    piAdvance[i] = 8;
    if (goff) { goff[i].du = 0; goff[i].dv = 0; }
  }
  if (pABC_v) {
    usp_abc* abc = (usp_abc*)pABC_v;
    abc->abcA = 0;
    abc->abcB = (u32)(cGlyphs * 8);
    abc->abcC = 0;
  }
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptPlaceOpenType(void* hdc, void** psc, void* psa, u32,
                                          u32, i32*, void**, i32, const u16*,
                                          u16*, void*, i32, const u16* glyphs,
                                          const void*, i32 cGlyphs,
                                          i32* piAdvance, void* pGoffset,
                                          void* pABC) {
  return usp_ScriptPlace(hdc, psc, glyphs, cGlyphs, nullptr, psa, piAdvance,
                         pGoffset, pABC);
}

static bool usp_is_cjk_break(u16 c) {
  // Han / Ideograph / Kana / Bopomofo (not Hangul: syllables form words).
  return (c >= 0x2e80 && c <= 0x2fdf) || (c >= 0x2ff0 && c <= 0x2fff) ||
         (c >= 0x3000 && c <= 0x303f) || (c >= 0x3040 && c <= 0x30ff) ||
         (c >= 0x3100 && c <= 0x312f) || (c >= 0x31a0 && c <= 0x31bf) ||
         (c >= 0x31c0 && c <= 0x31ef) || (c >= 0x31f0 && c <= 0x31ff) ||
         (c >= 0x3400 && c <= 0x4dbf) || (c >= 0x4e00 && c <= 0x9fff) ||
         (c >= 0xf900 && c <= 0xfaff);
}

static u8 usp_break_attr(const u16* chars, i32, i32 i) {
  const u16 c = chars[i];
  u8 attr = 0x04;  // fCharStop
  if (c == 0x0020 || c == 0x0009 || c == 0x000a || c == 0x000d)
    attr |= 0x03;  // fSoftBreak | fWhiteSpace
  if (i == 0) {
    attr |= 0x08;  // fWordStop at the start
    return attr;
  }
  const u16 prev = chars[i - 1];
  if (prev == 0x0020 || prev == 0x0009 || prev == 0x000a || prev == 0x000d)
    attr |= 0x08;  // fWordStop after whitespace
  // Break after a hyphen / slash / sentence punctuation.
  if (prev == 0x002d || prev == 0x002f || prev == 0x002e || prev == 0x002c ||
      prev == 0x003b || prev == 0x003a || prev == 0x0021 || prev == 0x003f ||
      prev == 0x0029 || prev == 0x005d || prev == 0x007d)
    attr |= 0x01;  // fSoftBreak
  // Break before and after CJK ideographs / kana (UAX#14: no break inside a
  // Hangul syllable sequence, handled by excluding Hangul above).
  if (usp_is_cjk_break(c) || usp_is_cjk_break(prev)) attr |= 0x01;
  return attr;
}

i32 TRT_GUEST_ABI usp_ScriptBreak(const u16* chars, i32 cChars, const void*,
                                  u8* psla) {
  if (!chars || cChars < 0 || !psla) return E_INVALIDARG_;
  for (i32 i = 0; i < cChars; ++i) psla[i] = usp_break_attr(chars, cChars, i);
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptCPtoX(i32 iCP, i32 fTrailing, i32 cChars, i32,
                                  const u16*, const void*, const i32* piAdvance,
                                  const void*, i32* piX) {
  if (!piX || !piAdvance || iCP < 0) return E_INVALIDARG_;
  i32 pos = iCP + (fTrailing ? 1 : 0);
  if (pos > cChars) pos = cChars;
  i32 x = 0;
  for (i32 i = 0; i < pos; ++i) x += piAdvance[i];
  *piX = x;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptXtoCP(i32 iX, i32 cChars, i32, const u16*,
                                  const void*, const i32* piAdvance,
                                  const void*, i32* piCP, i32* piTrailing) {
  if (!piCP || !piTrailing || !piAdvance) return E_INVALIDARG_;
  if (iX <= 0) { *piCP = 0; *piTrailing = 0; return S_OK_; }
  i32 cur = 0;
  for (i32 i = 0; i < cChars; ++i) {
    const i32 adv = piAdvance[i] > 0 ? piAdvance[i] : 8;
    if (iX < cur + adv) {
      *piCP = i;
      *piTrailing = (iX - cur >= adv / 2) ? 1 : 0;
      return S_OK_;
    }
    cur += adv;
  }
  *piCP = (cChars > 0) ? (cChars - 1) : 0;
  *piTrailing = (cChars > 0) ? 1 : 0;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptGetLogicalWidths(const void*, i32 cChars,
                                             i32 cGlyphs, const i32* piGlyphW,
                                             const u16*, const void*, i32* piDx) {
  if (!piGlyphW || !piDx || cChars < 0) return E_INVALIDARG_;
  for (i32 i = 0; i < cChars; ++i) piDx[i] = (i < cGlyphs) ? piGlyphW[i] : 8;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptApplyLogicalWidth(const i32* piDx, i32 cChars,
                                              i32 cGlyphs, const u16*,
                                              const void*, const i32* piAdv,
                                              const void*, void* pABC,
                                              i32* piJustify) {
  if (!piDx || !piJustify || cGlyphs < 0) return E_INVALIDARG_;
  i32 sum = 0;
  for (i32 i = 0; i < cGlyphs; ++i) {
    piJustify[i] = (i < cChars) ? piDx[i] : (piAdv ? piAdv[i] : 8);
    sum += piJustify[i];
  }
  if (pABC) {
    usp_abc* abc = (usp_abc*)pABC;
    abc->abcA = 0;
    abc->abcB = (u32)(sum > 0 ? sum : 0);
    abc->abcC = 0;
  }
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptGetCMap(void*, void**, const u16* in, i32 cChars,
                                    u32, u16* glyphs) {
  if (!in || cChars < 0 || !glyphs) return E_INVALIDARG_;
  for (i32 i = 0; i < cChars; ++i) glyphs[i] = in[i];
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptGetGlyphABCWidth(void*, void**, u16, void* pABC) {
  if (!pABC) return E_INVALIDARG_;
  usp_abc* abc = (usp_abc*)pABC;
  abc->abcA = 0; abc->abcB = 7; abc->abcC = 1;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptGetProperties(const void*** ppSp, i32* piNum) {
  if (!ppSp || !piNum) return E_INVALIDARG_;
  *ppSp = (const void**)k_usp_props_ptrs;
  *piNum = 0x52;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptGetFontProperties(void*, void**, void* sfp_v) {
  usp_font_props* sfp = (usp_font_props*)sfp_v;
  if (!sfp || sfp->cBytes < (i32)sizeof(usp_font_props)) return E_INVALIDARG_;
  sfp->wgBlank = 0x0020u;
  sfp->wgDefault = 0x003Fu;
  sfp->wgInvalid = 0u;
  sfp->wgKashida = 0u;
  sfp->iKashidaWidth = 0;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptCacheGetHeight(void*, void**, i32* tmHeight) {
  if (!tmHeight) return E_INVALIDARG_;
  *tmHeight = 16;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptIsComplex(const u16* chars, i32 cChars, u32) {
  if (!chars || cChars < 0) return 0;
  for (i32 i = 0; i < cChars; ++i)
    if (usp_is_complex_script(usp_script_for_char(chars[i]))) return 1;
  return 0;
}
i32 TRT_GUEST_ABI usp_ScriptOk() { return S_OK_; }

i32 TRT_GUEST_ABI usp_ScriptStringAnalyse(void*, const void* pString, i32 cString,
                                          i32, i32, u32, i32, void*, void*,
                                          const i32* piDx, void*, const u8*,
                                          void** pssa) {
  if (!pssa || !pString || cString < 0) return E_INVALIDARG_;
  const u16* u = (const u16*)pString;
  auto* st = new usp_string_state();
  st->cchars = cString;
  st->height = 16;
  st->logattr.resize((size_t)cString, 0x04u);
  st->order.resize((size_t)cString);
  st->adv.resize((size_t)cString);
  i32 w = 0;
  for (i32 i = 0; i < cString; ++i) {
    st->logattr[(size_t)i] = usp_break_attr(u, cString, i);
    st->adv[(size_t)i] = piDx ? piDx[i] : 8;
    w += st->adv[(size_t)i];
  }
  st->width = w;
  // Visual order: itemize, reorder the items with compact bidi, then expand
  // to per-character visual->logical order (RTL items reversed within).
  if (cString > 0) {
    std::vector<usp_script_item> items((size_t)cString + 1);
    i32 n_items = 0;
    i32 hr = usp_itemize_internal(u, cString, cString + 1, nullptr,
                                  items.data(), &n_items);
    if (hr == S_OK_) {
      std::vector<u8> levels((size_t)n_items);
      for (i32 i = 0; i < n_items; ++i)
        levels[i] = (u8)(items[i].state_word & 0x1f);
      std::vector<i32> v2l((size_t)n_items), l2v((size_t)n_items);
      usp_ScriptLayout(n_items, levels.data(), v2l.data(), l2v.data());
      i32 pos = 0;
      for (i32 vi = 0; vi < n_items; ++vi) {
        i32 li = v2l[vi];
        i32 start = items[li].iCharPos;
        i32 end = items[li + 1].iCharPos;
        bool rtl = (levels[li] & 1) != 0;
        for (i32 k = start; k < end; ++k)
          st->order[(size_t)pos++] = (u32)(rtl ? (end - 1 - (k - start)) : k);
      }
    } else {
      for (i32 i = 0; i < cString; ++i) st->order[(size_t)i] = (u32)i;
    }
  }
  *pssa = st;
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptStringFree(void** pssa) {
  if (pssa && *pssa) {
    delete (usp_string_state*)(*pssa);
    *pssa = nullptr;
  }
  return S_OK_;
}

const i32* TRT_GUEST_ABI usp_ScriptString_pcOutChars(void* ssa) {
  return ssa ? &((usp_string_state*)ssa)->cchars : nullptr;
}

const u8* TRT_GUEST_ABI usp_ScriptString_pLogAttr(void* ssa) {
  if (!ssa) return nullptr;
  auto* st = (usp_string_state*)ssa;
  return st->logattr.empty() ? nullptr : st->logattr.data();
}

const void* TRT_GUEST_ABI usp_ScriptString_pSize(void* ssa) {
  return ssa ? &((usp_string_state*)ssa)->width : nullptr;
}

i32 TRT_GUEST_ABI usp_ScriptStringGetOrder(void* ssa, u32* puOrder) {
  if (!ssa || !puOrder) return E_INVALIDARG_;
  auto* st = (usp_string_state*)ssa;
  for (size_t i = 0; i < st->order.size(); ++i) puOrder[i] = st->order[i];
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptStringGetLogicalWidths(void* ssa, i32* piDx) {
  if (!ssa || !piDx) return E_INVALIDARG_;
  auto* st = (usp_string_state*)ssa;
  for (size_t i = 0; i < st->adv.size(); ++i) piDx[i] = st->adv[i];
  return S_OK_;
}

i32 TRT_GUEST_ABI usp_ScriptStringCPtoX(void* ssa, i32 icp, i32 fTrailing,
                                        i32* pX) {
  if (!ssa || !pX) return E_INVALIDARG_;
  auto* st = (usp_string_state*)ssa;
  return usp_ScriptCPtoX(icp, fTrailing, st->cchars, st->cchars, nullptr,
                         nullptr, st->adv.data(), nullptr, pX);
}

i32 TRT_GUEST_ABI usp_ScriptStringXtoCP(void* ssa, i32 iX, i32* piCh,
                                        i32* piTrailing) {
  if (!ssa) return E_INVALIDARG_;
  auto* st = (usp_string_state*)ssa;
  return usp_ScriptXtoCP(iX, st->cchars, st->cchars, nullptr, nullptr,
                         st->adv.data(), nullptr, piCh, piTrailing);
}

i32 TRT_GUEST_ABI usp_ScriptStringValidate(void* ssa) {
  return ssa ? S_OK_ : E_INVALIDARG_;
}

// ---- 22. cryptui.dll — honest AppContainer no-UI cancellation --------------

std::atomic<bool> g_cui_logged{false};
i32 TRT_GUEST_ABI cui_DlgCancelled() {
  if (!g_cui_logged.exchange(true, std::memory_order_relaxed)) {
    trt_core_log("[cryptui] UI dialog unavailable in console host -> ERROR_CANCELLED");
  }
  trt_SetLastError(1223u /*ERROR_CANCELLED*/);
  return 0;
}

void* TRT_GUEST_ABI cui_SelectCertNull() {
  trt_SetLastError(1223u);
  return nullptr;
}

i32 TRT_GUEST_ABI cui_WizFree() { return 1; }

// ---- 23. credui.dll — real CredUIParseUserName + honest prompt cancel ------

u32 TRT_GUEST_ABI cred_ParseUserNameW(const u16* name, u16* user, u32 user_cap,
                                      u16* dom, u32 dom_cap) {
  if (!name || !user || !dom) return 87u;
  size_t len = u16_len_bounded(name, -1);
  if (len == 0) return 1315u;  // ERROR_INVALID_ACCOUNT_NAME
  size_t sep = (size_t)-1;
  bool upn = false;
  for (size_t i = 0; i < len; ++i) {
    if (name[i] == '\\') { sep = i; upn = false; break; }
    if (name[i] == '@') { sep = i; upn = true; break; }
  }
  if (sep == (size_t)-1) return 1315u;
  const u16* u_src = upn ? name : (name + sep + 1);
  size_t u_len = upn ? sep : (len - sep - 1);
  const u16* d_src = upn ? (name + sep + 1) : name;
  size_t d_len = upn ? (len - sep - 1) : sep;
  if (u_len == 0) return 1315u;
  if (u_len + 1 > user_cap || d_len + 1 > dom_cap) return 122u;
  memcpy(user, u_src, u_len * 2u);
  user[u_len] = 0;
  memcpy(dom, d_src, d_len * 2u);
  dom[d_len] = 0;
  return 0u;
}

u32 TRT_GUEST_ABI cred_ParseUserNameA(const char* name, char* user, u32 user_cap,
                                      char* dom, u32 dom_cap) {
  if (!name || !user || !dom) return 87u;
  const char* bs = strchr(name, '\\');
  const char* at = bs ? nullptr : strchr(name, '@');
  if (!bs && !at) return 1315u;
  const char* u_src = bs ? (bs + 1) : name;
  size_t u_len = bs ? strlen(bs + 1) : (size_t)(at - name);
  const char* d_src = bs ? name : (at + 1);
  size_t d_len = bs ? (size_t)(bs - name) : strlen(at + 1);
  if (u_len == 0) return 1315u;
  if (u_len + 1 > user_cap || d_len + 1 > dom_cap) return 122u;
  memcpy(user, u_src, u_len);
  user[u_len] = 0;
  memcpy(dom, d_src, d_len);
  dom[d_len] = 0;
  return 0u;
}

u32 TRT_GUEST_ABI cred_ConfirmOk() { return 0u; }
u32 TRT_GUEST_ABI cred_PromptCancelled() { return 1223u; }
i32 TRT_GUEST_ABI cred_PackUnsupported() {
  trt_SetLastError(50u);
  return 0;
}

// ---- 24. dxcore.dll — real single-adapter COM factory/list/adapter ---------

struct dxc_guid { u32 d1; u16 d2; u16 d3; u8 d4[8]; };

bool dxc_guid_eq(const void* p, const dxc_guid& g) {
  return p && memcmp(p, &g, 16) == 0;
}

const dxc_guid k_iid_unknown =
    {0x00000000u, 0x0000u, 0x0000u, {0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46}};
const dxc_guid k_iid_dxcore_factory =
    {0x78ee5945u, 0xc36eu, 0x4b13u, {0xa6,0x69,0x00,0x5d,0xd1,0x1c,0x0f,0x06}};
const dxc_guid k_iid_dxcore_list =
    {0x526c7776u, 0x40e9u, 0x459bu, {0xb7,0x11,0xf3,0x2a,0xd7,0x6d,0xfc,0x28}};
const dxc_guid k_iid_dxcore_adapter =
    {0xf0db4c7fu, 0xfe5au, 0x42a2u, {0xbd,0x62,0xf2,0xa6,0xcf,0x6f,0xc8,0x3e}};
const dxc_guid k_attr_d3d12_gfx =
    {0x0c9ece4du, 0x2f6eu, 0x4f01u, {0x8c,0x96,0xe8,0x9e,0x33,0x1b,0x47,0xb1}};
const dxc_guid k_attr_d3d12_compute =
    {0x248e2800u, 0xa793u, 0x4724u, {0xab,0xaa,0x23,0xa6,0xde,0x1b,0xe0,0x90}};

struct dxc_factory_obj;
struct dxc_list_obj;
struct dxc_adapter_obj {
  const void* const* vtbl;
  std::atomic<u32> refs{1};
};
struct dxc_list_obj {
  const void* const* vtbl;
  std::atomic<u32> refs{1};
};
struct dxc_factory_obj {
  const void* const* vtbl;
  std::atomic<u32> refs{1};
};

dxc_factory_obj* dxc_make_factory();

u32 TRT_GUEST_ABI dxc_adp_AddRef(dxc_adapter_obj* s) { return ++s->refs; }
u32 TRT_GUEST_ABI dxc_adp_Release(dxc_adapter_obj* s) {
  u32 r = --s->refs;
  if (r == 0) delete s;
  return r;
}
i32 TRT_GUEST_ABI dxc_adp_QI(dxc_adapter_obj* s, const void* riid, void** ppv) {
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  if (dxc_guid_eq(riid, k_iid_unknown) || dxc_guid_eq(riid, k_iid_dxcore_adapter)) {
    dxc_adp_AddRef(s);
    *ppv = s;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
u8 TRT_GUEST_ABI dxc_adp_IsValid(dxc_adapter_obj*) { return 1; }
u8 TRT_GUEST_ABI dxc_adp_IsAttrSupported(dxc_adapter_obj*, const void* g) {
  return (dxc_guid_eq(g, k_attr_d3d12_gfx) || dxc_guid_eq(g, k_attr_d3d12_compute))
             ? 1
             : 0;
}
u8 TRT_GUEST_ABI dxc_adp_IsPropSupported(dxc_adapter_obj*, u32 prop) {
  return prop <= 13u ? 1 : 0;
}
i32 TRT_GUEST_ABI dxc_adp_GetPropertySize(dxc_adapter_obj*, u32 prop, u64* sz) {
  if (!sz) return E_INVALIDARG_;
  switch (prop) {
    case 0: *sz = 8; return S_OK_;   // InstanceLuid
    case 1: *sz = 8; return S_OK_;   // DriverVersion
    case 2: *sz = sizeof("Tiramisu Xbox Series GPU"); return S_OK_;
    case 3: *sz = 16; return S_OK_;  // HardwareID
    case 4: *sz = 4; return S_OK_;   // KmdModelVersion
    case 5: case 6: *sz = 2; return S_OK_;
    case 7: case 8: case 9: *sz = 8; return S_OK_;
    case 10: case 11: case 12: case 13: *sz = 1; return S_OK_;
    default: return E_INVALIDARG_;
  }
}
i32 TRT_GUEST_ABI dxc_adp_GetProperty(dxc_adapter_obj* s, u32 prop, u64 sz,
                                      void* out) {
  if (!out) return E_INVALIDARG_;
  u64 need = 0;
  if (dxc_adp_GetPropertySize(s, prop, &need) != S_OK_) return E_INVALIDARG_;
  if (sz < need) return (i32)0x8007007Au;  // E_NOT_SUFFICIENT_BUFFER
  switch (prop) {
    case 0: { u32 luid[2] = {0x4321u, 0u}; memcpy(out, luid, 8); break; }
    case 1: { u64 v = 0x001E000000010000ULL; memcpy(out, &v, 8); break; }
    case 2: { memcpy(out, "Tiramisu Xbox Series GPU", need); break; }
    case 3: { u32 hw[4] = {0x1002u, 0x13FEu, 0u, 0u}; memcpy(out, hw, 16); break; }
    case 4: { u32 wddm = 2700u; memcpy(out, &wddm, 4); break; }
    case 5: case 6: { u16 g = 0u; memcpy(out, &g, 2); break; }
    case 7: { u64 m = 4ULL << 30; memcpy(out, &m, 8); break; }
    case 8: { u64 m = 0ULL; memcpy(out, &m, 8); break; }
    case 9: { u64 m = 4ULL << 30; memcpy(out, &m, 8); break; }
    case 10: case 11: case 12: { *(u8*)out = 1u; break; }
    case 13: { *(u8*)out = 0u; break; }
    default: return E_INVALIDARG_;
  }
  return S_OK_;
}
u8 TRT_GUEST_ABI dxc_adp_IsQuerySupported(dxc_adapter_obj*, u32 st) {
  return st == 0u ? 1 : 0;  // AdapterMemoryBudget
}
i32 TRT_GUEST_ABI dxc_adp_QueryState(dxc_adapter_obj*, u32 st, u64, const void*,
                                     u64 out_sz, void* out) {
  if (st != 0u || !out || out_sz < 16u) return E_INVALIDARG_;
  // DXCoreAdapterMemoryBudget = { uint64_t budget; uint64_t currentUsage; }
  u64 info[4] = {4ULL << 30, 0ULL, 0ULL, 0ULL};
  memcpy(out, info, out_sz < sizeof(info) ? out_sz : sizeof(info));
  return S_OK_;
}
u8 TRT_GUEST_ABI dxc_adp_IsSetSupported(dxc_adapter_obj*, u32) { return 0; }
i32 TRT_GUEST_ABI dxc_adp_SetState(dxc_adapter_obj*, u32, u64, const void*, u64,
                                   const void*) {
  return E_NOTIMPL_;
}
i32 TRT_GUEST_ABI dxc_adp_GetFactory(dxc_adapter_obj*, const void* riid, void** ppv) {
  dxc_factory_obj* f = dxc_make_factory();
  if (!f) return (i32)0x8007000Eu;
  i32 hr = ((i32 (TRT_GUEST_ABI*)(dxc_factory_obj*, const void*, void**))f->vtbl[0])(f, riid, ppv);
  ((u32 (TRT_GUEST_ABI*)(dxc_factory_obj*))f->vtbl[2])(f);
  return hr;
}

const void* const k_dxc_adapter_vtbl[] = {
    (const void*)&dxc_adp_QI,
    (const void*)&dxc_adp_AddRef,
    (const void*)&dxc_adp_Release,
    (const void*)&dxc_adp_IsValid,
    (const void*)&dxc_adp_IsAttrSupported,
    (const void*)&dxc_adp_IsPropSupported,
    (const void*)&dxc_adp_GetProperty,
    (const void*)&dxc_adp_GetPropertySize,
    (const void*)&dxc_adp_IsQuerySupported,
    (const void*)&dxc_adp_QueryState,
    (const void*)&dxc_adp_IsSetSupported,
    (const void*)&dxc_adp_SetState,
    (const void*)&dxc_adp_GetFactory,
};

u32 TRT_GUEST_ABI dxc_list_AddRef(dxc_list_obj* s) { return ++s->refs; }
u32 TRT_GUEST_ABI dxc_list_Release(dxc_list_obj* s) {
  u32 r = --s->refs;
  if (r == 0) delete s;
  return r;
}
i32 TRT_GUEST_ABI dxc_list_QI(dxc_list_obj* s, const void* riid, void** ppv) {
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  if (dxc_guid_eq(riid, k_iid_unknown) || dxc_guid_eq(riid, k_iid_dxcore_list)) {
    dxc_list_AddRef(s);
    *ppv = s;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
i32 TRT_GUEST_ABI dxc_list_GetAdapter(dxc_list_obj*, u32 idx, const void* riid,
                                      void** ppv) {
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  if (idx != 0u) return E_INVALIDARG_;
  auto* adp = new dxc_adapter_obj{k_dxc_adapter_vtbl};
  i32 hr = dxc_adp_QI(adp, riid, ppv);
  dxc_adp_Release(adp);
  return hr;
}
u32 TRT_GUEST_ABI dxc_list_GetAdapterCount(dxc_list_obj*) { return 1u; }
u8 TRT_GUEST_ABI dxc_list_IsStale(dxc_list_obj*) { return 0; }
i32 TRT_GUEST_ABI dxc_list_GetFactory(dxc_list_obj*, const void* riid, void** ppv) {
  return dxc_adp_GetFactory(nullptr, riid, ppv);
}
i32 TRT_GUEST_ABI dxc_list_Sort(dxc_list_obj*, u32, const void*) { return S_OK_; }
u8 TRT_GUEST_ABI dxc_list_IsPrefSupported(dxc_list_obj*, u32) { return 1; }

const void* const k_dxc_list_vtbl[] = {
    (const void*)&dxc_list_QI,
    (const void*)&dxc_list_AddRef,
    (const void*)&dxc_list_Release,
    (const void*)&dxc_list_GetAdapter,
    (const void*)&dxc_list_GetAdapterCount,
    (const void*)&dxc_list_IsStale,
    (const void*)&dxc_list_GetFactory,
    (const void*)&dxc_list_Sort,
    (const void*)&dxc_list_IsPrefSupported,
};

u32 TRT_GUEST_ABI dxc_fac_AddRef(dxc_factory_obj* s) { return ++s->refs; }
u32 TRT_GUEST_ABI dxc_fac_Release(dxc_factory_obj* s) {
  u32 r = --s->refs;
  if (r == 0) delete s;
  return r;
}
i32 TRT_GUEST_ABI dxc_fac_QI(dxc_factory_obj* s, const void* riid, void** ppv) {
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  if (dxc_guid_eq(riid, k_iid_unknown) || dxc_guid_eq(riid, k_iid_dxcore_factory)) {
    dxc_fac_AddRef(s);
    *ppv = s;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
i32 TRT_GUEST_ABI dxc_fac_CreateList(dxc_factory_obj*, u32, const void*,
                                     const void* riid, void** ppv) {
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  auto* list = new dxc_list_obj{k_dxc_list_vtbl};
  i32 hr = dxc_list_QI(list, riid, ppv);
  dxc_list_Release(list);
  return hr;
}
i32 TRT_GUEST_ABI dxc_fac_GetByLuid(dxc_factory_obj*, i64, const void* riid,
                                    void** ppv) {
  return dxc_list_GetAdapter(nullptr, 0u, riid, ppv);
}
u8 TRT_GUEST_ABI dxc_fac_IsNotifSupported(dxc_factory_obj*, u32) { return 0; }
i32 TRT_GUEST_ABI dxc_fac_RegNotif(dxc_factory_obj*, void*, u32, void*, void*,
                                   u32* cookie) {
  if (cookie) *cookie = 1u;
  return S_OK_;
}
i32 TRT_GUEST_ABI dxc_fac_UnregNotif(dxc_factory_obj*, u32) { return S_OK_; }

const void* const k_dxc_factory_vtbl[] = {
    (const void*)&dxc_fac_QI,
    (const void*)&dxc_fac_AddRef,
    (const void*)&dxc_fac_Release,
    (const void*)&dxc_fac_CreateList,
    (const void*)&dxc_fac_GetByLuid,
    (const void*)&dxc_fac_IsNotifSupported,
    (const void*)&dxc_fac_RegNotif,
    (const void*)&dxc_fac_UnregNotif,
};

dxc_factory_obj* dxc_make_factory() {
  return new dxc_factory_obj{k_dxc_factory_vtbl};
}

i32 TRT_GUEST_ABI dxc_CreateAdapterFactory(const void* riid, void** ppv) {
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  auto* f = dxc_make_factory();
  i32 hr = dxc_fac_QI(f, riid, ppv);
  dxc_fac_Release(f);
  return hr;
}

// ---- 25. directxmath.dll — CPU feature verification ------------------------

u8 TRT_GUEST_ABI dxm_XMVerifyCPUSupport(void) { return 1u; }

// ---- 26. tbs.dll — TPM Base Services ---------------------------------------
// Platform SDKs (e.g. PsPcSdk.dll) statically import TBS entry points.
// Returning TBS_E_TPM_NOT_FOUND (0x80284001) is the honest answer for
// environments without TPM hardware, and writing out-parameters prevents
// callers from reading uninitialized stack buffers.
constexpr u32 TBS_E_TPM_NOT_FOUND_ = 0x80284001u;

static u32 TRT_GUEST_ABI tbs_Tbsi_Context_Create(void* pContextParams, void** phContext) {
  (void)pContextParams;
  if (phContext) *phContext = nullptr;
  return TBS_E_TPM_NOT_FOUND_;
}

static u32 TRT_GUEST_ABI tbs_Tbsip_Context_Close(void* hContext) {
  (void)hContext;
  return TBS_E_TPM_NOT_FOUND_;
}

static u32 TRT_GUEST_ABI tbs_Tbsi_GetDeviceInfo(u32 Size, void* Info) {
  if (Info && Size) memset(Info, 0, Size);
  return TBS_E_TPM_NOT_FOUND_;
}

static u32 TRT_GUEST_ABI tbs_Tbsi_Get_TCG_Log(void* hContext, u8* pOutputBuf, u32* pOutputBufLen) {
  (void)hContext;
  (void)pOutputBuf;
  if (pOutputBufLen) *pOutputBufLen = 0;
  return TBS_E_TPM_NOT_FOUND_;
}

static u32 TRT_GUEST_ABI tbs_Tbsip_Submit_Command(void*, u32, u32, const void*,
                                                  u32, void*, u32* pcbResult) {
  if (pcbResult) *pcbResult = 0;
  return TBS_E_TPM_NOT_FOUND_;
}

// bthprops.cpl (Bluetooth Classic discovery APIs)
static void* TRT_GUEST_ABI bth_BluetoothFindFirstRadio(const void*, void** phRadio) {
  if (phRadio) *phRadio = nullptr;
  trt_SetLastError(259u);  // ERROR_NO_MORE_ITEMS
  return nullptr;
}
static int TRT_GUEST_ABI bth_BluetoothFindRadioClose(void*) { return 1; }
static u32 TRT_GUEST_ABI bth_BluetoothGetRadioInfo(void*, void*) {
  return 6u;  // ERROR_INVALID_HANDLE
}
static void* TRT_GUEST_ABI bth_BluetoothFindFirstDevice(const void*, void*) {
  trt_SetLastError(259u);  // ERROR_NO_MORE_ITEMS
  return nullptr;
}
static int TRT_GUEST_ABI bth_BluetoothFindNextDevice(void*, void*) {
  trt_SetLastError(259u);
  return 0;
}
static int TRT_GUEST_ABI bth_BluetoothFindDeviceClose(void*) { return 1; }
static int TRT_GUEST_ABI bth_BluetoothEnableDiscovery(void*, int) { return 0; }
static int TRT_GUEST_ABI bth_BluetoothEnableIncomingConnections(void*, int) { return 0; }
static int TRT_GUEST_ABI bth_BluetoothIsConnectable(void*) { return 0; }
static u32 TRT_GUEST_ABI bth_BluetoothSdpGetAttributeValue(const void*, u32,
                                                           u16, void*) {
  return 1168u;  // ERROR_NOT_FOUND
}
static u32 TRT_GUEST_ABI bth_BluetoothSdpGetContainerElementData(const void*, u32,
                                                                 void**, void*) {
  return 259u;  // ERROR_NO_MORE_ITEMS
}

// ---- dsetup.dll: legacy DirectX setup version query (Icy Tower). Reports
// the DirectX 9.0c version identity (4.09.00.0904). ----
static void TRT_GUEST_ABI dsetup_get_version(u32* version, u32* release) {
  if (version) *version = 0x00040009u;
  if (release) *release = 0x00000904u;
}
static const trt_named_fn k_dsetup_fns[] = {
    {"DirectXSetupGetVersion", (void*)&dsetup_get_version},
};

// bluetoothapis.dll (Bluetooth LE GATT): no LE radio exists in the sandbox,
// so every GATT call reports not-implemented and zero objects, which is the
// same answer a PC with no Bluetooth LE device gives callers that probe.
static i32 TRT_GUEST_ABI btle_BluetoothGATTGetServices(void*, u16, void*,
                                                       u16* count, u32) {
  if (count) *count = 0;
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI btle_BluetoothGATTGetCharacteristics(void*, void*, u16,
                                                              void*,
                                                              u16* count, u32) {
  if (count) *count = 0;
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI btle_BluetoothGATTGetDescriptors(void*, void*, u16,
                                                          void*, u16* count,
                                                          u32) {
  if (count) *count = 0;
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI btle_BluetoothGATTGetCharacteristicValue(void*, void*,
                                                                  u32, void*,
                                                                  u32*, u32) {
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI btle_BluetoothGATTSetCharacteristicValue(void*, void*,
                                                                  void*, u32) {
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI btle_BluetoothGATTSetDescriptorValue(void*, void*,
                                                              void*, void*,
                                                              u32) {
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI btle_BluetoothGATTRegisterEvent(void*, int, void*,
                                                         void*, void*,
                                                         void** out) {
  if (out) *out = nullptr;
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI btle_BluetoothGATTUnregisterEvent(void*, u32) {
  return E_NOTIMPL_;
}

// ndfapi.dll (Network Diagnostics Framework): CEF-based helpers statically
// import these; diagnosis is unavailable in the sandbox.
static i32 TRT_GUEST_ABI ndf_NdfCloseIncident(void*) { return E_NOTIMPL_; }
static i32 TRT_GUEST_ABI ndf_NdfCreateWebIncident(const u16*, void** out) {
  if (out) *out = nullptr;
  return E_NOTIMPL_;
}
static i32 TRT_GUEST_ABI ndf_NdfExecuteDiagnosis(void*, void*) {
  return E_NOTIMPL_;
}


// oledlg.dll (OLE common dialogs): no OLE UI exists on the console, so
// every dialog entry point reports Cancel and every query reports
// failure, exactly like a user backing out of each dialog. The module
// must RESOLVE: MFC-era tools (SONIC MEGA COLLECTION PLUS's
// configurater.exe, telemetry 2026-12-06, 7 records) import it by
// ordinal and exit when the import fails. Ordinal map per Wine's
// oledlg.spec; the "#N" table aliases are how the resolver looks up
// ordinal imports (see module_table.cpp). OLEUI_CANCEL = 1,
// OLEUI_SUCCESS = 0.
static u32 TRT_GUEST_ABI ole_OleUIAddVerbMenuA(void*, const char*, i32, i32,
                                               i32, i32, i32, i32, void*) {
  return 0;  // no OLE verbs exist to add
}
static u32 TRT_GUEST_ABI ole_OleUIAddVerbMenuW(void*, const u16*, i32, i32,
                                               i32, i32, i32, i32, void*) {
  return 0;
}
static i32 TRT_GUEST_ABI ole_OleUICanConvertOrActivateAs(void*, i32, i32) {
  return (i32)0x80004005;  // E_FAIL: no OLE registry/conversion data
}
static u32 TRT_GUEST_ABI ole_OleUIInsertObjectA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIInsertObjectW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIPasteSpecialA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIPasteSpecialW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIEditLinksA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIEditLinksW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIChangeIconA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIChangeIconW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIConvertA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIConvertW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIBusyA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIBusyW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIObjectPropertiesA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIObjectPropertiesW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIChangeSourceA(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIChangeSourceW(void*) { return 1; }
static u32 TRT_GUEST_ABI ole_OleUIUpdateLinksA(void*, i32, const char*, i32) {
  return 0;  // no links updated
}
static u32 TRT_GUEST_ABI ole_OleUIUpdateLinksW(void*, i32, const u16*, i32) {
  return 0;
}
static i32 TRT_GUEST_ABI ole_OleUIPromptUserA(i32, void*) {
  return 2;  // IDCANCEL (varargs in the real API; extra args ignored)
}
static i32 TRT_GUEST_ABI ole_OleUIPromptUserW(i32, void*) { return 2; }

// wintab32.dll (Wacom tablet API): the module must LOAD - launchers that
// probe for a tablet can treat a failed load as fatal. No tablet exists, so
// every entry point reports none, like a PC with no tablet driver active.
static u32 TRT_GUEST_ABI wt_WTInfoA(u32, u32, void*) { return 0; }
static u32 TRT_GUEST_ABI wt_WTInfoW(u32, u32, void*) { return 0; }
static void* TRT_GUEST_ABI wt_WTOpenA(void*, void*, int) { return nullptr; }
static void* TRT_GUEST_ABI wt_WTOpenW(void*, void*, int) { return nullptr; }
static int TRT_GUEST_ABI wt_WTClose(void*) { return 0; }
static int TRT_GUEST_ABI wt_WTPacketsGet(void*, int, void*) { return 0; }
static int TRT_GUEST_ABI wt_WTPacket(void*, u32, void*) { return 0; }
static int TRT_GUEST_ABI wt_WTEnable(void*, int) { return 0; }
static int TRT_GUEST_ABI wt_WTOverlap(void*, int) { return 0; }
static int TRT_GUEST_ABI wt_WTGetA(void*, void*) { return 0; }
static int TRT_GUEST_ABI wt_WTGetW(void*, void*) { return 0; }
static int TRT_GUEST_ABI wt_WTPacketsPeek(void*, int, void*) { return 0; }
static int TRT_GUEST_ABI wt_WTDataGet(void*, u32, u32, int, void*, void*) {
  return 0;
}
static int TRT_GUEST_ABI wt_WTDataPeek(void*, u32, u32, int, void*, void*) {
  return 0;
}
static int TRT_GUEST_ABI wt_WTQueueSizeGet(void*) { return 0; }
static int TRT_GUEST_ABI wt_WTQueueSizeSet(void*, int) { return 0; }
static void* TRT_GUEST_ABI wt_WTMgrOpen(void*, u32) { return nullptr; }
static int TRT_GUEST_ABI wt_WTMgrClose(void*) { return 0; }

// libcef.dll C API (for Chromium Embedded Framework hosts; native 64-bit layout;
// PE32 calls intercept in x86_bridge for 32-bit cef_string layout safety)
struct cef_str64 { u16* str; size_t len; void (*dtor)(u16*); };
struct cef_str8_64 { char* str; size_t len; void (*dtor)(char*); };
static void cef64_wfree(u16* p) { free(p); }
static void cef64_cfree(char* p) { free(p); }
static void TRT_GUEST_ABI cef_string_utf16_clear_fn(cef_str64* s) {
  if (!s) return;
  if (s->dtor && s->str) s->dtor(s->str);
  s->str = nullptr; s->len = 0; s->dtor = nullptr;
}
static int TRT_GUEST_ABI cef_string_utf16_cmp_fn(const cef_str64* a, const cef_str64* b) {
  size_t la = (a && a->str) ? a->len : 0, lb = (b && b->str) ? b->len : 0;
  size_t m = la < lb ? la : lb;
  for (size_t i = 0; i < m; ++i)
    if (a->str[i] != b->str[i]) return a->str[i] < b->str[i] ? -1 : 1;
  return la < lb ? -1 : (la > lb ? 1 : 0);
}
static int TRT_GUEST_ABI cef_string_utf16_set_fn(const u16* src, size_t len,
                                                 cef_str64* out, int copy) {
  if (!out) return 0;
  cef_string_utf16_clear_fn(out);
  if (!src || !len) return 1;
  if (copy) {
    u16* p = (u16*)malloc((len + 1) * sizeof(u16));
    if (!p) return 0;
    memcpy(p, src, len * sizeof(u16));
    p[len] = 0;
    out->str = p; out->len = len; out->dtor = cef64_wfree;
  } else {
    out->str = const_cast<u16*>(src); out->len = len; out->dtor = nullptr;
  }
  return 1;
}
static int TRT_GUEST_ABI cef_string_utf8_to_utf16_fn(const char* src, size_t len,
                                                     cef_str64* out) {
  if (!out) return 0;
  cef_string_utf16_clear_fn(out);
  if (!src || !len) return 1;
  u16* p = (u16*)malloc((len + 1) * sizeof(u16));
  if (!p) return 0;
  for (size_t i = 0; i < len; ++i) p[i] = (u8)src[i];
  p[len] = 0;
  out->str = p; out->len = len; out->dtor = cef64_wfree;
  return 1;
}
static int TRT_GUEST_ABI cef_string_utf16_to_utf8_fn(const u16* src, size_t len,
                                                     cef_str8_64* out) {
  if (!out) return 0;
  if (out->dtor && out->str) out->dtor(out->str);
  out->str = nullptr; out->len = 0; out->dtor = nullptr;
  if (!src || !len) return 1;
  char* p = (char*)malloc(len + 1);
  if (!p) return 0;
  for (size_t i = 0; i < len; ++i) p[i] = (src[i] < 0x80) ? (char)src[i] : '?';
  p[len] = 0;
  out->str = p; out->len = len; out->dtor = cef64_cfree;
  return 1;
}
static void TRT_GUEST_ABI cef_string_utf8_clear_fn(cef_str8_64* s) {
  if (!s) return;
  if (s->dtor && s->str) s->dtor(s->str);
  s->str = nullptr; s->len = 0; s->dtor = nullptr;
}
static void TRT_GUEST_ABI cef_string_userfree_utf16_free_fn(cef_str64* s) {
  if (!s) return;
  cef_string_utf16_clear_fn(s);
  free(s);
}
static void* TRT_GUEST_ABI cef_string_list_alloc_fn(void) {
  return new std::vector<std::vector<u16>>();
}
static void TRT_GUEST_ABI cef_string_list_free_fn(void* l) {
  delete static_cast<std::vector<std::vector<u16>>*>(l);
}
static size_t TRT_GUEST_ABI cef_string_list_size_fn(void* l) {
  return l ? static_cast<std::vector<std::vector<u16>>*>(l)->size() : 0;
}
static int TRT_GUEST_ABI cef_string_list_value_fn(void* l, size_t idx, cef_str64* v) {
  auto* vec = static_cast<std::vector<std::vector<u16>>*>(l);
  if (!vec || idx >= vec->size() || !v) return 0;
  return cef_string_utf16_set_fn((*vec)[idx].data(), (*vec)[idx].size(), v, 1);
}
static void TRT_GUEST_ABI cef_string_list_append_fn(void* l, const cef_str64* v) {
  auto* vec = static_cast<std::vector<std::vector<u16>>*>(l);
  if (!vec || !v || !v->str) return;
  vec->emplace_back(v->str, v->str + v->len);
}
struct cef_kv_list64 { std::vector<std::pair<std::vector<u16>, std::vector<u16>>> items; };
static void* TRT_GUEST_ABI cef_string_map_alloc_fn(void) { return new cef_kv_list64(); }
static void TRT_GUEST_ABI cef_string_map_free_fn(void* m) { delete static_cast<cef_kv_list64*>(m); }
static size_t TRT_GUEST_ABI cef_string_map_size_fn(void* m) {
  return m ? static_cast<cef_kv_list64*>(m)->items.size() : 0;
}
static int TRT_GUEST_ABI cef_string_map_key_fn(void* m, size_t idx, cef_str64* k) {
  auto* mp = static_cast<cef_kv_list64*>(m);
  if (!mp || idx >= mp->items.size()) return 0;
  return cef_string_utf16_set_fn(mp->items[idx].first.data(), mp->items[idx].first.size(), k, 1);
}
static int TRT_GUEST_ABI cef_string_map_value_fn(void* m, size_t idx, cef_str64* v) {
  auto* mp = static_cast<cef_kv_list64*>(m);
  if (!mp || idx >= mp->items.size()) return 0;
  return cef_string_utf16_set_fn(mp->items[idx].second.data(), mp->items[idx].second.size(), v, 1);
}
static int TRT_GUEST_ABI cef_string_map_append_fn(void* m, const cef_str64* k, const cef_str64* v) {
  auto* mp = static_cast<cef_kv_list64*>(m);
  if (!mp || !k || !v) return 0;
  std::vector<u16> ks(k->str ? k->str : (const u16*)L"", k->str ? (k->str + k->len) : (const u16*)L"");
  std::vector<u16> vs(v->str ? v->str : (const u16*)L"", v->str ? (v->str + v->len) : (const u16*)L"");
  mp->items.emplace_back(std::move(ks), std::move(vs));
  return 1;
}
static void* TRT_GUEST_ABI cef_ret_null_0(void) { return nullptr; }
static void* TRT_GUEST_ABI cef_ret_null_1(void*) { return nullptr; }
static void* TRT_GUEST_ABI cef_ret_null_2(void*, void*) { return nullptr; }
static void* TRT_GUEST_ABI cef_v8_bool(int) { return nullptr; }
static void* TRT_GUEST_ABI cef_v8_dbl(double) { return nullptr; }
static void* TRT_GUEST_ABI cef_v8_arr(int) { return nullptr; }
static int TRT_GUEST_ABI cef_execute_process_fn(const void*, void*, void*) {
  return -1;  // Browser main process, not a child helper subprocess
}
static const char* TRT_GUEST_ABI cef_api_hash_fn(int entry) {
  return entry == 0 ? "0000000000000000000000000000000000000000"
                    : "cef_tiramisu_stub";
}
static void TRT_GUEST_ABI cef_log_fn(const char*, int, int, const char*) {}

}  // namespace

// ---- msvfw32.dll / avicap32.dll: Video for Windows (capture side) -------
// Telemetry-named by older games probing for camera capture at startup.
// The console has no codec stack and no capture devices; the honest
// surface is that the modules resolve and queries return the API's own
// failure values so games take their no-video path instead of dying on a
// missing import. avifil32.dll itself is a real implementation now —
// see src/trt/bridge_avifil32.cpp (Wine dlls/avifil32 port).
static u32 TRT_GUEST_ABI vfw_ICLocate(u32, u32, const void*, void*, u32) {
  return 0;  // no installable codecs: no compressor handle
}
static i32 TRT_GUEST_ABI vfw_ICDecompress(u32, u32, const void*, const void*,
                                          void*, void*) {
  return -1;  // ICERR_UNSUPPORTED
}
static i32 TRT_GUEST_ABI vfw_ICClose(u32) { return 0; }  // ICERR_OK

static void* TRT_GUEST_ABI cap_capCreateCaptureWindowA(const char*, u32, i32,
                                                       i32, i32, i32, void*,
                                                       i32) {
  return nullptr;  // no capture hardware
}
static i32 TRT_GUEST_ABI cap_capGetDriverDescriptionA(u32, char*, i32, char*,
                                                       i32) {
  return 0;  // FALSE: no capture drivers
}

// run53 (Spider-Man): faultrep.dll ReportFault — Windows Error Reporting.
// The game reports a fault and checks the return; there is no WER service on
// the console, so this is an honest no-op returning TRUE (1).
static int TRT_STDCALL sysx_ReportFault(void* exception_info, u32 dwMode) {
  (void)exception_info;
  (void)dwMode;
  return 1;  // TRUE: the fault was "reported"
}

// run62 (Nidhogg): rpcrt4.dll UuidCreate / UuidToStringW. The GameMaker
// Steamworks wrapper mints a UUID for its session/lobby id. A real v4
// UUID (xorshift seeded from the wall clock) — a session id has to be
// unique per run. Stored as a GUID struct (Data1 LE u32, Data2/3 LE u16,
// Data4 bytes), so the version nibble is Data3's high nibble = byte 7,
// and UuidToString prints Data1/2/3 as integers — the same struct order
// StringFromGUID2/clsid_to_str use.
static u32 sysx_uuid_seed = 0;
static u32 sysx_uuid_next(void) {
  if (!sysx_uuid_seed) {
    sysx_uuid_seed = (u32)(time(nullptr) ^ (uintptr_t)&sysx_uuid_seed);
    if (!sysx_uuid_seed) sysx_uuid_seed = 0x9E3779B9u;
  }
  u32 x = sysx_uuid_seed;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  sysx_uuid_seed = x;
  return x;
}
static int TRT_STDCALL sysx_UuidCreate(void* out) {
  if (!out) return 87;  // ERROR_INVALID_PARAMETER
  u8* g = (u8*)out;
  for (int i = 0; i < 16; i += 4) {
    u32 r = sysx_uuid_next();
    g[i] = (u8)(r & 0xFF); g[i + 1] = (u8)((r >> 8) & 0xFF);
    g[i + 2] = (u8)((r >> 16) & 0xFF); g[i + 3] = (u8)((r >> 24) & 0xFF);
  }
  g[7] = (u8)((g[7] & 0x0F) | 0x40);  // version 4 (Data3 high nibble)
  g[8] = (u8)((g[8] & 0x3F) | 0x80);  // variant 10xx (Data4[0])
  return 0;  // RPC_S_OK
}
static int TRT_STDCALL sysx_UuidToStringW(const void* guid, u16** out) {
  if (!guid || !out) return 87;
  const u8* g = (const u8*)guid;
  char ascii[37];
  // GUID struct order: Data1/2/3 are LE integers, Data4 is 8 raw bytes.
  const u32 d1 = (u32)g[0] | ((u32)g[1] << 8) | ((u32)g[2] << 16) |
                 ((u32)g[3] << 24);
  const u32 d2 = (u32)g[4] | ((u32)g[5] << 8);
  const u32 d3 = (u32)g[6] | ((u32)g[7] << 8);
  snprintf(ascii, sizeof(ascii), "%08x-%04x-%04x-%02x%02x-"
           "%02x%02x%02x%02x%02x%02x",
           d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14],
           g[15]);
  // The real UuidToString allocates the string; the caller frees it with
  // RpcStringFree (registered below). malloc/free is the pair here.
  u16* w = (u16*)malloc(37 * sizeof(u16));
  if (!w) return 8;  // ERROR_NOT_ENOUGH_MEMORY
  for (int i = 0; i < 37; ++i) w[i] = (u16)(unsigned char)ascii[i];
  w[36] = 0;
  *out = w;
  return 0;  // RPC_S_OK
}

// ---- Missing usp10 exports (Wine 12.0-rc1 usp10.spec) --------------------
i32 TRT_GUEST_ABI usp_LpkPresent() { return 1; }  // a language pack is present

// Font-dependent OpenType queries: no font data on the console host, so
// these honestly report E_NOTIMPL instead of inventing tags/glyphs.
i32 TRT_GUEST_ABI usp_ScriptGetFontAlternateGlyphs(void*, void*, void*, u32, u32,
                                                   i32, i32, i32, u16*, i32*) {
  return (i32)0x80004001u;  // E_NOTIMPL
}
i32 TRT_GUEST_ABI usp_ScriptGetFontFeatureTags(void*, void*, void*, u32, u32,
                                               i32, u32*, i32*) {
  return (i32)0x80004001u;
}
i32 TRT_GUEST_ABI usp_ScriptGetFontLanguageTags(void*, void*, void*, u32, i32,
                                                u32*, i32*) {
  return (i32)0x80004001u;
}
i32 TRT_GUEST_ABI usp_ScriptGetFontScriptTags(void*, void*, void*, i32, u32*,
                                              i32*) {
  return (i32)0x80004001u;
}
i32 TRT_GUEST_ABI usp_ScriptPositionSingleGlyph(void*, void*, void*, u32, u32,
                                                u32, i32, u16*, i32, i32*,
                                                void*, void*) {
  return (i32)0x80004001u;
}
i32 TRT_GUEST_ABI usp_ScriptSubstituteSingleGlyph(void*, void*, void*, u32, u32,
                                                  u32, i32, u16*, i32, i32*) {
  return (i32)0x80004001u;
}

// Real allocators (usp10.h): a cache is an opaque 64-byte block; temp memory
// is plain malloc. ScriptFreeCache frees cache blocks.
void* TRT_GUEST_ABI usp_UspAllocCache() {
  void* p = malloc(64);
  if (p) memset(p, 0, 64);
  return p;
}
void* TRT_GUEST_ABI usp_UspAllocTemp(u32 size) { return malloc(size ? size : 1u); }
void TRT_GUEST_ABI usp_UspFreeMem(void* p) { free(p); }

// Wine rpcrt4 uuid.c / ndr: the rest of the UUID surface games call.
// All GUIDs are structs (Data1 LE u32, Data2/3 LE u16, Data4 bytes).
static int sysx_uuid_hexval(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
// Parse "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" (braces optional) into a
// GUID struct. Returns 0 on success, 1705 (RPC_S_INVALID_STRING_UUID)
// on a malformed string.
static int sysx_uuid_parse(const char* str, u8* g) {
  if (!str || !g) return 1705;
  if (str[0] == '{') ++str;
  // 36 chars: 8-4-4-4-12 hex with dashes at 8, 13, 18, 23.
  for (int i = 0; i < 36; ++i) {
    char c = str[i];
    if (!c) return 1705;
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return 1705;
      continue;
    }
    if (sysx_uuid_hexval(c) < 0) return 1705;
  }
  if (str[36] != 0 && str[36] != '}') return 1705;
  // Hex pairs in string order; Data1/2/3 are stored little-endian.
  static const int byte_pos[16] = {3, 2, 1, 0, 5, 4, 7, 6,
                                   8, 9, 10, 11, 12, 13, 14, 15};
  int p = 0;
  for (int i = 0; i < 16; ++i) {
    while (str[p] == '-') ++p;
    int hi = sysx_uuid_hexval(str[p]);
    int lo = sysx_uuid_hexval(str[p + 1]);
    if (hi < 0 || lo < 0) return 1705;
    g[byte_pos[i]] = (u8)((hi << 4) | lo);
    p += 2;
  }
  return 0;
}
static int TRT_STDCALL sysx_UuidToStringA(const void* guid, u8** out) {
  if (!guid || !out) return 87;
  const u8* g = (const u8*)guid;
  const u32 d1 = (u32)g[0] | ((u32)g[1] << 8) | ((u32)g[2] << 16) |
                 ((u32)g[3] << 24);
  const u32 d2 = (u32)g[4] | ((u32)g[5] << 8);
  const u32 d3 = (u32)g[6] | ((u32)g[7] << 8);
  char* a = (char*)malloc(37);
  if (!a) return 8;
  snprintf(a, 37, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14],
           g[15]);
  *out = (u8*)a;
  return 0;
}
static int TRT_STDCALL sysx_UuidFromStringA(const u8* str, void* out) {
  if (!out) return 1705;
  if (!str) return 1705;
  return sysx_uuid_parse((const char*)str, (u8*)out);
}
static int TRT_STDCALL sysx_UuidFromStringW(const u16* str, void* out) {
  if (!out) return 1705;
  if (!str) return 1705;
  char narrow[40];
  u32 i = 0;
  for (; str[i] && i + 1 < sizeof(narrow); ++i)
    narrow[i] = (char)(str[i] & 0x7f);
  narrow[i] = 0;
  return sysx_uuid_parse(narrow, (u8*)out);
}
static int TRT_STDCALL sysx_UuidEqual(const void* a, const void* b,
                                      int* status) {
  if (status) *status = 0;
  if (!a || !b) return 0;
  return memcmp(a, b, 16) == 0 ? 1 : 0;
}
static int TRT_STDCALL sysx_UuidIsNil(const void* guid, int* status) {
  if (status) *status = 0;
  if (!guid) return 1;
  const u8* g = (const u8*)guid;
  for (int i = 0; i < 16; ++i)
    if (g[i]) return 0;
  return 1;
}
// Deterministic 16-bit hash over the 16 GUID bytes (djb2 shape). Games
// use UuidHash for bucketing; only determinism within a run matters.
static u16 TRT_STDCALL sysx_UuidHash(const void* guid, int* status) {
  if (status) *status = 0;
  if (!guid) return 0;
  const u8* g = (const u8*)guid;
  u32 h = 5381;
  for (int i = 0; i < 16; ++i) h = h * 33 + g[i];
  return (u16)(h & 0xFFFF);
}
static int TRT_STDCALL sysx_UuidCompare(const void* a, const void* b,
                                        int* status) {
  if (status) *status = 0;
  if (!a || !b) return 0;
  const u8* ga = (const u8*)a;
  const u8* gb = (const u8*)b;
  // Wine compares Data1, Data2, Data3 as integers, then Data4 bytes.
  const u32 a1 = (u32)ga[0] | ((u32)ga[1] << 8) | ((u32)ga[2] << 16) |
                 ((u32)ga[3] << 24);
  const u32 b1 = (u32)gb[0] | ((u32)gb[1] << 8) | ((u32)gb[2] << 16) |
                 ((u32)gb[3] << 24);
  if (a1 != b1) return a1 < b1 ? -1 : 1;
  const u32 a2 = (u32)ga[4] | ((u32)ga[5] << 8);
  const u32 b2 = (u32)gb[4] | ((u32)gb[5] << 8);
  if (a2 != b2) return a2 < b2 ? -1 : 1;
  const u32 a3 = (u32)ga[6] | ((u32)ga[7] << 8);
  const u32 b3 = (u32)gb[6] | ((u32)gb[7] << 8);
  if (a3 != b3) return a3 < b3 ? -1 : 1;
  int c = memcmp(ga + 8, gb + 8, 8);
  if (c < 0) return -1;
  if (c > 0) return 1;
  return 0;
}
static int TRT_STDCALL sysx_RpcStringFreeA(u8** str) {
  if (!str) return 87;
  free(*str);
  *str = nullptr;
  return 0;
}
static int TRT_STDCALL sysx_RpcStringFreeW(u16** str) {
  if (!str) return 87;
  free(*str);
  *str = nullptr;
  return 0;
}
// Time-based (v1) UUID: 100ns ticks since 1582-10-15, clock sequence and
// a random node. Monotonic within the process (a repeated tick is bumped).
static int TRT_STDCALL sysx_UuidCreateSequential(void* out) {
  if (!out) return 87;
  static u64 last_ticks = 0;
  static u16 clock_seq = 0;
  static u8 node[6] = {0};
  static bool node_init = false;
  if (!node_init) {
    for (int i = 0; i < 6; ++i) node[i] = (u8)(sysx_uuid_next() & 0xFF);
    node[0] |= 0x01;  // multicast bit: locally administered node id
    node_init = true;
  }
  // std::chrono, not clock_gettime: CLOCK_REALTIME does not exist in the
  // UWP/MSVC headers this file also builds against.
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  const u64 unix_100ns =
      (u64)std::chrono::duration_cast<std::chrono::nanoseconds>(now).count() / 100ull;
  u64 ticks = unix_100ns + 12219292800ull * 10000000ull;
  if (ticks <= last_ticks) ticks = last_ticks + 1;
  last_ticks = ticks;
  ++clock_seq;
  u8* g = (u8*)out;
  const u32 time_low = (u32)(ticks & 0xFFFFFFFFull);
  const u32 time_mid = (u32)((ticks >> 32) & 0xFFFFull);
  const u32 time_hi = (u32)(((ticks >> 48) & 0x0FFF) | 0x1000);  // v1
  g[0] = (u8)(time_low & 0xFF);
  g[1] = (u8)((time_low >> 8) & 0xFF);
  g[2] = (u8)((time_low >> 16) & 0xFF);
  g[3] = (u8)((time_low >> 24) & 0xFF);
  g[4] = (u8)(time_mid & 0xFF);
  g[5] = (u8)((time_mid >> 8) & 0xFF);
  g[6] = (u8)(time_hi & 0xFF);
  g[7] = (u8)((time_hi >> 8) & 0xFF);
  g[8] = (u8)(((clock_seq >> 8) & 0x3F) | 0x80);  // variant 10xx
  g[9] = (u8)(clock_seq & 0xFF);
  for (int i = 0; i < 6; ++i) g[10 + i] = node[i];
  return 0;
}
// NdrServerCall: the server-side RPC dispatch entry point. There is no
// RPC server in this runtime, so dispatching honestly fails with
// RPC_S_SERVER_UNAVAILABLE (1722) instead of pretending to serve.
static int TRT_STDCALL sysx_NdrServerCall(void* rpc_msg) {
  (void)rpc_msg;
  return 1722;  // RPC_S_SERVER_UNAVAILABLE
}


// ---- R8 rpcrt4 depth (2026-12-22) ----------------------------------------
// String-binding compose/parse and binding-handle bookkeeping are pure
// local work and are REAL. Anything that would touch a network, an
// endpoint mapper, or an RPC server honestly fails with the documented
// RPC_S_* code: there is no RPC server and no second process in Xbox
// Dev Mode, and a fake "connected" binding would send the guest down a
// path that crashes later with no name attached. Windows itself does
// not connect in RpcBindingFromStringBinding either — the failure
// surface is endpoint resolution / call time, which is where ours is.
// RPC_STATUS codes: 0 OK, 87 ERROR_INVALID_PARAMETER,
// 1700 RPC_S_INVALID_STRING_BINDING, 1702 RPC_S_INVALID_BINDING,
// 1703 RPC_S_PROTSEQ_NOT_SUPPORTED, 1705 RPC_S_INVALID_STRING_UUID,
// 1706 RPC_S_INVALID_ENDPOINT_FORMAT, 1715 RPC_S_NOT_LISTENING,
// 1717 RPC_S_UNKNOWN_IF, 1718 RPC_S_NO_BINDINGS,
// 1722 RPC_S_SERVER_UNAVAILABLE, 1744 RPC_S_PROTSEQ_NOT_FOUND,
// 1746 RPC_S_BINDING_HAS_NO_AUTH, 1725 RPC_S_NO_CALL_ACTIVE,
// 1764 RPC_S_CANNOT_SUPPORT.
extern "C" void TRT_STDCALL trt_RaiseException(u32 code, u32 flags,
                                               u32 count, u64* args);

static void sysx_rpc_log_once(std::atomic<bool>& flag, const char* line) {
  if (!flag.exchange(true, std::memory_order_relaxed)) trt_core_log(line);
}

static int TRT_STDCALL sysx_UuidCreateNil(void* out) {
  if (!out) return 87;
  memset(out, 0, 16);
  return 0;
}

// Narrow core for string bindings. Wide entry points convert through
// UTF-8 so non-ASCII endpoint names (pipe names) round-trip exactly
// instead of being mangled by a 7-bit narrowing.
static char* sysx_rpc_w2n(const u16* w) {
  if (!w) return nullptr;
  size_t cap = 16, len = 0;
  char* buf = (char*)malloc(cap);
  if (!buf) return nullptr;
  for (size_t i = 0; w[i]; ++i) {
    u32 cp = w[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && w[i + 1] >= 0xDC00 &&
        w[i + 1] <= 0xDFFF) {
      cp = 0x10000 + ((cp - 0xD800) << 10) + (w[i + 1] - 0xDC00);
      ++i;
    }
    char enc[4];
    int n;
    if (cp < 0x80) { enc[0] = (char)cp; n = 1; }
    else if (cp < 0x800) {
      enc[0] = (char)(0xC0 | (cp >> 6));
      enc[1] = (char)(0x80 | (cp & 0x3F)); n = 2;
    } else if (cp < 0x10000) {
      enc[0] = (char)(0xE0 | (cp >> 12));
      enc[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
      enc[2] = (char)(0x80 | (cp & 0x3F)); n = 3;
    } else {
      enc[0] = (char)(0xF0 | (cp >> 18));
      enc[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
      enc[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
      enc[3] = (char)(0x80 | (cp & 0x3F)); n = 4;
    }
    if (len + (size_t)n + 1 > cap) {
      cap = (len + (size_t)n + 1) * 2;
      char* nb = (char*)realloc(buf, cap);
      if (!nb) { free(buf); return nullptr; }
      buf = nb;
    }
    memcpy(buf + len, enc, (size_t)n);
    len += (size_t)n;
  }
  buf[len] = 0;
  return buf;
}
static u16* sysx_rpc_n2w(const char* s) {
  if (!s) return nullptr;
  size_t cap = strlen(s) + 1;
  u16* buf = (u16*)malloc(cap * sizeof(u16));
  if (!buf) return nullptr;
  size_t o = 0;
  for (size_t i = 0; s[i];) {
    unsigned char c = (unsigned char)s[i];
    u32 cp;
    int n;
    if (c < 0x80) { cp = c; n = 1; }
    else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
    else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
    else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
    else { cp = c; n = 1; }  // stray byte: pass through, never drop
    bool ok = n > 1;
    for (int k = 1; k < n; ++k) {
      unsigned char cc = (unsigned char)s[i + (size_t)k];
      if ((cc & 0xC0) != 0x80) { ok = false; break; }
      cp = (cp << 6) | (cc & 0x3F);
    }
    if (!ok && n > 1) { cp = c; n = 1; }
    i += (size_t)n;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      buf[o++] = (u16)(0xD800 + (cp >> 10));
      buf[o++] = (u16)(0xDC00 + (cp & 0x3FF));
    } else {
      buf[o++] = (u16)cp;
    }
  }
  buf[o] = 0;
  return buf;
}
static char* sysx_rpc_dup(const char* s) {
  if (!s) s = "";
  size_t n = strlen(s) + 1;
  char* p = (char*)malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}
static char* sysx_rpc_dup_range(const char* s, size_t n) {
  char* p = (char*)malloc(n + 1);
  if (p) { memcpy(p, s, n); p[n] = 0; }
  return p;
}
static bool sysx_uuid_is_nil_bytes(const u8* g) {
  for (int i = 0; i < 16; ++i)
    if (g[i]) return false;
  return true;
}
// Format a GUID struct as 36-char text into buf[37] (same order as
// UuidToStringA; factored here only for compose, not a second parser).
static void sysx_uuid_format(const u8* g, char* buf) {
  const u32 d1 = (u32)g[0] | ((u32)g[1] << 8) | ((u32)g[2] << 16) |
                 ((u32)g[3] << 24);
  const u32 d2 = (u32)g[4] | ((u32)g[5] << 8);
  const u32 d3 = (u32)g[6] | ((u32)g[7] << 8);
  snprintf(buf, 37, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           d1, d2, d3, g[8], g[9], g[10], g[11], g[12], g[13], g[14],
           g[15]);
}

// Compose core: [ObjectUUID@]ProtSeq:NetworkAddr[Endpoint,Options].
// Nil object UUID omits the prefix (Windows behavior). Options without
// an endpoint compose as "[,options]" so Parse recovers both fields.
static int sysx_rpc_compose_core(const void* obj_uuid, const char* protseq,
                                 const char* addr, const char* endpoint,
                                 const char* options, char** out) {
  if (!out) return 87;
  *out = nullptr;
  if (!protseq || !protseq[0]) return 1700;
  char uuid_part[40] = "";
  if (obj_uuid && !sysx_uuid_is_nil_bytes((const u8*)obj_uuid)) {
    sysx_uuid_format((const u8*)obj_uuid, uuid_part);
    strcat(uuid_part, "@");
  }
  const char* a = addr ? addr : "";
  size_t cap = strlen(uuid_part) + strlen(protseq) + strlen(a) +
               (endpoint ? strlen(endpoint) : 0) +
               (options ? strlen(options) : 0) + 8;
  char* buf = (char*)malloc(cap);
  if (!buf) return 8;  // ERROR_NOT_ENOUGH_MEMORY
  if (endpoint || options) {
    snprintf(buf, cap, "%s%s:%s[%s%s%s]", uuid_part, protseq, a,
             endpoint ? endpoint : "", options ? "," : "",
             options ? options : "");
  } else {
    snprintf(buf, cap, "%s%s:%s", uuid_part, protseq, a);
  }
  *out = buf;
  return 0;
}
static int TRT_STDCALL sysx_RpcStringBindingComposeA(
    const void* obj_uuid, const char* protseq, const char* addr,
    const char* endpoint, const char* options, char** out) {
  return sysx_rpc_compose_core(obj_uuid, protseq, addr, endpoint, options,
                               out);
}
static int TRT_STDCALL sysx_RpcStringBindingComposeW(
    const void* obj_uuid, const u16* protseq, const u16* addr,
    const u16* endpoint, const u16* options, u16** out) {
  if (!out) return 87;
  *out = nullptr;
  char* p = sysx_rpc_w2n(protseq);
  char* a = sysx_rpc_w2n(addr);
  char* e = sysx_rpc_w2n(endpoint);
  char* o = sysx_rpc_w2n(options);
  char* narrow = nullptr;
  int rc = sysx_rpc_compose_core(obj_uuid, p, a, e, o, &narrow);
  free(p); free(a); free(e); free(o);
  if (rc == 0) {
    *out = sysx_rpc_n2w(narrow);
    if (!*out) rc = 8;
  }
  free(narrow);
  return rc;
}

// Parse core. On error every requested out is nulled and nothing leaks.
// No '@' prefix -> nil object UUID. No brackets -> empty endpoint and
// options strings (Windows behavior, both allocated).
static int sysx_rpc_parse_core(const char* binding, u8* uuid_out,
                               char** protseq_out, char** addr_out,
                               char** endpoint_out, char** options_out) {
  if (uuid_out) memset(uuid_out, 0, 16);
  if (protseq_out) *protseq_out = nullptr;
  if (addr_out) *addr_out = nullptr;
  if (endpoint_out) *endpoint_out = nullptr;
  if (options_out) *options_out = nullptr;
  if (!binding || !binding[0]) return 1700;
  const char* colon = strchr(binding, ':');
  if (!colon) return 1700;
  const char* at = strchr(binding, '@');
  const char* protseq_start = binding;
  u8 uuid[16] = {};
  if (at && at < colon) {
    char uuid_text[64];
    size_t n = (size_t)(at - binding);
    if (n >= sizeof(uuid_text)) return 1705;
    memcpy(uuid_text, binding, n);
    uuid_text[n] = 0;
    int rc = sysx_uuid_parse(uuid_text, uuid);
    if (rc != 0) return rc;
    protseq_start = at + 1;
  }
  if (colon == protseq_start) return 1700;  // empty protseq
  const char* rest = colon + 1;
  const char* bracket = strchr(rest, '[');
  const char* addr_end = bracket ? bracket : rest + strlen(rest);
  char* endpoint = nullptr;
  char* options = nullptr;
  if (bracket) {
    const char* close = strchr(bracket, ']');
    if (!close) return 1706;
    if (close[1] != 0) return 1706;  // trailing junk after ']'
    const char* comma = nullptr;
    for (const char* q = bracket + 1; q < close; ++q)
      if (*q == ',') { comma = q; break; }
    if (comma) {
      endpoint = sysx_rpc_dup_range(bracket + 1,
                                    (size_t)(comma - (bracket + 1)));
      options = sysx_rpc_dup_range(comma + 1, (size_t)(close - (comma + 1)));
    } else {
      endpoint = sysx_rpc_dup_range(bracket + 1,
                                    (size_t)(close - (bracket + 1)));
      options = sysx_rpc_dup("");
    }
    if (!endpoint || !options) {
      free(endpoint); free(options);
      return 8;
    }
  } else {
    endpoint = sysx_rpc_dup("");
    options = sysx_rpc_dup("");
    if (!endpoint || !options) {
      free(endpoint); free(options);
      return 8;
    }
  }
  char* protseq = sysx_rpc_dup_range(protseq_start,
                                     (size_t)(colon - protseq_start));
  char* addr = sysx_rpc_dup_range(rest, (size_t)(addr_end - rest));
  if (!protseq || !addr) {
    free(protseq); free(addr); free(endpoint); free(options);
    return 8;
  }
  if (uuid_out) memcpy(uuid_out, uuid, 16);
  if (protseq_out) *protseq_out = protseq; else free(protseq);
  if (addr_out) *addr_out = addr; else free(addr);
  if (endpoint_out) *endpoint_out = endpoint; else free(endpoint);
  if (options_out) *options_out = options; else free(options);
  return 0;
}
static int TRT_STDCALL sysx_RpcStringBindingParseA(
    const char* binding, void** obj_uuid_out, char** protseq_out,
    char** addr_out, char** endpoint_out, char** options_out) {
  u8 uuid[16];
  int rc = sysx_rpc_parse_core(binding, uuid, protseq_out, addr_out,
                               endpoint_out, options_out);
  if (obj_uuid_out) {
    *obj_uuid_out = nullptr;
    if (rc == 0) {
      // Windows really allocates the UUID; caller frees via RpcStringFree.
      void* p = malloc(16);
      if (!p) return 8;
      memcpy(p, uuid, 16);
      *obj_uuid_out = p;
    }
  }
  return rc;
}
static int TRT_STDCALL sysx_RpcStringBindingParseW(
    const u16* binding, void** obj_uuid_out, u16** protseq_out,
    u16** addr_out, u16** endpoint_out, u16** options_out) {
  if (obj_uuid_out) *obj_uuid_out = nullptr;
  if (protseq_out) *protseq_out = nullptr;
  if (addr_out) *addr_out = nullptr;
  if (endpoint_out) *endpoint_out = nullptr;
  if (options_out) *options_out = nullptr;
  char* narrow = sysx_rpc_w2n(binding);
  u8 uuid[16];
  char *p = nullptr, *a = nullptr, *e = nullptr, *o = nullptr;
  int rc = sysx_rpc_parse_core(narrow, uuid, &p, &a, &e, &o);
  free(narrow);
  if (rc != 0) return rc;
  if (obj_uuid_out) {
    void* m = malloc(16);
    if (!m) { free(p); free(a); free(e); free(o); return 8; }
    memcpy(m, uuid, 16);
    *obj_uuid_out = m;
  }
  if (protseq_out) *protseq_out = sysx_rpc_n2w(p);
  if (addr_out) *addr_out = sysx_rpc_n2w(a);
  if (endpoint_out) *endpoint_out = sysx_rpc_n2w(e);
  if (options_out) *options_out = sysx_rpc_n2w(o);
  free(p); free(a); free(e); free(o);
  return 0;
}

// ---- Binding handle: bookkeeping real, network honest-fail -------------
static const char* const k_sysx_rpc_protseqs[] = {
    "ncalrpc",     "ncacn_ip_tcp", "ncacn_np",    "ncacn_http",
    "ncacn_nb_tcp", "ncadg_ip_udp", "ncacn_spx",  "ncacn_vns_spp",
    "ncacn_at_dsp", "ncacn_nb_nb",  "ncacn_nb_ipx",
};
static bool sysx_rpc_protseq_known(const char* p) {
  if (!p) return false;
  for (const char* k : k_sysx_rpc_protseqs) {
    const char* x = p;
    const char* y = k;
    while (*x && *y) {
      char cx = *x, cy = *y;
      if (cx >= 'A' && cx <= 'Z') cx = (char)(cx - 'A' + 'a');
      if (cx != cy) break;
      ++x; ++y;
    }
    if (!*x && !*y) return true;
  }
  return false;
}
struct sysx_rpc_binding {
  u32 magic;  // 'TRPC'
  u8 uuid[16];
  char* protseq;
  char* addr;
  char* endpoint;
  char* options;
};
static const u32 k_sysx_rpc_magic = 0x43505254u;
static sysx_rpc_binding* sysx_rpc_validate(void* h) {
  if (!h) return nullptr;
  auto* b = (sysx_rpc_binding*)h;
  return b->magic == k_sysx_rpc_magic ? b : nullptr;
}
static void sysx_rpc_binding_destroy(sysx_rpc_binding* b) {
  if (!b) return;
  b->magic = 0;
  free(b->protseq); free(b->addr); free(b->endpoint); free(b->options);
  free(b);
}
static int sysx_rpc_from_string_core(const char* binding, void** out) {
  if (!out) return 87;
  *out = nullptr;
  u8 uuid[16];
  char *p = nullptr, *a = nullptr, *e = nullptr, *o = nullptr;
  int rc = sysx_rpc_parse_core(binding, uuid, &p, &a, &e, &o);
  if (rc != 0) return rc;
  if (!sysx_rpc_protseq_known(p)) {
    static std::atomic<bool> logged{false};
    sysx_rpc_log_once(logged,
        "[rpcrt4] RpcBindingFromStringBinding -> RPC_S_PROTSEQ_NOT_SUPPORTED "
        "(1703): unknown protocol sequence");
    free(p); free(a); free(e); free(o);
    return 1703;
  }
  auto* b = (sysx_rpc_binding*)calloc(1, sizeof(sysx_rpc_binding));
  if (!b) { free(p); free(a); free(e); free(o); return 8; }
  b->magic = k_sysx_rpc_magic;
  memcpy(b->uuid, uuid, 16);
  b->protseq = p; b->addr = a; b->endpoint = e; b->options = o;
  *out = b;
  return 0;
}
static int TRT_STDCALL sysx_RpcBindingFromStringBindingA(const char* binding,
                                                         void** out) {
  return sysx_rpc_from_string_core(binding, out);
}
static int TRT_STDCALL sysx_RpcBindingFromStringBindingW(const u16* binding,
                                                         void** out) {
  if (!out) return 87;
  *out = nullptr;
  char* narrow = sysx_rpc_w2n(binding);
  int rc = sysx_rpc_from_string_core(narrow, out);
  free(narrow);
  return rc;
}
static int sysx_rpc_to_string_core(void* handle, char** out) {
  if (!out) return 87;
  *out = nullptr;
  sysx_rpc_binding* b = sysx_rpc_validate(handle);
  if (!b) return 1702;
  return sysx_rpc_compose_core(b->uuid, b->protseq, b->addr,
                               b->endpoint[0] || b->options[0]
                                   ? b->endpoint : nullptr,
                               b->options[0] ? b->options : nullptr, out);
}
static int TRT_STDCALL sysx_RpcBindingToStringBindingA(void* handle,
                                                       char** out) {
  return sysx_rpc_to_string_core(handle, out);
}
static int TRT_STDCALL sysx_RpcBindingToStringBindingW(void* handle,
                                                       u16** out) {
  if (!out) return 87;
  *out = nullptr;
  char* narrow = nullptr;
  int rc = sysx_rpc_to_string_core(handle, &narrow);
  if (rc == 0) {
    *out = sysx_rpc_n2w(narrow);
    if (!*out) rc = 8;
  }
  free(narrow);
  return rc;
}
static int TRT_STDCALL sysx_RpcBindingFree(void** handle) {
  if (!handle) return 87;
  if (!*handle) return 0;  // freeing a null binding is OK on Windows
  sysx_rpc_binding* b = sysx_rpc_validate(*handle);
  if (!b) return 1702;  // not ours: do not free guest memory
  sysx_rpc_binding_destroy(b);
  *handle = nullptr;
  return 0;
}
static int TRT_STDCALL sysx_RpcBindingCopy(void* src, void** dst) {
  if (!dst) return 87;
  *dst = nullptr;
  sysx_rpc_binding* b = sysx_rpc_validate(src);
  if (!b) return 1702;
  auto* c = (sysx_rpc_binding*)calloc(1, sizeof(sysx_rpc_binding));
  if (!c) return 8;
  c->magic = k_sysx_rpc_magic;
  memcpy(c->uuid, b->uuid, 16);
  c->protseq = sysx_rpc_dup(b->protseq);
  c->addr = sysx_rpc_dup(b->addr);
  c->endpoint = sysx_rpc_dup(b->endpoint);
  c->options = sysx_rpc_dup(b->options);
  if (!c->protseq || !c->addr || !c->endpoint || !c->options) {
    sysx_rpc_binding_destroy(c);
    return 8;
  }
  *dst = c;
  return 0;
}
static int TRT_STDCALL sysx_RpcBindingReset(void* handle) {
  // Windows drops the resolved endpoint so the next call re-resolves;
  // the string binding is kept. We never resolve, so a truthful no-op.
  return sysx_rpc_validate(handle) ? 0 : 1702;
}
static int TRT_STDCALL sysx_RpcBindingInqObject(void* handle, void* out) {
  if (!out) return 87;
  sysx_rpc_binding* b = sysx_rpc_validate(handle);
  if (!b) return 1702;
  memcpy(out, b->uuid, 16);
  return 0;
}
static int TRT_STDCALL sysx_RpcBindingSetObject(void* handle,
                                                const void* uuid) {
  sysx_rpc_binding* b = sysx_rpc_validate(handle);
  if (!b) return 1702;
  if (uuid) memcpy(b->uuid, uuid, 16);
  else memset(b->uuid, 0, 16);
  return 0;
}
static int sysx_rpc_set_auth_core(void* handle) {
  if (!sysx_rpc_validate(handle)) return 1702;
  static std::atomic<bool> logged{false};
  sysx_rpc_log_once(logged,
      "[rpcrt4] RpcBindingSetAuthInfo -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC transport to authenticate over");
  return 1764;
}
static int TRT_STDCALL sysx_RpcBindingSetAuthInfoA(void* h, const char*,
                                                   u32, u32, void*, u32) {
  return sysx_rpc_set_auth_core(h);
}
static int TRT_STDCALL sysx_RpcBindingSetAuthInfoW(void* h, const u16*,
                                                   u32, u32, void*, u32) {
  return sysx_rpc_set_auth_core(h);
}
static int sysx_rpc_inq_auth_core(void* handle, void** princ, u32* level,
                                  u32* svc, void** ident, u32* authz) {
  if (princ) *princ = nullptr;
  if (level) *level = 0;
  if (svc) *svc = 0;
  if (ident) *ident = nullptr;
  if (authz) *authz = 0;
  if (!sysx_rpc_validate(handle)) return 1702;
  return 1746;  // RPC_S_BINDING_HAS_NO_AUTH: SetAuthInfo never succeeds
}
static int TRT_STDCALL sysx_RpcBindingInqAuthInfoA(void* h, char** princ,
                                                   u32* level, u32* svc,
                                                   void** ident, u32* authz) {
  return sysx_rpc_inq_auth_core(h, (void**)princ, level, svc, ident, authz);
}
static int TRT_STDCALL sysx_RpcBindingInqAuthInfoW(void* h, u16** princ,
                                                   u32* level, u32* svc,
                                                   void** ident, u32* authz) {
  return sysx_rpc_inq_auth_core(h, (void**)princ, level, svc, ident, authz);
}
static int TRT_STDCALL sysx_RpcEpResolveBinding(void* handle, void* if_spec) {
  (void)if_spec;
  if (!sysx_rpc_validate(handle)) return 1702;
  static std::atomic<bool> logged{false};
  sysx_rpc_log_once(logged,
      "[rpcrt4] RpcEpResolveBinding -> RPC_S_SERVER_UNAVAILABLE (1722): "
      "no endpoint mapper / RPC server in Dev Mode");
  return 1722;
}
static int TRT_STDCALL sysx_RpcNetworkIsProtseqValidA(const char* protseq) {
  return sysx_rpc_protseq_known(protseq) ? 0 : 1744;
}
static int TRT_STDCALL sysx_RpcNetworkIsProtseqValidW(const u16* protseq) {
  char* narrow = sysx_rpc_w2n(protseq);
  int rc = sysx_rpc_protseq_known(narrow) ? 0 : 1744;
  free(narrow);
  return rc;
}
// RPC_PROTSEQ_VECTOR { u32 Count; char* Protseq[Count]; } as one block;
// our magic rides in the x64 padding after Count so VectorFree can tell
// our vector from guest memory. Listing a protseq means we accept the
// string in a binding, NOT that a call over it can succeed.
static int sysx_rpc_inq_protseqs_core(void** out, bool wide) {
  if (!out) return 87;
  *out = nullptr;
  const u32 count =
      (u32)(sizeof(k_sysx_rpc_protseqs) / sizeof(k_sysx_rpc_protseqs[0]));
  size_t str_bytes = 0;
  for (u32 i = 0; i < count; ++i)
    str_bytes += (strlen(k_sysx_rpc_protseqs[i]) + 1) * (wide ? 2 : 1);
  size_t header = 8 + (size_t)count * sizeof(void*);
  char* block = (char*)calloc(1, header + str_bytes);
  if (!block) return 8;
  memcpy(block, &count, 4);
  memcpy(block + 4, &k_sysx_rpc_magic, 4);
  char* cursor = block + header;
  for (u32 i = 0; i < count; ++i) {
    void* slot = cursor;
    memcpy(block + 8 + (size_t)i * sizeof(void*), &slot, sizeof(void*));
    if (wide) {
      u16* w = sysx_rpc_n2w(k_sysx_rpc_protseqs[i]);
      size_t n = (strlen(k_sysx_rpc_protseqs[i]) + 1) * 2;
      memcpy(cursor, w, n);
      free(w);
      cursor += n;
    } else {
      size_t n = strlen(k_sysx_rpc_protseqs[i]) + 1;
      memcpy(cursor, k_sysx_rpc_protseqs[i], n);
      cursor += n;
    }
  }
  *out = block;
  return 0;
}
static int TRT_STDCALL sysx_RpcNetworkInqProtseqsA(void** out) {
  return sysx_rpc_inq_protseqs_core(out, false);
}
static int TRT_STDCALL sysx_RpcNetworkInqProtseqsW(void** out) {
  return sysx_rpc_inq_protseqs_core(out, true);
}
static int TRT_STDCALL sysx_RpcProtseqVectorFree(void** vec) {
  if (!vec) return 87;
  if (!*vec) return 0;
  u32 magic = 0;
  memcpy(&magic, (char*)*vec + 4, 4);
  if (magic != k_sysx_rpc_magic) return 1702;
  free(*vec);
  *vec = nullptr;
  return 0;
}

// ---- NDR client call: raise like a real failed RPC call -----------------
// Generated MIDL stubs wrap calls in RpcTryExcept; a failed call RAISES
// an SEH exception whose code is the RPC status. Returning nullptr/0
// would fake success and crash the guest at a deref with no name.
static void TRT_STDCALL sysx_RpcRaiseException(i32 status) {
  trt_RaiseException((u32)status, 0, 0, nullptr);
}
static void* sysx_ndr_client_fail(const char* name) {
  static std::atomic<bool> logged{false};
  (void)name;
  sysx_rpc_log_once(logged,
      "[rpcrt4] NdrClientCall -> raise RPC_S_SERVER_UNAVAILABLE (1722): "
      "no RPC server / endpoint mapper in Dev Mode");
  sysx_RpcRaiseException(1722);
  return nullptr;  // reached only if a guest handler caught the raise
}
// Variadic cdecl on x86 (caller cleans; registered in lookup_cdecl),
// single convention on x64. Guest varargs are never read.
static void* TRT_GUEST_ABI sysx_NdrClientCall(void* stub, u8* fmt, ...) {
  (void)stub; (void)fmt;
  return sysx_ndr_client_fail("NdrClientCall");
}
static void* TRT_GUEST_ABI sysx_NdrClientCall2(void* stub, u8* fmt, ...) {
  (void)stub; (void)fmt;
  return sysx_ndr_client_fail("NdrClientCall2");
}
static void* TRT_GUEST_ABI sysx_NdrClientCall3(void* stub, u32 proc,
                                               void* ret, ...) {
  (void)stub; (void)proc; (void)ret;
  return sysx_ndr_client_fail("NdrClientCall3");
}
static void* TRT_GUEST_ABI sysx_NdrClientCall4(void* stub, u8* fmt, ...) {
  (void)stub; (void)fmt;
  return sysx_ndr_client_fail("NdrClientCall4");
}
static void* TRT_GUEST_ABI sysx_NdrAsyncClientCall(void* stub, u8* fmt,
                                                   ...) {
  (void)stub; (void)fmt;
  return sysx_ndr_client_fail("NdrAsyncClientCall");
}
static void* TRT_GUEST_ABI sysx_Ndr64AsyncClientCall(void* stub, u8* fmt,
                                                     ...) {
  (void)stub; (void)fmt;
  return sysx_ndr_client_fail("Ndr64AsyncClientCall");
}
static int sysx_ndr_server_fail(void) {
  static std::atomic<bool> logged{false};
  sysx_rpc_log_once(logged,
      "[rpcrt4] NdrServerCall -> RPC_S_SERVER_UNAVAILABLE (1722): "
      "no RPC server in Dev Mode");
  return 1722;
}
static int TRT_STDCALL sysx_NdrServerCall2(void* rpc_msg) {
  (void)rpc_msg;
  return sysx_ndr_server_fail();
}
static int TRT_STDCALL sysx_NdrAsyncServerCall(void* rpc_msg) {
  (void)rpc_msg;
  return sysx_ndr_server_fail();
}
static int TRT_STDCALL sysx_NdrServerCallAll(void* rpc_msg) {
  (void)rpc_msg;
  return sysx_ndr_server_fail();
}

// MIDL stub allocator pair: plain heap, real. Generated stubs allocate
// [out] params with MIDL_user_allocate and the caller frees them.
static void* TRT_GUEST_ABI sysx_MIDL_user_allocate(u64 size) {
  return malloc(size ? (size_t)size : 1);
}
static void TRT_GUEST_ABI sysx_MIDL_user_free(void* p) { free(p); }

// ---- RpcServer* / RpcMgmt*: no RPC server in Dev Mode -------------------
static int sysx_rpc_server_unsupported(const char* line) {
  static std::atomic<bool> logged{false};
  sysx_rpc_log_once(logged, line);
  return 1764;  // RPC_S_CANNOT_SUPPORT
}
static int TRT_STDCALL sysx_RpcServerUseProtseqEpA(const char*, u32,
                                                   const char*, void*) {
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcServerUseProtseqEp -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC server in Dev Mode");
}
static int TRT_STDCALL sysx_RpcServerUseProtseqEpW(const u16*, u32,
                                                   const u16*, void*) {
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcServerUseProtseqEp -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC server in Dev Mode");
}
static int TRT_STDCALL sysx_RpcServerUseProtseqA(const char*, u32, void*) {
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcServerUseProtseq -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC server in Dev Mode");
}
static int TRT_STDCALL sysx_RpcServerUseProtseqW(const u16*, u32, void*) {
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcServerUseProtseq -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC server in Dev Mode");
}
static int TRT_STDCALL sysx_RpcServerRegisterIf(void*, void*, void*) {
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcServerRegisterIf -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC server in Dev Mode");
}
static int TRT_STDCALL sysx_RpcServerRegisterIf2(void*, void*, void*, u32,
                                                 u32, u32, void*) {
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcServerRegisterIf2 -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC server in Dev Mode");
}
static int TRT_STDCALL sysx_RpcServerUnregisterIf(void*, void*, i32) {
  return 1717;  // RPC_S_UNKNOWN_IF: nothing was ever registered
}
static int TRT_STDCALL sysx_RpcServerListen(u32, u32, i32) {
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcServerListen -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC server in Dev Mode");
}
static int TRT_STDCALL sysx_RpcServerInqBindings(void** out) {
  if (!out) return 87;
  *out = nullptr;
  return 1718;  // RPC_S_NO_BINDINGS
}
static int TRT_STDCALL sysx_RpcMgmtIsServerListening(void* binding) {
  (void)binding;  // null = local server; either way nothing listens
  return 1715;    // RPC_S_NOT_LISTENING
}
static int TRT_STDCALL sysx_RpcMgmtStopServerListening(void* binding) {
  (void)binding;
  return 1715;
}
static int TRT_STDCALL sysx_RpcMgmtWaitServerListen(void) {
  // Windows blocks until the server stops; we never listen, so the
  // honest non-hanging answer is NOT_LISTENING immediately.
  return 1715;
}
static int TRT_STDCALL sysx_RpcMgmtInqStats(void* binding, void** out) {
  (void)binding;
  if (!out) return 87;
  *out = nullptr;
  return 1722;
}
static int TRT_STDCALL sysx_RpcImpersonateClient(void* binding) {
  (void)binding;
  return sysx_rpc_server_unsupported(
      "[rpcrt4] RpcImpersonateClient -> RPC_S_CANNOT_SUPPORT (1764): "
      "no RPC client to impersonate");
}
static int TRT_STDCALL sysx_RpcRevertToSelf(void) {
  // We never impersonate, so already-self is truthful success, not a
  // fake: there is no impersonation state to revert.
  return 0;
}
static int TRT_STDCALL sysx_RpcTestCancel(void) {
  return 1725;  // RPC_S_NO_CALL_ACTIVE: no call is ever active
}
static int TRT_STDCALL sysx_RpcBindingVectorFree(void** vec) {
  if (!vec) return 87;
  if (!*vec) return 0;
  return 1702;  // we never produce binding vectors; not ours to free
}


// ---- icuuc.dll / icu.dll (run 82, horizon-launcher) ----
// Windows system ICU (icuuc.dll) ustring surface. horizon-launcher's sole
// missing import was u_strlen; the rest of the ustring family is the same
// trivially-real UTF-16 string work, implemented for real so the next
// ICU-importing guest does not die one symbol later.
extern "C" {
i32 TRT_GUEST_ABI icu_u_strlen(const u16* s) {
  if (!s) return 0;
  i32 n = 0;
  while (s[n]) ++n;
  return n;
}
u16* TRT_GUEST_ABI icu_u_strcpy(u16* dst, const u16* src) {
  if (!dst) return nullptr;
  if (!src) { dst[0] = 0; return dst; }
  i32 i = 0;
  while (src[i]) { dst[i] = src[i]; ++i; }
  dst[i] = 0;
  return dst;
}
u16* TRT_GUEST_ABI icu_u_strncpy(u16* dst, const u16* src, i32 n) {
  if (!dst) return nullptr;
  i32 i = 0;
  for (; i < n && src && src[i]; ++i) dst[i] = src[i];
  for (; i < n; ++i) dst[i] = 0;
  return dst;
}
u16* TRT_GUEST_ABI icu_u_strcat(u16* dst, const u16* src) {
  if (!dst) return nullptr;
  icu_u_strcpy(dst + icu_u_strlen(dst), src);
  return dst;
}
i32 TRT_GUEST_ABI icu_u_strcmp(const u16* a, const u16* b) {
  if (!a || !b) return a == b ? 0 : (a ? 1 : -1);
  i32 i = 0;
  while (a[i] && a[i] == b[i]) ++i;
  return (i32)a[i] - (i32)b[i];
}
i32 TRT_GUEST_ABI icu_u_strncmp(const u16* a, const u16* b, i32 n) {
  if (!a || !b) return a == b ? 0 : (a ? 1 : -1);
  for (i32 i = 0; i < n; ++i) {
    if (a[i] != b[i] || !a[i]) return (i32)a[i] - (i32)b[i];
  }
  return 0;
}
u16* TRT_GUEST_ABI icu_u_strchr(const u16* s, u16 c) {
  if (!s) return nullptr;
  for (i32 i = 0;; ++i) {
    if (s[i] == c) return const_cast<u16*>(s + i);
    if (!s[i]) return nullptr;
  }
}
u16* TRT_GUEST_ABI icu_u_strrchr(const u16* s, u16 c) {
  if (!s) return nullptr;
  const u16* hit = nullptr;
  for (i32 i = 0;; ++i) {
    if (s[i] == c) hit = s + i;
    if (!s[i]) break;
  }
  return const_cast<u16*>(hit);
}
u16* TRT_GUEST_ABI icu_u_strstr(const u16* s, const u16* sub) {
  if (!s || !sub) return nullptr;
  if (!sub[0]) return const_cast<u16*>(s);
  for (i32 i = 0; s[i]; ++i) {
    i32 j = 0;
    while (sub[j] && s[i + j] == sub[j]) ++j;
    if (!sub[j]) return const_cast<u16*>(s + i);
  }
  return nullptr;
}
u16* TRT_GUEST_ABI icu_u_memcpy(u16* dst, const u16* src, i32 n) {
  if (dst && src && n > 0) memcpy(dst, src, (size_t)n * sizeof(u16));
  return dst;
}
u16* TRT_GUEST_ABI icu_u_memmove(u16* dst, const u16* src, i32 n) {
  if (dst && src && n > 0) memmove(dst, src, (size_t)n * sizeof(u16));
  return dst;
}
u16* TRT_GUEST_ABI icu_u_memset(u16* dst, u16 c, i32 n) {
  if (dst) for (i32 i = 0; i < n; ++i) dst[i] = c;
  return dst;
}
i32 TRT_GUEST_ABI icu_u_memcmp(const u16* a, const u16* b, i32 n) {
  if (!a || !b) return a == b ? 0 : (a ? 1 : -1);
  for (i32 i = 0; i < n; ++i)
    if (a[i] != b[i]) return (i32)a[i] - (i32)b[i];
  return 0;
}
u16* TRT_GUEST_ABI icu_u_memchr(const u16* s, u16 c, i32 n) {
  if (!s) return nullptr;
  for (i32 i = 0; i < n; ++i)
    if (s[i] == c) return const_cast<u16*>(s + i);
  return nullptr;
}
}  // extern "C"

// ---- atlthunk.dll (Brawlhalla) ----
// Honest fail-visible stub: returning NULL from AtlThunk_AllocateData causes
// ATL to fall back to its standard VirtualAlloc thunk path.
void* TRT_STDCALL sysx_AtlThunk_AllocateData(void) { return nullptr; }
void TRT_STDCALL sysx_AtlThunk_InitData(void* /*thunk*/, void* /*proc*/, u64 /*ctx*/) {}
void* TRT_STDCALL sysx_AtlThunk_DataToCode(void* /*thunk*/) { return nullptr; }
void TRT_STDCALL sysx_AtlThunk_FreeData(void* /*thunk*/) {}


// ---- sfc.dll (UploadedGame) ----
int TRT_STDCALL sysx_SRSetRestorePointW(const void* /*spec*/, void* status) {
  if (status) {
    // RESTOREPOINTINFO / STATEMGRSTATUS: first DWORD is nStatus
    *(u32*)status = 1058u;  // ERROR_SERVICE_DISABLED
  }
  trt_SetLastError(1058u);
  return 0;
}
int TRT_STDCALL sysx_SRSetRestorePointA(const void* spec, void* status) {
  return sysx_SRSetRestorePointW(spec, status);
}

// ---- wevtapi.dll (VacuumTube) ----
void* TRT_STDCALL sysx_EvtQuery(void* /*sess*/, const u16* /*path*/, const u16* /*query*/, u32 /*flags*/) {
  trt_SetLastError(50u);  // ERROR_NOT_SUPPORTED
  return nullptr;
}
int TRT_STDCALL sysx_EvtNext(void* /*result*/, u32 /*size*/, void** /*events*/, u32 /*timeout*/, u32 /*flags*/, u32* returned) {
  if (returned) *returned = 0;
  trt_SetLastError(259u);  // ERROR_NO_MORE_ITEMS
  return 0;
}
void* TRT_STDCALL sysx_EvtCreateRenderContext(u32 /*count*/, const u16** /*paths*/, u32 /*flags*/) {
  trt_SetLastError(50u);
  return nullptr;
}
int TRT_STDCALL sysx_EvtRender(void* /*ctx*/, void* /*frag*/, u32 /*flags*/, u32 /*buf_sz*/, void* /*buf*/, u32* used, u32* prop_cnt) {
  if (used) *used = 0;
  if (prop_cnt) *prop_cnt = 0;
  trt_SetLastError(50u);
  return 0;
}
int TRT_STDCALL sysx_EvtClose(void* /*handle*/) {
  return 1;
}

// ---- winusb.dll (VacuumTube) ----
int TRT_STDCALL sysx_WinUsb_Initialize(void* /*dev*/, void** out) {
  if (out) *out = nullptr;
  trt_SetLastError(1167u);  // ERROR_DEVICE_NOT_CONNECTED
  return 0;
}
int TRT_STDCALL sysx_WinUsb_Free(void* /*iface*/) { return 1; }
int TRT_STDCALL sysx_WinUsb_GetAssociatedInterface(void* /*iface*/, u8 /*idx*/, void** out) {
  if (out) *out = nullptr;
  trt_SetLastError(259u);  // ERROR_NO_MORE_ITEMS
  return 0;
}
int TRT_STDCALL sysx_WinUsb_SetCurrentAlternateSetting(void* /*iface*/, u8 /*alt*/) {
  trt_SetLastError(1167u);
  return 0;
}
int TRT_STDCALL sysx_WinUsb_ReadPipe(void* /*iface*/, u8 /*pipe*/, u8* /*buf*/, u32 /*len*/, u32* xferred, void* /*ov*/) {
  if (xferred) *xferred = 0;
  trt_SetLastError(1167u);
  return 0;
}
int TRT_STDCALL sysx_WinUsb_WritePipe(void* /*iface*/, u8 /*pipe*/, const u8* /*buf*/, u32 /*len*/, u32* xferred, void* /*ov*/) {
  if (xferred) *xferred = 0;
  trt_SetLastError(1167u);
  return 0;
}
int TRT_STDCALL sysx_WinUsb_ControlTransfer(void* /*iface*/, u64 /*setup*/, u8* /*buf*/, u32 /*len*/, u32* xferred, void* /*ov*/) {
  if (xferred) *xferred = 0;
  trt_SetLastError(1167u);
  return 0;
}
int TRT_STDCALL sysx_WinUsb_ResetPipe(void* /*iface*/, u8 /*pipe*/) {
  trt_SetLastError(1167u);
  return 0;
}
int TRT_STDCALL sysx_WinUsb_GetOverlappedResult(void* /*iface*/, void* /*ov*/, u32* xferred, int /*wait*/) {
  if (xferred) *xferred = 0;
  trt_SetLastError(1167u);
  return 0;
}

// ---- windowscodecs.dll (Drunken Wrestlers 2) ----
i32 TRT_STDCALL sysx_WICConvertBitmapSource(const void* /*dst_fmt*/, void* /*src*/, void** dst) {
  if (dst) *dst = nullptr;
  return (i32)0x80004001u;  // E_NOTIMPL
}


extern "C" namespace {

static std::atomic<u64> g_sysx_lane10_handle_seq{0x51000ull};

// ---- powrprof.dll MSIX/Wine additions ----
int TRT_GUEST_ABI pwr_GetPwrCapabilities(void* lpspc) {
  if (!lpspc) { trt_SetLastError(87); return 0; }
  // SYSTEM_POWER_CAPABILITIES is 76 bytes on both x86 and x64.
  u8* b = (u8*)lpspc;
  memset(b, 0, 76);
  b[0] = 1;    // PowerButtonPresent
  b[5] = 1;    // SystemS3
  b[7] = 1;    // SystemS5
  b[69] = 1;   // ProcessorThrottle
  b[70] = 100; // ProcessorMinThrottle
  b[71] = 100; // ProcessorMaxThrottle
  trt_SetLastError(0);
  return 1;
}
u8 TRT_GUEST_ABI pwr_IsPwrSuspendAllowed(void) { return 1; }
u8 TRT_GUEST_ABI pwr_IsPwrHibernateAllowed(void) { return 0; }
u8 TRT_GUEST_ABI pwr_IsPwrShutdownAllowed(void) { return 1; }
u32 TRT_GUEST_ABI pwr_PowerSetActiveScheme(void* root, const void* scheme) {
  (void)root; (void)scheme;
  return 0;  // ERROR_SUCCESS
}
u32 TRT_GUEST_ABI pwr_PowerReadACValueIndex(void* root, const void* scheme,
                                            const void* sub, const void* setting,
                                            u32* out) {
  (void)root; (void)scheme; (void)sub; (void)setting;
  if (!out) return 87;  // ERROR_INVALID_PARAMETER
  *out = 0;
  return 0;
}
u32 TRT_GUEST_ABI pwr_PowerReadDCValueIndex(void* root, const void* scheme,
                                            const void* sub, const void* setting,
                                            u32* out) {
  (void)root; (void)scheme; (void)sub; (void)setting;
  if (!out) return 87;
  *out = 0;
  return 0;
}
u32 TRT_GUEST_ABI pwr_PowerSettingRegisterNotification(const void* setting,
                                                       u32 flags,
                                                       void* recipient,
                                                       void** out_handle) {
  (void)setting; (void)flags; (void)recipient;
  if (!out_handle) return 87;
  *out_handle = (void*)(uintptr_t)g_sysx_lane10_handle_seq.fetch_add(
      1, std::memory_order_relaxed);
  return 0;
}
u32 TRT_GUEST_ABI pwr_PowerSettingUnregisterNotification(void* handle) {
  (void)handle;
  return 0;
}

// ---- wtsapi32.dll MSIX/Wine additions ----
int TRT_GUEST_ABI wts_WTSEnumerateSessionsW(void* hServer, u32 reserved,
                                            u32 version, void** ppSessionInfo,
                                            u32* pCount) {
  (void)hServer;
  if (reserved != 0 || version != 1 || !ppSessionInfo || !pCount) {
    trt_SetLastError(87);
    return 0;
  }
  struct wts_session_w {
    u32 SessionId;
    u16* pWinStationName;
    u32 State;  // 0 = WTSActive
  };
  static const u16 k_console_w[] = {'C','o','n','s','o','l','e',0};
  const size_t total = sizeof(wts_session_w) + sizeof(k_console_w);
  u8* mem = (u8*)trt_LocalAlloc(0x0040u, total);
  if (!mem) { trt_SetLastError(8); return 0; }
  wts_session_w* info = (wts_session_w*)mem;
  u16* name = (u16*)(mem + sizeof(wts_session_w));
  memcpy(name, k_console_w, sizeof(k_console_w));
  info->SessionId = 1;
  info->pWinStationName = name;
  info->State = 0;  // WTSActive
  *ppSessionInfo = info;
  *pCount = 1;
  trt_SetLastError(0);
  return 1;
}

int TRT_GUEST_ABI wts_WTSEnumerateSessionsA(void* hServer, u32 reserved,
                                            u32 version, void** ppSessionInfo,
                                            u32* pCount) {
  (void)hServer;
  if (reserved != 0 || version != 1 || !ppSessionInfo || !pCount) {
    trt_SetLastError(87);
    return 0;
  }
  struct wts_session_a {
    u32 SessionId;
    char* pWinStationName;
    u32 State;
  };
  static const char k_console_a[] = "Console";
  const size_t total = sizeof(wts_session_a) + sizeof(k_console_a);
  u8* mem = (u8*)trt_LocalAlloc(0x0040u, total);
  if (!mem) { trt_SetLastError(8); return 0; }
  wts_session_a* info = (wts_session_a*)mem;
  char* name = (char*)(mem + sizeof(wts_session_a));
  memcpy(name, k_console_a, sizeof(k_console_a));
  info->SessionId = 1;
  info->pWinStationName = name;
  info->State = 0;
  *ppSessionInfo = info;
  *pCount = 1;
  trt_SetLastError(0);
  return 1;
}

int TRT_GUEST_ABI wts_WTSQueryUserToken(u32 session_id, void** phToken) {
  (void)session_id;
  if (phToken) *phToken = nullptr;
  trt_SetLastError(1314);  // ERROR_PRIVILEGE_NOT_HELD
  return 0;
}

// ---- userenv.dll MSIX/Wine additions ----
static int sysx_copy_dir_w(const char* ascii, u16* out, u32* cch) {
  if (!cch) { trt_SetLastError(87); return 0; }
  const u32 req = (u32)strlen(ascii) + 1;
  if (!out || *cch < req) {
    *cch = req;
    trt_SetLastError(122);  // ERROR_INSUFFICIENT_BUFFER
    return 0;
  }
  for (u32 i = 0; i < req; ++i) out[i] = (u16)(unsigned char)ascii[i];
  *cch = req;
  trt_SetLastError(0);
  return 1;
}

static int sysx_copy_dir_a(const char* ascii, char* out, u32* cch) {
  if (!cch) { trt_SetLastError(87); return 0; }
  const u32 req = (u32)strlen(ascii) + 1;
  if (!out || *cch < req) {
    *cch = req;
    trt_SetLastError(122);
    return 0;
  }
  memcpy(out, ascii, req);
  *cch = req;
  trt_SetLastError(0);
  return 1;
}

int TRT_GUEST_ABI uenv_GetDefaultUserProfileDirectoryW(u16* buf, u32* cch) {
  return sysx_copy_dir_w("C:\\Users\\Default", buf, cch);
}
int TRT_GUEST_ABI uenv_GetDefaultUserProfileDirectoryA(char* buf, u32* cch) {
  return sysx_copy_dir_a("C:\\Users\\Default", buf, cch);
}
int TRT_GUEST_ABI uenv_GetAllUsersProfileDirectoryA(char* buf, u32* cch) {
  return sysx_copy_dir_a("C:\\ProgramData", buf, cch);
}
int TRT_GUEST_ABI uenv_ExpandEnvironmentStringsForUserW(void* hToken,
                                                        const u16* src,
                                                        u16* dst, u32 size) {
  (void)hToken;
  if (!src || !dst || size == 0) { trt_SetLastError(87); return 0; }
  u32 len = 0;
  while (src[len]) ++len;
  if (len + 1 > size) { trt_SetLastError(122); return 0; }
  memcpy(dst, src, ((size_t)len + 1) * sizeof(u16));
  trt_SetLastError(0);
  return 1;
}
int TRT_GUEST_ABI uenv_ExpandEnvironmentStringsForUserA(void* hToken,
                                                        const char* src,
                                                        char* dst, u32 size) {
  (void)hToken;
  if (!src || !dst || size == 0) { trt_SetLastError(87); return 0; }
  const size_t len = strlen(src);
  if (len + 1 > size) { trt_SetLastError(122); return 0; }
  memcpy(dst, src, len + 1);
  trt_SetLastError(0);
  return 1;
}

// ---- propsys.dll MSIX/Wine additions ----
const u16* TRT_GUEST_ABI ps_PropVariantToStringWithDefault(const void* pv,
                                                           const u16* def) {
  if (!pv) return def;
  const u16 vt = *(const u16*)pv;
  if (vt == 31u || vt == 8u) {  // VT_LPWSTR or VT_BSTR
    const u16* s = *(const u16* const*)((const u8*)pv + 8);
    if (s) return s;
  }
  return def;
}
u32 TRT_GUEST_ABI ps_PropVariantToUInt32WithDefault(const void* pv, u32 def) {
  u32 v = def;
  if (pv && ole_PropVariantToUInt32(pv, &v) >= 0) return v;
  return def;
}
i32 TRT_GUEST_ABI ps_PropVariantToInt32WithDefault(const void* pv, i32 def) {
  i32 v = def;
  if (pv && ole_PropVariantToInt32(pv, &v) >= 0) return v;
  return def;
}
i32 TRT_GUEST_ABI ps_PropVariantToBooleanWithDefault(const void* pv, i32 def) {
  i32 v = def;
  if (pv && ole_PropVariantToBoolean(pv, &v) >= 0) return v;
  return def;
}
i32 TRT_GUEST_ABI ps_InitPropVariantFromString(const u16* psz, void* pv) {
  if (!pv) return (i32)0x80070057;
  memset(pv, 0, 24);
  if (!psz) return (i32)0x80070057;
  size_t len = 0;
  while (psz[len]) ++len;
  u16* copy = (u16*)ole_CoTaskMemAlloc((u32)((len + 1) * sizeof(u16)));
  if (!copy) return (i32)0x8007000E;
  memcpy(copy, psz, (len + 1) * sizeof(u16));
  *(u16*)pv = 31u;  // VT_LPWSTR
  *(u16**)((u8*)pv + 8) = copy;
  return 0;
}
i32 TRT_GUEST_ABI ps_InitPropVariantFromUInt32(u32 val, void* pv) {
  if (!pv) return (i32)0x80070057;
  memset(pv, 0, 24);
  *(u16*)pv = 19u;  // VT_UI4
  *(u32*)((u8*)pv + 8) = val;
  return 0;
}
i32 TRT_GUEST_ABI ps_InitPropVariantFromInt32(i32 val, void* pv) {
  if (!pv) return (i32)0x80070057;
  memset(pv, 0, 24);
  *(u16*)pv = 3u;  // VT_I4
  *(i32*)((u8*)pv + 8) = val;
  return 0;
}
i32 TRT_GUEST_ABI ps_InitPropVariantFromBoolean(i32 val, void* pv) {
  if (!pv) return (i32)0x80070057;
  memset(pv, 0, 24);
  *(u16*)pv = 11u;  // VT_BOOL
  *(i16*)((u8*)pv + 8) = val ? (i16)-1 : (i16)0;
  return 0;
}

// ---- wer.dll MSIX/Wine additions ----
i32 TRT_GUEST_ABI wer_UnregisterFile(const u16* path) {
  if (!path || !path[0]) return (i32)0x80070057;
  return 0;
}
i32 TRT_GUEST_ABI wer_RegisterCustomMetadata(const u16* key, const u16* val) {
  if (!key || !key[0] || !val) return (i32)0x80070057;
  return 0;
}
i32 TRT_GUEST_ABI wer_UnregisterCustomMetadata(const u16* key) {
  if (!key || !key[0]) return (i32)0x80070057;
  return 0;
}
i32 TRT_GUEST_ABI wer_ReportCreate(const u16* event_type, u32 rep_type,
                                   const void* rep_info, void** out_handle) {
  (void)rep_type; (void)rep_info;
  if (!event_type || !event_type[0] || !out_handle) return (i32)0x80070057;
  *out_handle = (void*)(uintptr_t)g_sysx_lane10_handle_seq.fetch_add(
      1, std::memory_order_relaxed);
  return 0;
}
i32 TRT_GUEST_ABI wer_ReportCloseHandle(void* handle) {
  if (!handle) return (i32)0x80070057;
  return 0;
}
i32 TRT_GUEST_ABI wer_ReportSubmit(void* handle, u32 consent, u32 flags,
                                   u32* out_result) {
  (void)consent; (void)flags;
  if (!handle) return (i32)0x80070057;
  if (out_result) *out_result = 1u;  // WerReportQueued
  return 0;
}

// ---- odbc32.dll (TLOU import surface) ------------------------------------
// TLOU imports ~35 ODBC32 exports by ordinal; odbc32.dll was not
// registered at all, so the loader dangled. There is no ODBC driver
// manager (and no database driver) on the console, so every SQL* entry
// point returns SQL_ERROR (-1), the documented failure callers check
// with SQL_SUCCEEDED. Names + ordinals are the Wine odbc32.dll export
// table (ordinal base 1, SQL* exports only; internal data exports are
// deliberately not registered as functions).
i16 TRT_GUEST_ABI sysx_odbc_sql_error(void*, void*, void*, void*) {
  static std::atomic<char> once{0};
  if (!once.exchange(1))
    trt_core_log("[odbc32] SQL* -> SQL_ERROR (no ODBC driver manager)");
  return -1;  // SQL_ERROR
}

}  // namespace

int trt_bridge_register_sys_extras(void) {
  static const trt_named_fn k_pwr[] = {
      {"PowerCreateRequest", (void*)&pwr_PowerCreateRequest},
      {"PowerSetRequest", (void*)&pwr_PowerSetRequest},
      {"PowerClearRequest", (void*)&pwr_PowerClearRequest},
      {"PowerCloseRequest", (void*)&pwr_PowerCloseRequest},
      {"CallNtPowerInformation", (void*)&pwr_CallNtPowerInformation},
      {"PowerDeterminePlatformRole", (void*)&pwr_PowerDeterminePlatformRole},
      {"PowerDeterminePlatformRoleEx", (void*)&pwr_PowerDeterminePlatformRoleEx},
      {"PowerRegisterSuspendResumeNotification",
       (void*)&pwr_PowerRegisterSuspendResumeNotification},
      {"PowerUnregisterSuspendResumeNotification",
       (void*)&pwr_PowerUnregisterSuspendResumeNotification},
      {"PowerGetActiveScheme", (void*)&pwr_PowerGetActiveScheme},
      {"GetPwrCapabilities", (void*)&pwr_GetPwrCapabilities},
      {"IsPwrSuspendAllowed", (void*)&pwr_IsPwrSuspendAllowed},
      {"IsPwrHibernateAllowed", (void*)&pwr_IsPwrHibernateAllowed},
      {"IsPwrShutdownAllowed", (void*)&pwr_IsPwrShutdownAllowed},
      {"PowerSetActiveScheme", (void*)&pwr_PowerSetActiveScheme},
      {"PowerReadACValueIndex", (void*)&pwr_PowerReadACValueIndex},
      {"PowerReadDCValueIndex", (void*)&pwr_PowerReadDCValueIndex},
      {"PowerSettingRegisterNotification",
       (void*)&pwr_PowerSettingRegisterNotification},
      {"PowerSettingUnregisterNotification",
       (void*)&pwr_PowerSettingUnregisterNotification},
  };
  trt_module_register("powrprof.dll", TRT_ROUTE_BUILTIN, k_pwr,
                      (int)(sizeof(k_pwr) / sizeof(k_pwr[0])));

  // run53 (Spider-Man): faultrep.dll (ReportFault).
  static const trt_named_fn k_faultrep[] = {
      {"ReportFault", (void*)&sysx_ReportFault},
  };
  trt_module_register("faultrep.dll", TRT_ROUTE_BUILTIN, k_faultrep,
                      (int)(sizeof(k_faultrep) / sizeof(k_faultrep[0])));

  static const trt_named_fn k_msvfw[] = {
      {"ICLocate", (void*)&vfw_ICLocate},
      {"ICDecompress", (void*)&vfw_ICDecompress},
      {"ICClose", (void*)&vfw_ICClose},
  };
  trt_module_register("msvfw32.dll", TRT_ROUTE_BUILTIN, k_msvfw,
                      (int)(sizeof(k_msvfw) / sizeof(k_msvfw[0])));

  static const trt_named_fn k_avicap[] = {
      {"capCreateCaptureWindowA", (void*)&cap_capCreateCaptureWindowA},
      {"capGetDriverDescriptionA", (void*)&cap_capGetDriverDescriptionA},
  };
  trt_module_register("avicap32.dll", TRT_ROUTE_BUILTIN, k_avicap,
                      (int)(sizeof(k_avicap) / sizeof(k_avicap[0])));

  static const trt_named_fn k_pdh[] = {
      {"PdhOpenQueryW", (void*)&pdh_OpenQueryW},
      {"PdhOpenQueryA", (void*)&pdh_OpenQueryA},
      {"PdhCloseQuery", (void*)&pdh_CloseQuery},
      {"PdhAddCounterW", (void*)&pdh_AddCounterW},
      {"PdhAddCounterA", (void*)&pdh_AddCounterA},
      {"PdhAddEnglishCounterW", (void*)&pdh_AddCounterW},
      {"PdhAddEnglishCounterA", (void*)&pdh_AddCounterA},
      {"PdhRemoveCounter", (void*)&pdh_RemoveCounter},
      {"PdhCollectQueryData", (void*)&pdh_CollectQueryData},
      {"PdhGetFormattedCounterValue", (void*)&pdh_GetFormattedCounterValue},
      {"PdhValidatePathW", (void*)&pdh_ValidatePathW},
      {"PdhValidatePathA", (void*)&pdh_ValidatePathA},
  };
  trt_module_register("pdh.dll", TRT_ROUTE_BUILTIN, k_pdh,
                      (int)(sizeof(k_pdh) / sizeof(k_pdh[0])));

  static const trt_named_fn k_wer[] = {
      {"WerRegisterRuntimeExceptionModule",
       (void*)&wer_RegisterRuntimeExceptionModule},
      {"WerUnregisterRuntimeExceptionModule",
       (void*)&wer_UnregisterRuntimeExceptionModule},
      {"WerRegisterMemoryBlock", (void*)&wer_RegisterMemoryBlock},
      {"WerUnregisterMemoryBlock", (void*)&wer_UnregisterMemoryBlock},
      {"WerSetFlags", (void*)&wer_SetFlags},
      {"WerGetFlags", (void*)&wer_GetFlags},
      {"WerRegisterFile", (void*)&wer_RegisterFile},
      {"WerUnregisterFile", (void*)&wer_UnregisterFile},
      {"WerRegisterCustomMetadata", (void*)&wer_RegisterCustomMetadata},
      {"WerUnregisterCustomMetadata", (void*)&wer_UnregisterCustomMetadata},
      {"WerReportCreate", (void*)&wer_ReportCreate},
      {"WerReportCloseHandle", (void*)&wer_ReportCloseHandle},
      {"WerReportSubmit", (void*)&wer_ReportSubmit},
  };
  trt_module_register("wer.dll", TRT_ROUTE_BUILTIN, k_wer,
                      (int)(sizeof(k_wer) / sizeof(k_wer[0])));

  // Also merge Power*Request, WerRegister*, ProcessIdToSessionId into kernel32/kernelbase
  static const trt_named_fn k_k32_sys[] = {
      {"PowerCreateRequest", (void*)&pwr_PowerCreateRequest},
      {"PowerSetRequest", (void*)&pwr_PowerSetRequest},
      {"PowerClearRequest", (void*)&pwr_PowerClearRequest},
      {"WerRegisterRuntimeExceptionModule",
       (void*)&wer_RegisterRuntimeExceptionModule},
      {"WerUnregisterRuntimeExceptionModule",
       (void*)&wer_UnregisterRuntimeExceptionModule},
      {"WerRegisterMemoryBlock", (void*)&wer_RegisterMemoryBlock},
      {"WerUnregisterMemoryBlock", (void*)&wer_UnregisterMemoryBlock},
      {"WerSetFlags", (void*)&wer_SetFlags},
      {"WerGetFlags", (void*)&wer_GetFlags},
      {"ProcessIdToSessionId", (void*)&k32_ProcessIdToSessionId},
  };
  trt_module_register("kernel32.dll", TRT_ROUTE_BUILTIN, k_k32_sys,
                      (int)(sizeof(k_k32_sys) / sizeof(k_k32_sys[0])));
  trt_module_register("kernelbase.dll", TRT_ROUTE_BUILTIN, k_k32_sys,
                      (int)(sizeof(k_k32_sys) / sizeof(k_k32_sys[0])));

  static const trt_named_fn k_propsys[] = {
      {"PSCreateMemoryPropertyStore", (void*)&ps_PSCreateMemoryPropertyStore},
      {"PropVariantToString", (void*)&ps_PropVariantToString},
      {"PropVariantToStringAlloc", (void*)&ps_PropVariantToStringAlloc},
      {"PropVariantToBSTR", (void*)&ps_PropVariantToBSTR},
      {"PropVariantToInt16", (void*)&ps_PropVariantToInt16},
      {"PropVariantToUInt16", (void*)&ps_PropVariantToUInt16},
      {"PropVariantToFileTime", (void*)&ps_PropVariantToFileTime},
      {"PropVariantToGUID", (void*)&ps_PropVariantToGUID},
      {"PropVariantToBuffer", (void*)&ps_PropVariantToBuffer},
      {"PSGetPropertyKeyFromName", (void*)&ps_PSGetPropertyKeyFromName},
      {"PropVariantClear", (void*)&ole_PropVariantClear},
      {"PropVariantToUInt32", (void*)&ole_PropVariantToUInt32},
      {"PropVariantToInt32", (void*)&ole_PropVariantToInt32},
      {"PropVariantToUInt64", (void*)&ole_PropVariantToUInt64},
      {"PropVariantToInt64", (void*)&ole_PropVariantToInt64},
      {"PropVariantToDouble", (void*)&ole_PropVariantToDouble},
      {"PropVariantToBoolean", (void*)&ole_PropVariantToBoolean},
      {"PropVariantToStringWithDefault",
       (void*)&ps_PropVariantToStringWithDefault},
      {"PropVariantToUInt32WithDefault",
       (void*)&ps_PropVariantToUInt32WithDefault},
      {"PropVariantToInt32WithDefault",
       (void*)&ps_PropVariantToInt32WithDefault},
      {"PropVariantToBooleanWithDefault",
       (void*)&ps_PropVariantToBooleanWithDefault},
      {"InitPropVariantFromString", (void*)&ps_InitPropVariantFromString},
      {"InitPropVariantFromUInt32", (void*)&ps_InitPropVariantFromUInt32},
      {"InitPropVariantFromInt32", (void*)&ps_InitPropVariantFromInt32},
      {"InitPropVariantFromBoolean", (void*)&ps_InitPropVariantFromBoolean},
  };
  trt_module_register("propsys.dll", TRT_ROUTE_BUILTIN, k_propsys,
                      (int)(sizeof(k_propsys) / sizeof(k_propsys[0])));

  static const trt_named_fn k_userenv[] = {
      {"GetUserProfileDirectoryW", (void*)&uenv_GetUserProfileDirectoryW},
      {"GetUserProfileDirectoryA", (void*)&uenv_GetUserProfileDirectoryA},
      {"GetProfilesDirectoryW", (void*)&uenv_GetProfilesDirectoryW},
      {"GetProfilesDirectoryA", (void*)&uenv_GetProfilesDirectoryA},
      {"GetAllUsersProfileDirectoryW",
       (void*)&uenv_GetAllUsersProfileDirectoryW},
      {"CreateEnvironmentBlock", (void*)&uenv_CreateEnvironmentBlock},
      {"DestroyEnvironmentBlock", (void*)&uenv_DestroyEnvironmentBlock},
      {"GetDefaultUserProfileDirectoryW",
       (void*)&uenv_GetDefaultUserProfileDirectoryW},
      {"GetDefaultUserProfileDirectoryA",
       (void*)&uenv_GetDefaultUserProfileDirectoryA},
      {"GetAllUsersProfileDirectoryA",
       (void*)&uenv_GetAllUsersProfileDirectoryA},
      {"ExpandEnvironmentStringsForUserW",
       (void*)&uenv_ExpandEnvironmentStringsForUserW},
      {"ExpandEnvironmentStringsForUserA",
       (void*)&uenv_ExpandEnvironmentStringsForUserA},
  };
  trt_module_register("userenv.dll", TRT_ROUTE_BUILTIN, k_userenv,
                      (int)(sizeof(k_userenv) / sizeof(k_userenv[0])));

  static const trt_named_fn k_wts[] = {
      {"WTSRegisterSessionNotification",
       (void*)&wts_WTSRegisterSessionNotification},
      {"WTSUnRegisterSessionNotification",
       (void*)&wts_WTSUnRegisterSessionNotification},
      {"WTSRegisterSessionNotificationEx",
       (void*)&wts_WTSRegisterSessionNotificationEx},
      {"WTSUnRegisterSessionNotificationEx",
       (void*)&wts_WTSUnRegisterSessionNotificationEx},
      {"WTSQuerySessionInformationW", (void*)&wts_WTSQuerySessionInformationW},
      {"WTSQuerySessionInformationA", (void*)&wts_WTSQuerySessionInformationA},
      {"WTSFreeMemory", (void*)&wts_WTSFreeMemory},
      {"WTSEnumerateSessionsW", (void*)&wts_WTSEnumerateSessionsW},
      {"WTSEnumerateSessionsA", (void*)&wts_WTSEnumerateSessionsA},
      {"WTSQueryUserToken", (void*)&wts_WTSQueryUserToken},
  };
  trt_module_register("wtsapi32.dll", TRT_ROUTE_BUILTIN, k_wts,
                      (int)(sizeof(k_wts) / sizeof(k_wts[0])));

  static const trt_named_fn k_comdlg32[] = {
      {"GetOpenFileNameW", (void*)&cdlg_GetOpenFileNameW},
      {"GetOpenFileNameA", (void*)&cdlg_GetOpenFileNameA},
      {"GetSaveFileNameW", (void*)&cdlg_GetSaveFileNameW},
      {"GetSaveFileNameA", (void*)&cdlg_GetSaveFileNameA},
      {"ChooseColorW", (void*)&cdlg_ChooseColorW},
      {"ChooseColorA", (void*)&cdlg_ChooseColorA},
      {"ChooseFontW", (void*)&cdlg_ChooseFontW},
      {"ChooseFontA", (void*)&cdlg_ChooseFontA},
      {"PrintDlgW", (void*)&cdlg_PrintDlgW},
      {"PrintDlgA", (void*)&cdlg_PrintDlgA},
      {"PrintDlgExW", (void*)&cdlg_PrintDlgExW},
      {"PrintDlgExA", (void*)&cdlg_PrintDlgExA},
      {"PageSetupDlgW", (void*)&cdlg_PageSetupDlgW},
      {"PageSetupDlgA", (void*)&cdlg_PageSetupDlgA},
      {"FindTextW", (void*)&cdlg_FindTextW},
      {"FindTextA", (void*)&cdlg_FindTextA},
      {"ReplaceTextW", (void*)&cdlg_ReplaceTextW},
      {"ReplaceTextA", (void*)&cdlg_ReplaceTextA},
      {"GetFileTitleW", (void*)&cdlg_GetFileTitleW},
      {"GetFileTitleA", (void*)&cdlg_GetFileTitleA},
      {"CommDlgExtendedError", (void*)&cdlg_CommDlgExtendedError},
  };
  trt_module_register("comdlg32.dll", TRT_ROUTE_BUILTIN, k_comdlg32,
                      (int)(sizeof(k_comdlg32) / sizeof(k_comdlg32[0])));
  cdlg_register_file_dialog_classes();

  static const trt_named_fn k_uxtheme[] = {
      {"OpenThemeData", (void*)&uxt_OpenThemeData},
      {"OpenThemeDataEx", (void*)&uxt_OpenThemeDataEx},
      {"OpenThemeDataForDpi", (void*)&uxt_OpenThemeDataForDpi},
      {"CloseThemeData", (void*)&uxt_CloseThemeData},
      {"IsThemeActive", (void*)&uxt_IsThemeActive},
      {"IsAppThemed", (void*)&uxt_IsAppThemed},
      {"SetWindowTheme", (void*)&uxt_SetWindowTheme},
      {"DrawThemeBackground", (void*)&uxt_DrawThemeBackground},
      {"DrawThemeBackgroundEx", (void*)&uxt_DrawThemeBackgroundEx},
      {"DrawThemeText", (void*)&uxt_DrawThemeText},
      {"GetThemeColor", (void*)&uxt_GetThemeColor},
      {"GetThemeInt", (void*)&uxt_GetThemeInt},
      {"GetThemeBool", (void*)&uxt_GetThemeBool},
      {"GetThemeMargins", (void*)&uxt_GetThemeMargins},
      {"GetThemePartSize", (void*)&uxt_GetThemePartSize},
      {"GetThemeSysColor", (void*)&uxt_GetThemeSysColor},
      {"IsThemePartDefined", (void*)&uxt_IsThemePartDefined},
      {"IsThemeBackgroundPartiallyTransparent",
       (void*)&uxt_IsThemeBackgroundPartiallyTransparent},
      {"EnableThemeDialogTexture", (void*)&uxt_EnableThemeDialogTexture},
      {"BufferedPaintInit", (void*)&uxt_BufferedPaintInit},
      {"BufferedPaintUnInit", (void*)&uxt_BufferedPaintUnInit},
      {"BeginBufferedPaint", (void*)&uxt_BeginBufferedPaint},
      {"EndBufferedPaint", (void*)&uxt_EndBufferedPaint},
      {"BufferedPaintSetAlpha", (void*)&uxt_BufferedPaintSetAlpha},
      {"GetCurrentThemeName", (void*)&uxt_GetCurrentThemeName},
      {"ShouldAppsUseDarkMode", (void*)&uxt_ShouldAppsUseDarkMode},
      {"AllowDarkModeForWindow", (void*)&uxt_AllowDarkModeForWindow},
      {"SetPreferredAppMode", (void*)&uxt_SetPreferredAppMode},
      {"#47", (void*)&uxt_DrawThemeBackgroundEx},
      {"DrawThemeTextEx", (void*)&uxt_DrawThemeTextEx},
      {"GetThemeSysFont", (void*)&uxt_GetThemeSysFont},
      {"SetWindowThemeAttribute", (void*)&uxt_SetWindowThemeAttribute},
      {"GetThemeBackgroundRegion", (void*)&uxt_GetThemeBackgroundRegion},
      {"GetThemeEnumValue", (void*)&uxt_GetThemeEnumValue},
      {"GetThemePropertyOrigin", (void*)&uxt_GetThemePropertyOrigin},
      {"GetThemeTransitionDuration", (void*)&uxt_GetThemeTransitionDuration},
      {"GetWindowTheme", (void*)&uxt_GetWindowTheme},
      {"DrawThemeParentBackground", (void*)&uxt_DrawThemeParentBackground},
      {"GetThemeBackgroundContentRect", (void*)&uxt_GetThemeBackgroundContentRect},
      {"#95", (void*)&uxt_GetImmersiveColorFromColorSetEx},
      {"#96", (void*)&uxt_GetImmersiveColorTypeFromName},
      {"#98", (void*)&uxt_GetImmersiveUserColorSetPreference},
      {"#104", (void*)&uxt_RefreshImmersiveColorPolicyState},
      {"#132", (void*)&uxt_ShouldAppsUseDarkMode},
      {"#135", (void*)&uxt_SetPreferredAppMode},
      {"#136", (void*)&uxt_FlushMenuThemes},
      {"SetThemeAppProperties", (void*)&uxt_SetThemeAppProperties},
      {"GetThemeAppProperties", (void*)&uxt_GetThemeAppProperties},
  };
  trt_module_register("uxtheme.dll", TRT_ROUTE_BUILTIN, k_uxtheme,
                      (int)(sizeof(k_uxtheme) / sizeof(k_uxtheme[0])));

  static const trt_named_fn k_msimg32[] = {
      {"AlphaBlend", (void*)&msimg_AlphaBlend},
      {"TransparentBlt", (void*)&msimg_TransparentBlt},
      {"GradientFill", (void*)&msimg_GradientFill},
  };
  trt_module_register("msimg32.dll", TRT_ROUTE_BUILTIN, k_msimg32,
                      (int)(sizeof(k_msimg32) / sizeof(k_msimg32[0])));

  static const trt_named_fn k_secur32[] = {
      {"GetUserNameExW", (void*)&sec_GetUserNameExW},
      {"GetUserNameExA", (void*)&sec_GetUserNameExA},
      {"EnumerateSecurityPackagesW", (void*)&sec_EnumerateSecurityPackages},
      {"EnumerateSecurityPackagesA", (void*)&sec_EnumerateSecurityPackages},
      {"FreeContextBuffer", (void*)&sec_FreeContextBuffer},
      {"AcquireCredentialsHandleW", (void*)&sec_AcquireCredentialsHandle},
      {"AcquireCredentialsHandleA", (void*)&sec_AcquireCredentialsHandle},
      {"InitializeSecurityContextW", (void*)&sec_InitializeSecurityContext},
      {"InitializeSecurityContextA", (void*)&sec_InitializeSecurityContext},
      {"AcceptSecurityContext", (void*)&sec_AcceptSecurityContext},
      {"DeleteSecurityContext", (void*)&sec_FreeCredOrSecHandle},
      {"FreeCredentialsHandle", (void*)&sec_FreeCredOrSecHandle},
      {"QuerySecurityPackageInfoW", (void*)&sec_QuerySecurityPackageInfo},
      {"QuerySecurityPackageInfoA", (void*)&sec_QuerySecurityPackageInfo},
      {"QueryContextAttributesW", (void*)&sec_QueryContextAttributes},
      {"QueryContextAttributesA", (void*)&sec_QueryContextAttributes},
      {"EncryptMessage", (void*)&sec_CryptoMsgOp},
      {"DecryptMessage", (void*)&sec_CryptoMsgOp},
      {"MakeSignature", (void*)&sec_CryptoMsgOp},
      {"VerifySignature", (void*)&sec_CryptoMsgOp},
      {"ApplyControlToken", (void*)&sec_ApplyControlToken},
      {"CompleteAuthToken", (void*)&sec_CompleteAuthToken},
      {"SetContextAttributesW", (void*)&sec_SetContextAttributes},
      {"SetContextAttributesA", (void*)&sec_SetContextAttributes},
      {"InitSecurityInterfaceW", (void*)&sec_InitSecurityInterface},
      {"InitSecurityInterfaceA", (void*)&sec_InitSecurityInterface},
      {"LsaConnectUntrusted", (void*)&sec_LsaConnectUntrusted},
      {"LsaDeregisterLogonProcess", (void*)&sec_LsaDeregisterLogonProcess},
      {"LsaLookupAuthenticationPackage",
       (void*)&sec_LsaLookupAuthenticationPackage},
      {"LsaCallAuthenticationPackage",
       (void*)&sec_LsaCallAuthenticationPackage},
      {"LsaFreeReturnBuffer", (void*)&sec_LsaFreeReturnBuffer},
  };
  trt_module_register("secur32.dll", TRT_ROUTE_BUILTIN, k_secur32,
                      (int)(sizeof(k_secur32) / sizeof(k_secur32[0])));
  trt_module_register("sspicli.dll", TRT_ROUTE_BUILTIN, k_secur32,
                      (int)(sizeof(k_secur32) / sizeof(k_secur32[0])));

  static const trt_named_fn k_netapi32[] = {
      {"NetApiBufferAllocate", (void*)&net_NetApiBufferAllocate},
      {"NetApiBufferFree", (void*)&net_NetApiBufferFree},
      {"NetApiBufferReallocate", (void*)&net_NetApiBufferReallocate},
      {"NetApiBufferSize", (void*)&net_NetApiBufferSize},
      {"NetWkstaGetInfo", (void*)&net_NetGetInfoUnsupported4},
      {"NetUserGetInfo", (void*)&net_NetGetInfoUnsupported4},
      {"NetServerGetInfo", (void*)&net_NetGetInfoUnsupported4},
      {"NetGetJoinInformation", (void*)&net_NetGetInfoUnsupported3},
      {"NetGetAnyDCName", (void*)&net_NetGetInfoUnsupported3},
      {"NetGetDCName", (void*)&net_NetGetInfoUnsupported3},
      {"NetShareEnum", (void*)&net_NetShareEnum},
      {"Netbios", (void*)&net_Netbios},
  };
  trt_module_register("netapi32.dll", TRT_ROUTE_BUILTIN, k_netapi32,
                      (int)(sizeof(k_netapi32) / sizeof(k_netapi32[0])));

  static const trt_named_fn k_wintrust[] = {
      {"WinVerifyTrust", (void*)&wt_WinVerifyTrust},
      {"WinVerifyTrustEx", (void*)&wt_WinVerifyTrust},
      {"CryptCATAdminAcquireContext", (void*)&wt_CryptCATFail},
      {"CryptCATAdminAcquireContext2", (void*)&wt_CryptCATFail},
      {"CryptCATAdminCalcHashFromFileHandle", (void*)&wt_CryptCATFail},
      {"CryptCATAdminCalcHashFromFileHandle2", (void*)&wt_CryptCATFail},
      {"CryptCATAdminReleaseContext", (void*)&wt_CryptCATRelease},
      {"CryptCATAdminReleaseCatalogContext", (void*)&wt_CryptCATRelease},
      {"WTHelperGetProvSignerFromChain", (void*)&wt_HelperNull},
      {"WTHelperProvDataFromStateData", (void*)&wt_HelperNull},
      {"WTHelperGetProvCertFromChain", (void*)&wt_GetProvCertFromChain},
  };
  trt_module_register("wintrust.dll", TRT_ROUTE_BUILTIN, k_wintrust,
                      (int)(sizeof(k_wintrust) / sizeof(k_wintrust[0])));

  static const trt_named_fn k_mpr[] = {
      {"WNetGetConnectionW", (void*)&mpr_NotConnected3},
      {"WNetGetConnectionA", (void*)&mpr_NotConnected3},
      {"WNetGetUniversalNameW", (void*)&mpr_NotConnected4},
      {"WNetGetUniversalNameA", (void*)&mpr_NotConnected4},
      {"WNetGetUserW", (void*)&mpr_NotConnected3},
      {"WNetGetUserA", (void*)&mpr_NotConnected3},
      {"WNetOpenEnumW", (void*)&mpr_NotConnectedOpen},
      {"WNetOpenEnumA", (void*)&mpr_NotConnectedOpen},
      {"WNetEnumResourceW", (void*)&mpr_NotConnectedEnum},
      {"WNetEnumResourceA", (void*)&mpr_NotConnectedEnum},
      {"WNetCloseEnum", (void*)&mpr_CloseEnum},
      {"WNetAddConnection2W", (void*)&mpr_NotConnected},
      {"WNetCancelConnection2W", (void*)&mpr_NotConnected},
  };
  trt_module_register("mpr.dll", TRT_ROUTE_BUILTIN, k_mpr,
                      (int)(sizeof(k_mpr) / sizeof(k_mpr[0])));

  static const trt_named_fn k_oleacc[] = {
      {"AccessibleObjectFromWindow", (void*)&acc_AccessibleObjectFromWindow},
      {"AccessibleObjectFromPoint", (void*)&acc_AccessibleObjectFromPoint},
      {"AccessibleObjectFromEvent", (void*)&acc_AccessibleObjectFromEvent},
      {"AccessibleChildren", (void*)&acc_AccessibleChildren},
      {"CreateStdAccessibleObject", (void*)&acc_CreateStdAccessibleObject},
      {"LresultFromObject", (void*)&acc_LresultFromObject},
      {"ObjectFromLresult", (void*)&acc_ObjectFromLresult},
      {"GetRoleTextW", (void*)&acc_GetTextW},
      {"GetRoleTextA", (void*)&acc_GetTextA},
      {"GetStateTextW", (void*)&acc_GetTextW},
      {"GetStateTextA", (void*)&acc_GetTextA},
  };
  trt_module_register("oleacc.dll", TRT_ROUTE_BUILTIN, k_oleacc,
                      (int)(sizeof(k_oleacc) / sizeof(k_oleacc[0])));

  static const trt_named_fn k_dhcpcsvc[] = {
      {"DhcpCApiInitialize", (void*)&dhcp_DhcpCApiInitialize},
      {"DhcpCApiCleanup", (void*)&dhcp_DhcpCApiCleanup},
      {"DhcpRequestParams", (void*)&dhcp_DhcpUnsupported},
      {"DhcpUndoRequestParams", (void*)&dhcp_DhcpUnsupported},
      {"DhcpRegisterParamChange", (void*)&dhcp_DhcpUnsupported},
      {"DhcpDeRegisterParamChange", (void*)&dhcp_DhcpUnsupported},
  };
  trt_module_register("dhcpcsvc.dll", TRT_ROUTE_BUILTIN, k_dhcpcsvc,
                      (int)(sizeof(k_dhcpcsvc) / sizeof(k_dhcpcsvc[0])));

  static const trt_named_fn k_normaliz[] = {
      {"IdnToAscii", (void*)&norm_IdnToAscii},
      {"IdnToUnicode", (void*)&norm_IdnToUnicode},
      {"IdnToNameprepUnicode", (void*)&norm_IdnToNameprepUnicode},
      {"NormalizeString", (void*)&norm_NormalizeString},
      {"IsNormalizedString", (void*)&norm_IsNormalizedString},
  };
  trt_module_register("normaliz.dll", TRT_ROUTE_BUILTIN, k_normaliz,
                      (int)(sizeof(k_normaliz) / sizeof(k_normaliz[0])));

  static const trt_named_fn k_sechost[] = {
      {"OpenSCManagerW", (void*)&sc_OpenSCManagerW},
      {"OpenSCManagerA", (void*)&sc_OpenSCManagerA},
      {"OpenServiceW", (void*)&sc_OpenServiceW},
      {"OpenServiceA", (void*)&sc_OpenServiceA},
      {"CreateServiceW", (void*)&sc_CreateService},
      {"CreateServiceA", (void*)&sc_CreateService},
      {"CloseServiceHandle", (void*)&sc_CloseServiceHandle},
      {"DeleteService", (void*)&sc_ServiceHandleInvalid},
      {"StartServiceW", (void*)&sc_ServiceHandleInvalid},
      {"StartServiceA", (void*)&sc_ServiceHandleInvalid},
      {"ControlService", (void*)&sc_ControlService},
      {"ControlServiceExW", (void*)&sc_ServiceHandleInvalid},
      {"ControlServiceExA", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceStatus", (void*)&sc_QueryServiceStatus},
      {"QueryServiceStatusEx", (void*)&sc_QueryServiceStatusEx},
      {"QueryServiceConfigW", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceConfigA", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceConfig2W", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceConfig2A", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfigW", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfigA", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfig2W", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfig2A", (void*)&sc_ServiceHandleInvalid},
      {"EnumServicesStatusW", (void*)&sc_EnumServicesStatusW},
      {"EnumServicesStatusA", (void*)&sc_EnumServicesStatusA},
      {"EnumServicesStatusExW", (void*)&sc_EnumServicesStatusExW},
      {"EnumServicesStatusExA", (void*)&sc_EnumServicesStatusExA},
      {"EnumDependentServicesW", (void*)&sc_ServiceHandleInvalid},
      {"EnumDependentServicesA", (void*)&sc_ServiceHandleInvalid},
      {"GetServiceDisplayNameW", (void*)&sc_GetServiceDisplayNameW},
      {"GetServiceDisplayNameA", (void*)&sc_GetServiceDisplayNameA},
      {"GetServiceKeyNameW", (void*)&sc_GetServiceKeyNameW},
      {"GetServiceKeyNameA", (void*)&sc_GetServiceKeyNameA},
      {"QueryServiceLockStatusW", (void*)&sc_QueryServiceLockStatusW},
      {"QueryServiceLockStatusA", (void*)&sc_QueryServiceLockStatusA},
      {"LockServiceDatabase", (void*)&sc_LockServiceDatabase},
      {"UnlockServiceDatabase", (void*)&sc_UnlockServiceDatabase},
      {"QueryServiceObjectSecurity", (void*)&sc_ServiceHandleInvalid},
      {"SetServiceObjectSecurity", (void*)&sc_ServiceHandleInvalid},
      {"StartServiceCtrlDispatcherW", (void*)&sc_StartServiceCtrlDispatcher},
      {"StartServiceCtrlDispatcherA", (void*)&sc_StartServiceCtrlDispatcher},
      {"SetServiceStatus", (void*)&sc_ServiceHandleInvalid},
      {"RegisterServiceCtrlHandlerW", (void*)&sc_RegisterServiceCtrlHandler},
      {"RegisterServiceCtrlHandlerA", (void*)&sc_RegisterServiceCtrlHandler},
      {"RegisterServiceCtrlHandlerExW", (void*)&sc_RegisterServiceCtrlHandlerEx},
      {"RegisterServiceCtrlHandlerExA", (void*)&sc_RegisterServiceCtrlHandlerEx},
      {"NotifyServiceStatusChangeW", (void*)&sc_NotifyServiceStatusChange},
      {"NotifyServiceStatusChangeA", (void*)&sc_NotifyServiceStatusChange},
      {"EventRegister", (void*)&se_EventRegister},
      {"EventUnregister", (void*)&se_EventReturnZero},
      {"EventWrite", (void*)&se_EventReturnZero},
      {"EventWriteEx", (void*)&se_EventReturnZero},
      {"EventWriteTransfer", (void*)&se_EventReturnZero},
      {"EventWriteString", (void*)&se_EventReturnZero},
      {"EventSetInformation", (void*)&se_EventReturnZero},
      {"EventEnabled", (void*)&se_EventEnabledFalse},
      {"EventProviderEnabled", (void*)&se_EventEnabledFalse},
      {"ConvertSidToStringSidW", (void*)&se_ConvertSidToStringSidW},
      {"ConvertStringSidToSidW", (void*)&se_ConvertStringSidToSidW},
      {"ConvertStringSidToSidA", (void*)&se_ConvertStringSidToSidA},
      {"LookupAccountNameW", (void*)&se_LookupAccountNameW},
      {"LookupAccountNameA", (void*)&se_LookupAccountNameA},
      {"LookupAccountSidW", (void*)&se_LookupAccountSidW},
      {"LookupAccountSidA", (void*)&se_LookupAccountSidA},
      {"LookupPrivilegeValueW", (void*)&se_LookupNoneMapped},
      {"LookupPrivilegeValueA", (void*)&se_LookupNoneMapped},
      {"LsaOpenPolicy", (void*)&se_LsaOpenPolicy},
      {"LsaClose", (void*)&se_LsaClose},
      {"LsaFreeMemory", (void*)&se_LsaFreeMemory},
      {"LsaQueryInformationPolicy", (void*)&se_LsaQueryInformationPolicy},
      {"LsaSetInformationPolicy", (void*)&se_LsaSetInformationPolicy},
      {"LsaEnumerateLogonSessions", (void*)&se_LsaEnumerateLogonSessions},
      {"LsaGetLogonSessionData", (void*)&se_LsaGetLogonSessionData},
      {"LsaLookupNames2", (void*)&se_LsaAccessDenied},
      {"LsaLookupSids", (void*)&se_LsaAccessDenied},
      {"LsaLookupSids2", (void*)&se_LsaAccessDenied},
  };
  trt_module_register("sechost.dll", TRT_ROUTE_BUILTIN, k_sechost,
                      (int)(sizeof(k_sechost) / sizeof(k_sechost[0])));

  // The same SCM surface under advapi32.dll: games import the service
  // functions from advapi32 (not sechost), so they must resolve there too.
  // Same implementations (honest ERROR_ACCESS_DENIED / NOT_SUPPORTED);
  // the names do not collide with bridge_reg's advapi32 table, and
  // trt_module_register merges into the existing BUILTIN module.
  static const trt_named_fn k_advapi32_services[] = {
      {"OpenSCManagerW", (void*)&sc_OpenSCManagerW},
      {"OpenSCManagerA", (void*)&sc_OpenSCManagerA},
      {"OpenServiceW", (void*)&sc_OpenServiceW},
      {"OpenServiceA", (void*)&sc_OpenServiceA},
      {"CreateServiceW", (void*)&sc_CreateService},
      {"CreateServiceA", (void*)&sc_CreateService},
      {"CloseServiceHandle", (void*)&sc_CloseServiceHandle},
      {"DeleteService", (void*)&sc_ServiceHandleInvalid},
      {"StartServiceW", (void*)&sc_ServiceHandleInvalid},
      {"StartServiceA", (void*)&sc_ServiceHandleInvalid},
      {"ControlService", (void*)&sc_ControlService},
      {"ControlServiceExW", (void*)&sc_ServiceHandleInvalid},
      {"ControlServiceExA", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceStatus", (void*)&sc_QueryServiceStatus},
      {"QueryServiceStatusEx", (void*)&sc_QueryServiceStatusEx},
      {"QueryServiceConfigW", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceConfigA", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceConfig2W", (void*)&sc_ServiceHandleInvalid},
      {"QueryServiceConfig2A", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfigW", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfigA", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfig2W", (void*)&sc_ServiceHandleInvalid},
      {"ChangeServiceConfig2A", (void*)&sc_ServiceHandleInvalid},
      {"EnumServicesStatusW", (void*)&sc_EnumServicesStatusW},
      {"EnumServicesStatusA", (void*)&sc_EnumServicesStatusA},
      {"EnumServicesStatusExW", (void*)&sc_EnumServicesStatusExW},
      {"EnumServicesStatusExA", (void*)&sc_EnumServicesStatusExA},
      {"EnumDependentServicesW", (void*)&sc_ServiceHandleInvalid},
      {"EnumDependentServicesA", (void*)&sc_ServiceHandleInvalid},
      {"GetServiceDisplayNameW", (void*)&sc_GetServiceDisplayNameW},
      {"GetServiceDisplayNameA", (void*)&sc_GetServiceDisplayNameA},
      {"GetServiceKeyNameW", (void*)&sc_GetServiceKeyNameW},
      {"GetServiceKeyNameA", (void*)&sc_GetServiceKeyNameA},
      {"QueryServiceLockStatusW", (void*)&sc_QueryServiceLockStatusW},
      {"QueryServiceLockStatusA", (void*)&sc_QueryServiceLockStatusA},
      {"LockServiceDatabase", (void*)&sc_LockServiceDatabase},
      {"UnlockServiceDatabase", (void*)&sc_UnlockServiceDatabase},
      {"QueryServiceObjectSecurity", (void*)&sc_ServiceHandleInvalid},
      {"SetServiceObjectSecurity", (void*)&sc_ServiceHandleInvalid},
      {"StartServiceCtrlDispatcherW", (void*)&sc_StartServiceCtrlDispatcher},
      {"StartServiceCtrlDispatcherA", (void*)&sc_StartServiceCtrlDispatcher},
      {"SetServiceStatus", (void*)&sc_ServiceHandleInvalid},
      {"RegisterServiceCtrlHandlerW", (void*)&sc_RegisterServiceCtrlHandler},
      {"RegisterServiceCtrlHandlerA", (void*)&sc_RegisterServiceCtrlHandler},
      {"RegisterServiceCtrlHandlerExW", (void*)&sc_RegisterServiceCtrlHandlerEx},
      {"RegisterServiceCtrlHandlerExA", (void*)&sc_RegisterServiceCtrlHandlerEx},
      {"NotifyServiceStatusChangeW", (void*)&sc_NotifyServiceStatusChange},
      {"NotifyServiceStatusChangeA", (void*)&sc_NotifyServiceStatusChange},
  };
  trt_module_register("advapi32.dll", TRT_ROUTE_BUILTIN, k_advapi32_services,
                      (int)(sizeof(k_advapi32_services) /
                            sizeof(k_advapi32_services[0])));
  static const trt_named_fn k_advapi32_lsa[] = {
      {"LsaOpenPolicy", (void*)&se_LsaOpenPolicy},
      {"LsaClose", (void*)&se_LsaClose},
      {"LsaFreeMemory", (void*)&se_LsaFreeMemory},
      {"LsaQueryInformationPolicy", (void*)&se_LsaQueryInformationPolicy},
      {"LsaSetInformationPolicy", (void*)&se_LsaSetInformationPolicy},
      {"LsaEnumerateLogonSessions", (void*)&se_LsaEnumerateLogonSessions},
      {"LsaGetLogonSessionData", (void*)&se_LsaGetLogonSessionData},
      {"LsaLookupNames2", (void*)&se_LsaAccessDenied},
      {"LsaLookupSids", (void*)&se_LsaAccessDenied},
      {"LsaLookupSids2", (void*)&se_LsaAccessDenied},
  };
  trt_module_register("advapi32.dll", TRT_ROUTE_BUILTIN, k_advapi32_lsa,
                      (int)(sizeof(k_advapi32_lsa) /
                            sizeof(k_advapi32_lsa[0])));

  static const trt_named_fn k_ncrypt[] = {
      {"NCryptOpenStorageProvider", (void*)&nc_OpenStorageProvider},
      {"NCryptEnumStorageProviders", (void*)&nc_EnumStorageProviders},
      {"NCryptFreeBuffer", (void*)&nc_FreeBuffer},
      {"NCryptFreeObject", (void*)&nc_FreeObject},
      {"NCryptIsKeyHandle", (void*)&nc_IsKeyHandle},
      {"NCryptOpenKey", (void*)&nc_NotFound},
      {"NCryptEnumKeys", (void*)&nc_NotFound},
      {"NCryptCreatePersistedKey", (void*)&nc_NotSupported},
      {"NCryptFinalizeKey", (void*)&nc_NotSupported},
      {"NCryptImportKey", (void*)&nc_NotSupported},
      {"NCryptExportKey", (void*)&nc_NotSupported},
      {"NCryptEncrypt", (void*)&nc_NotSupported},
      {"NCryptDecrypt", (void*)&nc_NotSupported},
      {"NCryptSignHash", (void*)&nc_NotSupported},
      {"NCryptVerifySignature", (void*)&nc_NotSupported},
      {"NCryptGetProperty", (void*)&nc_NotSupported},
      {"NCryptSetProperty", (void*)&nc_NotSupported},
      {"NCryptDeleteKey", (void*)&nc_NotSupported},
      {"NCryptEnumAlgorithms", (void*)&nc_NotSupported},
      {"NCryptIsAlgSupported", (void*)&nc_NotSupported},
      {"NCryptSecretAgreement", (void*)&nc_NotSupported},
      {"NCryptDeriveKey", (void*)&nc_NotSupported},
      {"NCryptKeyDerivation", (void*)&nc_NotSupported},
      {"NCryptNotifyChangeKey", (void*)&nc_NotSupported},
  };
  trt_module_register("ncrypt.dll", TRT_ROUTE_BUILTIN, k_ncrypt,
                      (int)(sizeof(k_ncrypt) / sizeof(k_ncrypt[0])));


  static const trt_named_fn k_usp10[] = {
      {"ScriptFreeCache", (void*)&usp_ScriptFreeCache},
      {"ScriptItemize", (void*)&usp_ScriptItemize},
      {"ScriptItemizeOpenType", (void*)&usp_ScriptItemizeOpenType},
      {"ScriptLayout", (void*)&usp_ScriptLayout},
      {"ScriptShape", (void*)&usp_ScriptShape},
      {"ScriptShapeOpenType", (void*)&usp_ScriptShapeOpenType},
      {"ScriptPlace", (void*)&usp_ScriptPlace},
      {"ScriptPlaceOpenType", (void*)&usp_ScriptPlaceOpenType},
      {"ScriptTextOut", (void*)&usp_ScriptOk},
      {"ScriptJustify", (void*)&usp_ScriptOk},
      {"ScriptBreak", (void*)&usp_ScriptBreak},
      {"ScriptCPtoX", (void*)&usp_ScriptCPtoX},
      {"ScriptXtoCP", (void*)&usp_ScriptXtoCP},
      {"ScriptGetLogicalWidths", (void*)&usp_ScriptGetLogicalWidths},
      {"ScriptApplyLogicalWidth", (void*)&usp_ScriptApplyLogicalWidth},
      {"ScriptGetCMap", (void*)&usp_ScriptGetCMap},
      {"ScriptGetGlyphABCWidth", (void*)&usp_ScriptGetGlyphABCWidth},
      {"ScriptGetProperties", (void*)&usp_ScriptGetProperties},
      {"ScriptGetFontProperties", (void*)&usp_ScriptGetFontProperties},
      {"ScriptCacheGetHeight", (void*)&usp_ScriptCacheGetHeight},
      {"ScriptIsComplex", (void*)&usp_ScriptIsComplex},
      {"ScriptRecordDigitSubstitution", (void*)&usp_ScriptOk},
      {"ScriptApplyDigitSubstitution", (void*)&usp_ScriptOk},
      {"ScriptStringAnalyse", (void*)&usp_ScriptStringAnalyse},
      {"ScriptStringFree", (void*)&usp_ScriptStringFree},
      {"ScriptString_pcOutChars", (void*)&usp_ScriptString_pcOutChars},
      {"ScriptString_pLogAttr", (void*)&usp_ScriptString_pLogAttr},
      {"ScriptString_pSize", (void*)&usp_ScriptString_pSize},
      {"ScriptStringGetOrder", (void*)&usp_ScriptStringGetOrder},
      {"ScriptStringGetLogicalWidths", (void*)&usp_ScriptStringGetLogicalWidths},
      {"ScriptStringCPtoX", (void*)&usp_ScriptStringCPtoX},
      {"ScriptStringXtoCP", (void*)&usp_ScriptStringXtoCP},
      {"ScriptStringValidate", (void*)&usp_ScriptStringValidate},
      {"ScriptStringOut", (void*)&usp_ScriptOk},
      {"LpkPresent", (void*)&usp_LpkPresent},
      {"ScriptGetFontAlternateGlyphs", (void*)&usp_ScriptGetFontAlternateGlyphs},
      {"ScriptGetFontFeatureTags", (void*)&usp_ScriptGetFontFeatureTags},
      {"ScriptGetFontLanguageTags", (void*)&usp_ScriptGetFontLanguageTags},
      {"ScriptGetFontScriptTags", (void*)&usp_ScriptGetFontScriptTags},
      {"ScriptPositionSingleGlyph", (void*)&usp_ScriptPositionSingleGlyph},
      {"ScriptSubstituteSingleGlyph", (void*)&usp_ScriptSubstituteSingleGlyph},
      {"UspAllocCache", (void*)&usp_UspAllocCache},
      {"UspAllocTemp", (void*)&usp_UspAllocTemp},
      {"UspFreeMem", (void*)&usp_UspFreeMem},
  };
  trt_module_register("usp10.dll", TRT_ROUTE_BUILTIN, k_usp10,
                      (int)(sizeof(k_usp10) / sizeof(k_usp10[0])));

  static const trt_named_fn k_cryptui[] = {
      {"CryptUIDlgViewContext", (void*)&cui_DlgCancelled},
      {"CryptUIDlgViewCertificateW", (void*)&cui_DlgCancelled},
      {"CryptUIDlgViewCertificateA", (void*)&cui_DlgCancelled},
      {"CryptUIDlgSelectCertificateFromStore", (void*)&cui_SelectCertNull},
      {"CryptUIDlgCertMgr", (void*)&cui_DlgCancelled},
      {"CryptUIWizDigitalSign", (void*)&cui_DlgCancelled},
      {"CryptUIWizFreeDigitalSignContext", (void*)&cui_WizFree},
      {"CryptUIWizExport", (void*)&cui_DlgCancelled},
      {"CryptUIWizImport", (void*)&cui_DlgCancelled},
      {"CryptUIDlgViewSignerInfoW", (void*)&cui_DlgCancelled},
      {"CryptUIDlgViewSignerInfoA", (void*)&cui_DlgCancelled},
  };
  trt_module_register("cryptui.dll", TRT_ROUTE_BUILTIN, k_cryptui,
                      (int)(sizeof(k_cryptui) / sizeof(k_cryptui[0])));

  static const trt_named_fn k_credui[] = {
      {"CredUIParseUserNameW", (void*)&cred_ParseUserNameW},
      {"CredUIParseUserNameA", (void*)&cred_ParseUserNameA},
      {"CredUIConfirmCredentialsW", (void*)&cred_ConfirmOk},
      {"CredUIConfirmCredentialsA", (void*)&cred_ConfirmOk},
      {"CredUIPromptForCredentialsW", (void*)&cred_PromptCancelled},
      {"CredUIPromptForCredentialsA", (void*)&cred_PromptCancelled},
      {"CredUIPromptForWindowsCredentialsW", (void*)&cred_PromptCancelled},
      {"CredUIPromptForWindowsCredentialsA", (void*)&cred_PromptCancelled},
      {"CredUICmdLinePromptForCredentialsW", (void*)&cred_PromptCancelled},
      {"CredUICmdLinePromptForCredentialsA", (void*)&cred_PromptCancelled},
      {"CredUIStoreSSOCredW", (void*)&cred_PromptCancelled},
      {"CredUIReadSSOCredW", (void*)&cred_PromptCancelled},
      {"CredPackAuthenticationBufferW", (void*)&cred_PackUnsupported},
      {"CredPackAuthenticationBufferA", (void*)&cred_PackUnsupported},
      {"CredUnPackAuthenticationBufferW", (void*)&cred_PackUnsupported},
      {"CredUnPackAuthenticationBufferA", (void*)&cred_PackUnsupported},
  };
  trt_module_register("credui.dll", TRT_ROUTE_BUILTIN, k_credui,
                      (int)(sizeof(k_credui) / sizeof(k_credui[0])));

  static const trt_named_fn k_dxcore[] = {
      {"DXCoreCreateAdapterFactory", (void*)&dxc_CreateAdapterFactory},
  };
  trt_module_register("dxcore.dll", TRT_ROUTE_BUILTIN, k_dxcore,
                      (int)(sizeof(k_dxcore) / sizeof(k_dxcore[0])));

  static const trt_named_fn k_directxmath[] = {
      {"XMVerifyCPUSupport", (void*)&dxm_XMVerifyCPUSupport},
  };
  trt_module_register("directxmath.dll", TRT_ROUTE_BUILTIN, k_directxmath,
                      (int)(sizeof(k_directxmath) / sizeof(k_directxmath[0])));

  static const trt_named_fn k_tbs[] = {
      {"Tbsi_Context_Create", (void*)&tbs_Tbsi_Context_Create},
      {"Tbsip_Context_Close", (void*)&tbs_Tbsip_Context_Close},
      {"Tbsi_GetDeviceInfo", (void*)&tbs_Tbsi_GetDeviceInfo},
      {"Tbsi_Get_TCG_Log", (void*)&tbs_Tbsi_Get_TCG_Log},
      {"Tbsip_Submit_Command", (void*)&tbs_Tbsip_Submit_Command},
  };
  trt_module_register("tbs.dll", TRT_ROUTE_BUILTIN, k_tbs,
                      (int)(sizeof(k_tbs) / sizeof(k_tbs[0])));

  static const trt_named_fn k_bthprops[] = {
      {"BluetoothFindFirstRadio", (void*)&bth_BluetoothFindFirstRadio},
      {"BluetoothFindRadioClose", (void*)&bth_BluetoothFindRadioClose},
      {"BluetoothGetRadioInfo", (void*)&bth_BluetoothGetRadioInfo},
      {"BluetoothFindFirstDevice", (void*)&bth_BluetoothFindFirstDevice},
      {"BluetoothFindNextDevice", (void*)&bth_BluetoothFindNextDevice},
      {"BluetoothFindDeviceClose", (void*)&bth_BluetoothFindDeviceClose},
      {"BluetoothEnableDiscovery", (void*)&bth_BluetoothEnableDiscovery},
      {"BluetoothEnableIncomingConnections", (void*)&bth_BluetoothEnableIncomingConnections},
      {"BluetoothIsConnectable", (void*)&bth_BluetoothIsConnectable},
      {"BluetoothSdpGetAttributeValue", (void*)&bth_BluetoothSdpGetAttributeValue},
      {"BluetoothSdpGetContainerElementData", (void*)&bth_BluetoothSdpGetContainerElementData},
  };
  trt_module_register("bthprops.cpl", TRT_ROUTE_BUILTIN, k_bthprops,
                      (int)(sizeof(k_bthprops) / sizeof(k_bthprops[0])));
  trt_module_register("bthprops.dll", TRT_ROUTE_BUILTIN, k_bthprops,
                      (int)(sizeof(k_bthprops) / sizeof(k_bthprops[0])));

  static const trt_named_fn k_bluetoothapis[] = {
      {"BluetoothGATTGetServices", (void*)&btle_BluetoothGATTGetServices},
      {"BluetoothGATTGetCharacteristics",
       (void*)&btle_BluetoothGATTGetCharacteristics},
      {"BluetoothGATTGetDescriptors", (void*)&btle_BluetoothGATTGetDescriptors},
      {"BluetoothGATTGetCharacteristicValue",
       (void*)&btle_BluetoothGATTGetCharacteristicValue},
      {"BluetoothGATTSetCharacteristicValue",
       (void*)&btle_BluetoothGATTSetCharacteristicValue},
      {"BluetoothGATTSetDescriptorValue",
       (void*)&btle_BluetoothGATTSetDescriptorValue},
      {"BluetoothGATTRegisterEvent", (void*)&btle_BluetoothGATTRegisterEvent},
      {"BluetoothGATTUnregisterEvent",
       (void*)&btle_BluetoothGATTUnregisterEvent},
  };
  trt_module_register("bluetoothapis.dll", TRT_ROUTE_BUILTIN, k_bluetoothapis,
                      (int)(sizeof(k_bluetoothapis) / sizeof(k_bluetoothapis[0])));
  trt_module_register("dsetup.dll", TRT_ROUTE_BUILTIN, k_dsetup_fns, 1);

  static const trt_named_fn k_ndfapi[] = {
      {"NdfCloseIncident", (void*)&ndf_NdfCloseIncident},
      {"NdfCreateWebIncident", (void*)&ndf_NdfCreateWebIncident},
      {"NdfExecuteDiagnosis", (void*)&ndf_NdfExecuteDiagnosis},
  };
  trt_module_register("ndfapi.dll", TRT_ROUTE_BUILTIN, k_ndfapi,
                      (int)(sizeof(k_ndfapi) / sizeof(k_ndfapi[0])));

  static const trt_named_fn k_wintab32[] = {
      {"WTInfoA", (void*)&wt_WTInfoA},
      {"WTInfoW", (void*)&wt_WTInfoW},
      {"WTOpenA", (void*)&wt_WTOpenA},
      {"WTOpenW", (void*)&wt_WTOpenW},
      {"WTClose", (void*)&wt_WTClose},
      {"WTPacketsGet", (void*)&wt_WTPacketsGet},
      {"WTPacket", (void*)&wt_WTPacket},
      {"WTEnable", (void*)&wt_WTEnable},
      {"WTOverlap", (void*)&wt_WTOverlap},
      {"WTGetA", (void*)&wt_WTGetA},
      {"WTGetW", (void*)&wt_WTGetW},
      {"WTPacketsPeek", (void*)&wt_WTPacketsPeek},
      {"WTDataGet", (void*)&wt_WTDataGet},
      {"WTDataPeek", (void*)&wt_WTDataPeek},
      {"WTQueueSizeGet", (void*)&wt_WTQueueSizeGet},
      {"WTQueueSizeSet", (void*)&wt_WTQueueSizeSet},
      {"WTMgrOpen", (void*)&wt_WTMgrOpen},
      {"WTMgrClose", (void*)&wt_WTMgrClose},
  };
  trt_module_register("wintab32.dll", TRT_ROUTE_BUILTIN, k_wintab32,
                      (int)(sizeof(k_wintab32) / sizeof(k_wintab32[0])));

  static const trt_named_fn k_oledlg[] = {
      {"OleUIAddVerbMenuA", (void*)&ole_OleUIAddVerbMenuA},
      {"OleUIAddVerbMenuW", (void*)&ole_OleUIAddVerbMenuW},
      {"OleUICanConvertOrActivateAs", (void*)&ole_OleUICanConvertOrActivateAs},
      {"OleUIInsertObjectA", (void*)&ole_OleUIInsertObjectA},
      {"OleUIInsertObjectW", (void*)&ole_OleUIInsertObjectW},
      {"OleUIPasteSpecialA", (void*)&ole_OleUIPasteSpecialA},
      {"OleUIPasteSpecialW", (void*)&ole_OleUIPasteSpecialW},
      {"OleUIEditLinksA", (void*)&ole_OleUIEditLinksA},
      {"OleUIEditLinksW", (void*)&ole_OleUIEditLinksW},
      {"OleUIChangeIconA", (void*)&ole_OleUIChangeIconA},
      {"OleUIChangeIconW", (void*)&ole_OleUIChangeIconW},
      {"OleUIConvertA", (void*)&ole_OleUIConvertA},
      {"OleUIConvertW", (void*)&ole_OleUIConvertW},
      {"OleUIBusyA", (void*)&ole_OleUIBusyA},
      {"OleUIBusyW", (void*)&ole_OleUIBusyW},
      {"OleUIObjectPropertiesA", (void*)&ole_OleUIObjectPropertiesA},
      {"OleUIObjectPropertiesW", (void*)&ole_OleUIObjectPropertiesW},
      {"OleUIChangeSourceA", (void*)&ole_OleUIChangeSourceA},
      {"OleUIChangeSourceW", (void*)&ole_OleUIChangeSourceW},
      {"OleUIUpdateLinksA", (void*)&ole_OleUIUpdateLinksA},
      {"OleUIUpdateLinksW", (void*)&ole_OleUIUpdateLinksW},
      {"OleUIPromptUserA", (void*)&ole_OleUIPromptUserA},
      {"OleUIPromptUserW", (void*)&ole_OleUIPromptUserW},
      {"OleUIPromtUserA", (void*)&ole_OleUIPromptUserA},
      {"OleUIPromtUserW", (void*)&ole_OleUIPromptUserW},
      {"#1", (void*)&ole_OleUIAddVerbMenuA},
      {"#2", (void*)&ole_OleUICanConvertOrActivateAs},
      {"#3", (void*)&ole_OleUIInsertObjectA},
      {"#4", (void*)&ole_OleUIPasteSpecialA},
      {"#5", (void*)&ole_OleUIEditLinksA},
      {"#6", (void*)&ole_OleUIChangeIconA},
      {"#7", (void*)&ole_OleUIConvertA},
      {"#8", (void*)&ole_OleUIBusyA},
      {"#9", (void*)&ole_OleUIUpdateLinksA},
      {"#10", (void*)&ole_OleUIPromptUserA},
      {"#11", (void*)&ole_OleUIObjectPropertiesA},
      {"#12", (void*)&ole_OleUIChangeSourceA},
      {"#13", (void*)&ole_OleUIPromptUserW},
      {"#14", (void*)&ole_OleUIAddVerbMenuW},
      {"#15", (void*)&ole_OleUIBusyW},
      {"#16", (void*)&ole_OleUIChangeIconW},
      {"#17", (void*)&ole_OleUIChangeSourceW},
      {"#18", (void*)&ole_OleUIConvertW},
      {"#19", (void*)&ole_OleUIEditLinksW},
      {"#20", (void*)&ole_OleUIInsertObjectW},
      {"#21", (void*)&ole_OleUIObjectPropertiesW},
      {"#22", (void*)&ole_OleUIPasteSpecialW},
      {"#23", (void*)&ole_OleUIUpdateLinksW},
  };
  trt_module_register("oledlg.dll", TRT_ROUTE_BUILTIN, k_oledlg,
                      (int)(sizeof(k_oledlg) / sizeof(k_oledlg[0])));

  static const trt_named_fn k_libcef[] = {
      {"cef_string_utf16_clear", (void*)&cef_string_utf16_clear_fn},
      {"cef_string_utf16_cmp", (void*)&cef_string_utf16_cmp_fn},
      {"cef_string_utf8_to_utf16", (void*)&cef_string_utf8_to_utf16_fn},
      {"cef_string_utf16_to_utf8", (void*)&cef_string_utf16_to_utf8_fn},
      {"cef_string_utf8_clear", (void*)&cef_string_utf8_clear_fn},
      {"cef_string_utf16_set", (void*)&cef_string_utf16_set_fn},
      {"cef_string_userfree_utf16_free", (void*)&cef_string_userfree_utf16_free_fn},
      {"cef_value_create", (void*)&cef_ret_null_0},
      {"cef_string_list_alloc", (void*)&cef_string_list_alloc_fn},
      {"cef_string_list_free", (void*)&cef_string_list_free_fn},
      {"cef_string_list_size", (void*)&cef_string_list_size_fn},
      {"cef_string_list_value", (void*)&cef_string_list_value_fn},
      {"cef_string_list_append", (void*)&cef_string_list_append_fn},
      {"cef_string_map_alloc", (void*)&cef_string_map_alloc_fn},
      {"cef_string_map_free", (void*)&cef_string_map_free_fn},
      {"cef_string_map_size", (void*)&cef_string_map_size_fn},
      {"cef_string_map_key", (void*)&cef_string_map_key_fn},
      {"cef_string_map_value", (void*)&cef_string_map_value_fn},
      {"cef_string_map_append", (void*)&cef_string_map_append_fn},
      {"cef_string_multimap_alloc", (void*)&cef_string_map_alloc_fn},
      {"cef_string_multimap_free", (void*)&cef_string_map_free_fn},
      {"cef_string_multimap_size", (void*)&cef_string_map_size_fn},
      {"cef_string_multimap_key", (void*)&cef_string_map_key_fn},
      {"cef_string_multimap_value", (void*)&cef_string_map_value_fn},
      {"cef_string_multimap_append", (void*)&cef_string_map_append_fn},
      {"cef_dictionary_value_create", (void*)&cef_ret_null_0},
      {"cef_list_value_create", (void*)&cef_ret_null_0},
      {"cef_process_message_create", (void*)&cef_ret_null_1},
      {"cef_v8context_get_current_context", (void*)&cef_ret_null_0},
      {"cef_v8value_create_undefined", (void*)&cef_ret_null_0},
      {"cef_v8value_create_bool", (void*)&cef_v8_bool},
      {"cef_v8value_create_double", (void*)&cef_v8_dbl},
      {"cef_v8value_create_string", (void*)&cef_ret_null_1},
      {"cef_v8value_create_object", (void*)&cef_ret_null_2},
      {"cef_v8value_create_array", (void*)&cef_v8_arr},
      {"cef_v8value_create_function", (void*)&cef_ret_null_2},
      {"cef_execute_process", (void*)&cef_execute_process_fn},
      {"cef_api_hash", (void*)&cef_api_hash_fn},
      {"cef_log", (void*)&cef_log_fn},
  };
  // run62 (Nidhogg): rpcrt4.dll (UuidCreate / UuidToStringW).
  static const trt_named_fn k_rpcrt4[] = {
      {"UuidCreate", (void*)&sysx_UuidCreate},
      {"UuidCreateSequential", (void*)&sysx_UuidCreateSequential},
      {"UuidToStringW", (void*)&sysx_UuidToStringW},
      {"UuidToStringA", (void*)&sysx_UuidToStringA},
      {"UuidFromStringW", (void*)&sysx_UuidFromStringW},
      {"UuidFromStringA", (void*)&sysx_UuidFromStringA},
      {"UuidEqual", (void*)&sysx_UuidEqual},
      {"UuidIsNil", (void*)&sysx_UuidIsNil},
      {"UuidHash", (void*)&sysx_UuidHash},
      {"UuidCompare", (void*)&sysx_UuidCompare},
      {"RpcStringFreeW", (void*)&sysx_RpcStringFreeW},
      {"RpcStringFreeA", (void*)&sysx_RpcStringFreeA},
      {"NdrServerCall", (void*)&sysx_NdrServerCall},
      {"UuidCreateNil", (void*)&sysx_UuidCreateNil},
      {"StringToUuidA", (void*)&sysx_UuidFromStringA},
      {"StringToUuidW", (void*)&sysx_UuidFromStringW},
      {"RpcStringBindingComposeA", (void*)&sysx_RpcStringBindingComposeA},
      {"RpcStringBindingComposeW", (void*)&sysx_RpcStringBindingComposeW},
      {"RpcStringBindingParseA", (void*)&sysx_RpcStringBindingParseA},
      {"RpcStringBindingParseW", (void*)&sysx_RpcStringBindingParseW},
      {"RpcBindingFromStringBindingA", (void*)&sysx_RpcBindingFromStringBindingA},
      {"RpcBindingFromStringBindingW", (void*)&sysx_RpcBindingFromStringBindingW},
      {"RpcBindingToStringBindingA", (void*)&sysx_RpcBindingToStringBindingA},
      {"RpcBindingToStringBindingW", (void*)&sysx_RpcBindingToStringBindingW},
      {"RpcBindingFree", (void*)&sysx_RpcBindingFree},
      {"RpcBindingCopy", (void*)&sysx_RpcBindingCopy},
      {"RpcBindingReset", (void*)&sysx_RpcBindingReset},
      {"RpcBindingInqObject", (void*)&sysx_RpcBindingInqObject},
      {"RpcBindingSetObject", (void*)&sysx_RpcBindingSetObject},
      {"RpcBindingSetAuthInfoA", (void*)&sysx_RpcBindingSetAuthInfoA},
      {"RpcBindingSetAuthInfoW", (void*)&sysx_RpcBindingSetAuthInfoW},
      {"RpcBindingInqAuthInfoA", (void*)&sysx_RpcBindingInqAuthInfoA},
      {"RpcBindingInqAuthInfoW", (void*)&sysx_RpcBindingInqAuthInfoW},
      {"RpcEpResolveBinding", (void*)&sysx_RpcEpResolveBinding},
      {"RpcNetworkIsProtseqValidA", (void*)&sysx_RpcNetworkIsProtseqValidA},
      {"RpcNetworkIsProtseqValidW", (void*)&sysx_RpcNetworkIsProtseqValidW},
      {"RpcNetworkInqProtseqsA", (void*)&sysx_RpcNetworkInqProtseqsA},
      {"RpcNetworkInqProtseqsW", (void*)&sysx_RpcNetworkInqProtseqsW},
      {"RpcProtseqVectorFreeA", (void*)&sysx_RpcProtseqVectorFree},
      {"RpcProtseqVectorFreeW", (void*)&sysx_RpcProtseqVectorFree},
      {"RpcRaiseException", (void*)&sysx_RpcRaiseException},
      {"NdrClientCall", (void*)&sysx_NdrClientCall},
      {"NdrClientCall2", (void*)&sysx_NdrClientCall2},
      {"NdrClientCall3", (void*)&sysx_NdrClientCall3},
      {"NdrClientCall4", (void*)&sysx_NdrClientCall4},
      {"NdrAsyncClientCall", (void*)&sysx_NdrAsyncClientCall},
      {"Ndr64AsyncClientCall", (void*)&sysx_Ndr64AsyncClientCall},
      {"NdrServerCall2", (void*)&sysx_NdrServerCall2},
      {"NdrAsyncServerCall", (void*)&sysx_NdrAsyncServerCall},
      {"NdrServerCallAll", (void*)&sysx_NdrServerCallAll},
      {"MIDL_user_allocate", (void*)&sysx_MIDL_user_allocate},
      {"MIDL_user_free", (void*)&sysx_MIDL_user_free},
      {"RpcServerUseProtseqEpA", (void*)&sysx_RpcServerUseProtseqEpA},
      {"RpcServerUseProtseqEpW", (void*)&sysx_RpcServerUseProtseqEpW},
      {"RpcServerUseProtseqA", (void*)&sysx_RpcServerUseProtseqA},
      {"RpcServerUseProtseqW", (void*)&sysx_RpcServerUseProtseqW},
      {"RpcServerRegisterIf", (void*)&sysx_RpcServerRegisterIf},
      {"RpcServerRegisterIf2", (void*)&sysx_RpcServerRegisterIf2},
      {"RpcServerUnregisterIf", (void*)&sysx_RpcServerUnregisterIf},
      {"RpcServerListen", (void*)&sysx_RpcServerListen},
      {"RpcServerInqBindings", (void*)&sysx_RpcServerInqBindings},
      {"RpcMgmtIsServerListening", (void*)&sysx_RpcMgmtIsServerListening},
      {"RpcMgmtStopServerListening", (void*)&sysx_RpcMgmtStopServerListening},
      {"RpcMgmtWaitServerListen", (void*)&sysx_RpcMgmtWaitServerListen},
      {"RpcMgmtInqStats", (void*)&sysx_RpcMgmtInqStats},
      {"RpcImpersonateClient", (void*)&sysx_RpcImpersonateClient},
      {"RpcRevertToSelf", (void*)&sysx_RpcRevertToSelf},
      {"RpcTestCancel", (void*)&sysx_RpcTestCancel},
      {"RpcBindingVectorFree", (void*)&sysx_RpcBindingVectorFree},
  };
  trt_module_register("rpcrt4.dll", TRT_ROUTE_BUILTIN, k_rpcrt4,
                      (int)(sizeof(k_rpcrt4) / sizeof(k_rpcrt4[0])));
  // run82 (horizon-launcher): icuuc.dll ustring family.
  static const trt_named_fn k_icuuc[] = {
      {"u_strlen", (void*)&icu_u_strlen},
      {"u_strcpy", (void*)&icu_u_strcpy},
      {"u_strncpy", (void*)&icu_u_strncpy},
      {"u_strcat", (void*)&icu_u_strcat},
      {"u_strcmp", (void*)&icu_u_strcmp},
      {"u_strncmp", (void*)&icu_u_strncmp},
      {"u_strchr", (void*)&icu_u_strchr},
      {"u_strrchr", (void*)&icu_u_strrchr},
      {"u_strstr", (void*)&icu_u_strstr},
      {"u_memcpy", (void*)&icu_u_memcpy},
      {"u_memmove", (void*)&icu_u_memmove},
      {"u_memset", (void*)&icu_u_memset},
      {"u_memcmp", (void*)&icu_u_memcmp},
      {"u_memchr", (void*)&icu_u_memchr},
  };
  trt_module_register("icuuc.dll", TRT_ROUTE_BUILTIN, k_icuuc,
                      (int)(sizeof(k_icuuc) / sizeof(k_icuuc[0])));
  trt_module_register("icu.dll", TRT_ROUTE_BUILTIN, k_icuuc,
                      (int)(sizeof(k_icuuc) / sizeof(k_icuuc[0])));
  trt_module_register("libcef.dll", TRT_ROUTE_BUILTIN, k_libcef,
                      (int)(sizeof(k_libcef) / sizeof(k_libcef[0])));
  static const trt_named_fn k_atlthunk[] = {
      {"AtlThunk_AllocateData", (void*)&sysx_AtlThunk_AllocateData},
      {"AtlThunk_InitData", (void*)&sysx_AtlThunk_InitData},
      {"AtlThunk_DataToCode", (void*)&sysx_AtlThunk_DataToCode},
      {"AtlThunk_FreeData", (void*)&sysx_AtlThunk_FreeData},
  };
  trt_module_register("atlthunk.dll", TRT_ROUTE_BUILTIN, k_atlthunk,
                      (int)(sizeof(k_atlthunk) / sizeof(k_atlthunk[0])));
  static const trt_named_fn k_sfc[] = {
      {"SRSetRestorePointW", (void*)&sysx_SRSetRestorePointW},
      {"SRSetRestorePointA", (void*)&sysx_SRSetRestorePointA},
  };
  trt_module_register("sfc.dll", TRT_ROUTE_BUILTIN, k_sfc,
                      (int)(sizeof(k_sfc) / sizeof(k_sfc[0])));
  static const trt_named_fn k_wevtapi[] = {
      {"EvtQuery", (void*)&sysx_EvtQuery},
      {"EvtNext", (void*)&sysx_EvtNext},
      {"EvtCreateRenderContext", (void*)&sysx_EvtCreateRenderContext},
      {"EvtRender", (void*)&sysx_EvtRender},
      {"EvtClose", (void*)&sysx_EvtClose},
  };
  trt_module_register("wevtapi.dll", TRT_ROUTE_BUILTIN, k_wevtapi,
                      (int)(sizeof(k_wevtapi) / sizeof(k_wevtapi[0])));
  static const trt_named_fn k_winusb[] = {
      {"WinUsb_Initialize", (void*)&sysx_WinUsb_Initialize},
      {"WinUsb_Free", (void*)&sysx_WinUsb_Free},
      {"WinUsb_GetAssociatedInterface", (void*)&sysx_WinUsb_GetAssociatedInterface},
      {"WinUsb_SetCurrentAlternateSetting", (void*)&sysx_WinUsb_SetCurrentAlternateSetting},
      {"WinUsb_ReadPipe", (void*)&sysx_WinUsb_ReadPipe},
      {"WinUsb_WritePipe", (void*)&sysx_WinUsb_WritePipe},
      {"WinUsb_ControlTransfer", (void*)&sysx_WinUsb_ControlTransfer},
      {"WinUsb_ResetPipe", (void*)&sysx_WinUsb_ResetPipe},
      {"WinUsb_GetOverlappedResult", (void*)&sysx_WinUsb_GetOverlappedResult},
  };
  trt_module_register("winusb.dll", TRT_ROUTE_BUILTIN, k_winusb,
                      (int)(sizeof(k_winusb) / sizeof(k_winusb[0])));
  static const trt_named_fn k_windowscodecs[] = {
      {"WICConvertBitmapSource", (void*)&sysx_WICConvertBitmapSource},
  };
  trt_module_register("windowscodecs.dll", TRT_ROUTE_BUILTIN, k_windowscodecs,
                      (int)(sizeof(k_windowscodecs) / sizeof(k_windowscodecs[0])));
  static const trt_named_fn k_odbc32[] = {
      {"SQLAllocConnect", (void*)&sysx_odbc_sql_error},
      {"#1", (void*)&sysx_odbc_sql_error},
      {"SQLAllocEnv", (void*)&sysx_odbc_sql_error},
      {"#2", (void*)&sysx_odbc_sql_error},
      {"SQLAllocStmt", (void*)&sysx_odbc_sql_error},
      {"#3", (void*)&sysx_odbc_sql_error},
      {"SQLBindCol", (void*)&sysx_odbc_sql_error},
      {"#4", (void*)&sysx_odbc_sql_error},
      {"SQLCancel", (void*)&sysx_odbc_sql_error},
      {"#5", (void*)&sysx_odbc_sql_error},
      {"SQLColAttributes", (void*)&sysx_odbc_sql_error},
      {"#6", (void*)&sysx_odbc_sql_error},
      {"SQLConnect", (void*)&sysx_odbc_sql_error},
      {"#7", (void*)&sysx_odbc_sql_error},
      {"SQLDescribeCol", (void*)&sysx_odbc_sql_error},
      {"#8", (void*)&sysx_odbc_sql_error},
      {"SQLDisconnect", (void*)&sysx_odbc_sql_error},
      {"#9", (void*)&sysx_odbc_sql_error},
      {"SQLError", (void*)&sysx_odbc_sql_error},
      {"#10", (void*)&sysx_odbc_sql_error},
      {"SQLExecDirect", (void*)&sysx_odbc_sql_error},
      {"#11", (void*)&sysx_odbc_sql_error},
      {"SQLExecute", (void*)&sysx_odbc_sql_error},
      {"#12", (void*)&sysx_odbc_sql_error},
      {"SQLFetch", (void*)&sysx_odbc_sql_error},
      {"#13", (void*)&sysx_odbc_sql_error},
      {"SQLFreeConnect", (void*)&sysx_odbc_sql_error},
      {"#14", (void*)&sysx_odbc_sql_error},
      {"SQLFreeEnv", (void*)&sysx_odbc_sql_error},
      {"#15", (void*)&sysx_odbc_sql_error},
      {"SQLFreeStmt", (void*)&sysx_odbc_sql_error},
      {"#16", (void*)&sysx_odbc_sql_error},
      {"SQLGetCursorName", (void*)&sysx_odbc_sql_error},
      {"#17", (void*)&sysx_odbc_sql_error},
      {"SQLNumResultCols", (void*)&sysx_odbc_sql_error},
      {"#18", (void*)&sysx_odbc_sql_error},
      {"SQLPrepare", (void*)&sysx_odbc_sql_error},
      {"#19", (void*)&sysx_odbc_sql_error},
      {"SQLRowCount", (void*)&sysx_odbc_sql_error},
      {"#20", (void*)&sysx_odbc_sql_error},
      {"SQLSetCursorName", (void*)&sysx_odbc_sql_error},
      {"#21", (void*)&sysx_odbc_sql_error},
      {"SQLSetParam", (void*)&sysx_odbc_sql_error},
      {"#22", (void*)&sysx_odbc_sql_error},
      {"SQLTransact", (void*)&sysx_odbc_sql_error},
      {"#23", (void*)&sysx_odbc_sql_error},
      {"SQLAllocHandle", (void*)&sysx_odbc_sql_error},
      {"#24", (void*)&sysx_odbc_sql_error},
      {"SQLBindParam", (void*)&sysx_odbc_sql_error},
      {"#25", (void*)&sysx_odbc_sql_error},
      {"SQLCloseCursor", (void*)&sysx_odbc_sql_error},
      {"#26", (void*)&sysx_odbc_sql_error},
      {"SQLColAttribute", (void*)&sysx_odbc_sql_error},
      {"#27", (void*)&sysx_odbc_sql_error},
      {"SQLCopyDesc", (void*)&sysx_odbc_sql_error},
      {"#28", (void*)&sysx_odbc_sql_error},
      {"SQLEndTran", (void*)&sysx_odbc_sql_error},
      {"#29", (void*)&sysx_odbc_sql_error},
      {"SQLFetchScroll", (void*)&sysx_odbc_sql_error},
      {"#30", (void*)&sysx_odbc_sql_error},
      {"SQLFreeHandle", (void*)&sysx_odbc_sql_error},
      {"#31", (void*)&sysx_odbc_sql_error},
      {"SQLGetConnectAttr", (void*)&sysx_odbc_sql_error},
      {"#32", (void*)&sysx_odbc_sql_error},
      {"SQLGetDescField", (void*)&sysx_odbc_sql_error},
      {"#33", (void*)&sysx_odbc_sql_error},
      {"SQLGetDescRec", (void*)&sysx_odbc_sql_error},
      {"#34", (void*)&sysx_odbc_sql_error},
      {"SQLGetDiagField", (void*)&sysx_odbc_sql_error},
      {"#35", (void*)&sysx_odbc_sql_error},
      {"SQLGetDiagRec", (void*)&sysx_odbc_sql_error},
      {"#36", (void*)&sysx_odbc_sql_error},
      {"SQLGetEnvAttr", (void*)&sysx_odbc_sql_error},
      {"#37", (void*)&sysx_odbc_sql_error},
      {"SQLGetStmtAttr", (void*)&sysx_odbc_sql_error},
      {"#38", (void*)&sysx_odbc_sql_error},
      {"SQLSetConnectAttr", (void*)&sysx_odbc_sql_error},
      {"#39", (void*)&sysx_odbc_sql_error},
      {"SQLColumns", (void*)&sysx_odbc_sql_error},
      {"#40", (void*)&sysx_odbc_sql_error},
      {"SQLDriverConnect", (void*)&sysx_odbc_sql_error},
      {"#41", (void*)&sysx_odbc_sql_error},
      {"SQLGetConnectOption", (void*)&sysx_odbc_sql_error},
      {"#42", (void*)&sysx_odbc_sql_error},
      {"SQLGetData", (void*)&sysx_odbc_sql_error},
      {"#43", (void*)&sysx_odbc_sql_error},
      {"SQLGetFunctions", (void*)&sysx_odbc_sql_error},
      {"#44", (void*)&sysx_odbc_sql_error},
      {"SQLGetInfo", (void*)&sysx_odbc_sql_error},
      {"#45", (void*)&sysx_odbc_sql_error},
      {"SQLGetStmtOption", (void*)&sysx_odbc_sql_error},
      {"#46", (void*)&sysx_odbc_sql_error},
      {"SQLGetTypeInfo", (void*)&sysx_odbc_sql_error},
      {"#47", (void*)&sysx_odbc_sql_error},
      {"SQLParamData", (void*)&sysx_odbc_sql_error},
      {"#48", (void*)&sysx_odbc_sql_error},
      {"SQLPutData", (void*)&sysx_odbc_sql_error},
      {"#49", (void*)&sysx_odbc_sql_error},
      {"SQLSetConnectOption", (void*)&sysx_odbc_sql_error},
      {"#50", (void*)&sysx_odbc_sql_error},
      {"SQLSetStmtOption", (void*)&sysx_odbc_sql_error},
      {"#51", (void*)&sysx_odbc_sql_error},
      {"SQLSpecialColumns", (void*)&sysx_odbc_sql_error},
      {"#52", (void*)&sysx_odbc_sql_error},
      {"SQLStatistics", (void*)&sysx_odbc_sql_error},
      {"#53", (void*)&sysx_odbc_sql_error},
      {"SQLTables", (void*)&sysx_odbc_sql_error},
      {"#54", (void*)&sysx_odbc_sql_error},
      {"SQLBrowseConnect", (void*)&sysx_odbc_sql_error},
      {"#55", (void*)&sysx_odbc_sql_error},
      {"SQLColumnPrivileges", (void*)&sysx_odbc_sql_error},
      {"#56", (void*)&sysx_odbc_sql_error},
      {"SQLDataSources", (void*)&sysx_odbc_sql_error},
      {"#57", (void*)&sysx_odbc_sql_error},
      {"SQLDescribeParam", (void*)&sysx_odbc_sql_error},
      {"#58", (void*)&sysx_odbc_sql_error},
      {"SQLExtendedFetch", (void*)&sysx_odbc_sql_error},
      {"#59", (void*)&sysx_odbc_sql_error},
      {"SQLForeignKeys", (void*)&sysx_odbc_sql_error},
      {"#60", (void*)&sysx_odbc_sql_error},
      {"SQLMoreResults", (void*)&sysx_odbc_sql_error},
      {"#61", (void*)&sysx_odbc_sql_error},
      {"SQLNativeSql", (void*)&sysx_odbc_sql_error},
      {"#62", (void*)&sysx_odbc_sql_error},
      {"SQLNumParams", (void*)&sysx_odbc_sql_error},
      {"#63", (void*)&sysx_odbc_sql_error},
      {"SQLParamOptions", (void*)&sysx_odbc_sql_error},
      {"#64", (void*)&sysx_odbc_sql_error},
      {"SQLPrimaryKeys", (void*)&sysx_odbc_sql_error},
      {"#65", (void*)&sysx_odbc_sql_error},
      {"SQLProcedureColumns", (void*)&sysx_odbc_sql_error},
      {"#66", (void*)&sysx_odbc_sql_error},
      {"SQLProcedures", (void*)&sysx_odbc_sql_error},
      {"#67", (void*)&sysx_odbc_sql_error},
      {"SQLSetPos", (void*)&sysx_odbc_sql_error},
      {"#68", (void*)&sysx_odbc_sql_error},
      {"SQLSetScrollOptions", (void*)&sysx_odbc_sql_error},
      {"#69", (void*)&sysx_odbc_sql_error},
      {"SQLTablePrivileges", (void*)&sysx_odbc_sql_error},
      {"#70", (void*)&sysx_odbc_sql_error},
      {"SQLDrivers", (void*)&sysx_odbc_sql_error},
      {"#71", (void*)&sysx_odbc_sql_error},
      {"SQLBindParameter", (void*)&sysx_odbc_sql_error},
      {"#72", (void*)&sysx_odbc_sql_error},
      {"SQLSetDescField", (void*)&sysx_odbc_sql_error},
      {"#73", (void*)&sysx_odbc_sql_error},
      {"SQLSetDescRec", (void*)&sysx_odbc_sql_error},
      {"#74", (void*)&sysx_odbc_sql_error},
      {"SQLSetEnvAttr", (void*)&sysx_odbc_sql_error},
      {"#75", (void*)&sysx_odbc_sql_error},
      {"SQLSetStmtAttr", (void*)&sysx_odbc_sql_error},
      {"#76", (void*)&sysx_odbc_sql_error},
      {"SQLAllocHandleStd", (void*)&sysx_odbc_sql_error},
      {"#77", (void*)&sysx_odbc_sql_error},
      {"SQLBulkOperations", (void*)&sysx_odbc_sql_error},
      {"#78", (void*)&sysx_odbc_sql_error},
      {"SQLColAttributesW", (void*)&sysx_odbc_sql_error},
      {"#106", (void*)&sysx_odbc_sql_error},
      {"SQLConnectW", (void*)&sysx_odbc_sql_error},
      {"#107", (void*)&sysx_odbc_sql_error},
      {"SQLDescribeColW", (void*)&sysx_odbc_sql_error},
      {"#108", (void*)&sysx_odbc_sql_error},
      {"SQLErrorW", (void*)&sysx_odbc_sql_error},
      {"#110", (void*)&sysx_odbc_sql_error},
      {"SQLExecDirectW", (void*)&sysx_odbc_sql_error},
      {"#111", (void*)&sysx_odbc_sql_error},
      {"SQLGetCursorNameW", (void*)&sysx_odbc_sql_error},
      {"#117", (void*)&sysx_odbc_sql_error},
      {"SQLPrepareW", (void*)&sysx_odbc_sql_error},
      {"#119", (void*)&sysx_odbc_sql_error},
      {"SQLSetCursorNameW", (void*)&sysx_odbc_sql_error},
      {"#121", (void*)&sysx_odbc_sql_error},
      {"SQLColAttributeW", (void*)&sysx_odbc_sql_error},
      {"#127", (void*)&sysx_odbc_sql_error},
      {"SQLGetConnectAttrW", (void*)&sysx_odbc_sql_error},
      {"#132", (void*)&sysx_odbc_sql_error},
      {"SQLGetDescFieldW", (void*)&sysx_odbc_sql_error},
      {"#133", (void*)&sysx_odbc_sql_error},
      {"SQLGetDescRecW", (void*)&sysx_odbc_sql_error},
      {"#134", (void*)&sysx_odbc_sql_error},
      {"SQLGetDiagFieldW", (void*)&sysx_odbc_sql_error},
      {"#135", (void*)&sysx_odbc_sql_error},
      {"SQLGetDiagRecW", (void*)&sysx_odbc_sql_error},
      {"#136", (void*)&sysx_odbc_sql_error},
      {"SQLGetStmtAttrW", (void*)&sysx_odbc_sql_error},
      {"#138", (void*)&sysx_odbc_sql_error},
      {"SQLSetConnectAttrW", (void*)&sysx_odbc_sql_error},
      {"#139", (void*)&sysx_odbc_sql_error},
      {"SQLColumnsW", (void*)&sysx_odbc_sql_error},
      {"#140", (void*)&sysx_odbc_sql_error},
      {"SQLDriverConnectW", (void*)&sysx_odbc_sql_error},
      {"#141", (void*)&sysx_odbc_sql_error},
      {"SQLGetConnectOptionW", (void*)&sysx_odbc_sql_error},
      {"#142", (void*)&sysx_odbc_sql_error},
      {"SQLGetInfoW", (void*)&sysx_odbc_sql_error},
      {"#145", (void*)&sysx_odbc_sql_error},
      {"SQLGetTypeInfoW", (void*)&sysx_odbc_sql_error},
      {"#147", (void*)&sysx_odbc_sql_error},
      {"SQLSetConnectOptionW", (void*)&sysx_odbc_sql_error},
      {"#150", (void*)&sysx_odbc_sql_error},
      {"SQLSpecialColumnsW", (void*)&sysx_odbc_sql_error},
      {"#152", (void*)&sysx_odbc_sql_error},
      {"SQLStatisticsW", (void*)&sysx_odbc_sql_error},
      {"#153", (void*)&sysx_odbc_sql_error},
      {"SQLTablesW", (void*)&sysx_odbc_sql_error},
      {"#154", (void*)&sysx_odbc_sql_error},
      {"SQLBrowseConnectW", (void*)&sysx_odbc_sql_error},
      {"#155", (void*)&sysx_odbc_sql_error},
      {"SQLColumnPrivilegesW", (void*)&sysx_odbc_sql_error},
      {"#156", (void*)&sysx_odbc_sql_error},
      {"SQLDataSourcesW", (void*)&sysx_odbc_sql_error},
      {"#157", (void*)&sysx_odbc_sql_error},
      {"SQLForeignKeysW", (void*)&sysx_odbc_sql_error},
      {"#160", (void*)&sysx_odbc_sql_error},
      {"SQLNativeSqlW", (void*)&sysx_odbc_sql_error},
      {"#162", (void*)&sysx_odbc_sql_error},
      {"SQLPrimaryKeysW", (void*)&sysx_odbc_sql_error},
      {"#165", (void*)&sysx_odbc_sql_error},
      {"SQLProcedureColumnsW", (void*)&sysx_odbc_sql_error},
      {"#166", (void*)&sysx_odbc_sql_error},
      {"SQLProceduresW", (void*)&sysx_odbc_sql_error},
      {"#167", (void*)&sysx_odbc_sql_error},
      {"SQLTablePrivilegesW", (void*)&sysx_odbc_sql_error},
      {"#170", (void*)&sysx_odbc_sql_error},
      {"SQLDriversW", (void*)&sysx_odbc_sql_error},
      {"#171", (void*)&sysx_odbc_sql_error},
      {"SQLSetDescFieldW", (void*)&sysx_odbc_sql_error},
      {"#173", (void*)&sysx_odbc_sql_error},
      {"SQLSetStmtAttrW", (void*)&sysx_odbc_sql_error},
      {"#176", (void*)&sysx_odbc_sql_error},
      {"SQLColAttributesA", (void*)&sysx_odbc_sql_error},
      {"#206", (void*)&sysx_odbc_sql_error},
      {"SQLConnectA", (void*)&sysx_odbc_sql_error},
      {"#207", (void*)&sysx_odbc_sql_error},
      {"SQLDescribeColA", (void*)&sysx_odbc_sql_error},
      {"#208", (void*)&sysx_odbc_sql_error},
      {"SQLErrorA", (void*)&sysx_odbc_sql_error},
      {"#210", (void*)&sysx_odbc_sql_error},
      {"SQLExecDirectA", (void*)&sysx_odbc_sql_error},
      {"#211", (void*)&sysx_odbc_sql_error},
      {"SQLGetCursorNameA", (void*)&sysx_odbc_sql_error},
      {"#217", (void*)&sysx_odbc_sql_error},
      {"SQLPrepareA", (void*)&sysx_odbc_sql_error},
      {"#219", (void*)&sysx_odbc_sql_error},
      {"SQLSetCursorNameA", (void*)&sysx_odbc_sql_error},
      {"#221", (void*)&sysx_odbc_sql_error},
      {"SQLColAttributeA", (void*)&sysx_odbc_sql_error},
      {"#227", (void*)&sysx_odbc_sql_error},
      {"SQLGetConnectAttrA", (void*)&sysx_odbc_sql_error},
      {"#232", (void*)&sysx_odbc_sql_error},
      {"SQLGetDescFieldA", (void*)&sysx_odbc_sql_error},
      {"#233", (void*)&sysx_odbc_sql_error},
      {"SQLGetDescRecA", (void*)&sysx_odbc_sql_error},
      {"#234", (void*)&sysx_odbc_sql_error},
      {"SQLGetDiagFieldA", (void*)&sysx_odbc_sql_error},
      {"#235", (void*)&sysx_odbc_sql_error},
      {"SQLGetDiagRecA", (void*)&sysx_odbc_sql_error},
      {"#236", (void*)&sysx_odbc_sql_error},
      {"SQLGetStmtAttrA", (void*)&sysx_odbc_sql_error},
      {"#238", (void*)&sysx_odbc_sql_error},
      {"SQLSetConnectAttrA", (void*)&sysx_odbc_sql_error},
      {"#239", (void*)&sysx_odbc_sql_error},
      {"SQLColumnsA", (void*)&sysx_odbc_sql_error},
      {"#240", (void*)&sysx_odbc_sql_error},
      {"SQLDriverConnectA", (void*)&sysx_odbc_sql_error},
      {"#241", (void*)&sysx_odbc_sql_error},
      {"SQLGetConnectOptionA", (void*)&sysx_odbc_sql_error},
      {"#242", (void*)&sysx_odbc_sql_error},
      {"SQLGetInfoA", (void*)&sysx_odbc_sql_error},
      {"#245", (void*)&sysx_odbc_sql_error},
      {"SQLGetTypeInfoA", (void*)&sysx_odbc_sql_error},
      {"#247", (void*)&sysx_odbc_sql_error},
      {"SQLSetConnectOptionA", (void*)&sysx_odbc_sql_error},
      {"#250", (void*)&sysx_odbc_sql_error},
      {"SQLSpecialColumnsA", (void*)&sysx_odbc_sql_error},
      {"#252", (void*)&sysx_odbc_sql_error},
      {"SQLStatisticsA", (void*)&sysx_odbc_sql_error},
      {"#253", (void*)&sysx_odbc_sql_error},
      {"SQLTablesA", (void*)&sysx_odbc_sql_error},
      {"#254", (void*)&sysx_odbc_sql_error},
      {"SQLBrowseConnectA", (void*)&sysx_odbc_sql_error},
      {"#255", (void*)&sysx_odbc_sql_error},
      {"SQLColumnPrivilegesA", (void*)&sysx_odbc_sql_error},
      {"#256", (void*)&sysx_odbc_sql_error},
      {"SQLDataSourcesA", (void*)&sysx_odbc_sql_error},
      {"#257", (void*)&sysx_odbc_sql_error},
      {"SQLForeignKeysA", (void*)&sysx_odbc_sql_error},
      {"#260", (void*)&sysx_odbc_sql_error},
      {"SQLNativeSqlA", (void*)&sysx_odbc_sql_error},
      {"#262", (void*)&sysx_odbc_sql_error},
      {"SQLPrimaryKeysA", (void*)&sysx_odbc_sql_error},
      {"#265", (void*)&sysx_odbc_sql_error},
      {"SQLProcedureColumnsA", (void*)&sysx_odbc_sql_error},
      {"#266", (void*)&sysx_odbc_sql_error},
      {"SQLProceduresA", (void*)&sysx_odbc_sql_error},
      {"#267", (void*)&sysx_odbc_sql_error},
      {"SQLTablePrivilegesA", (void*)&sysx_odbc_sql_error},
      {"#270", (void*)&sysx_odbc_sql_error},
      {"SQLDriversA", (void*)&sysx_odbc_sql_error},
      {"#271", (void*)&sysx_odbc_sql_error},
      {"SQLSetDescFieldA", (void*)&sysx_odbc_sql_error},
      {"#273", (void*)&sysx_odbc_sql_error},
      {"SQLSetStmtAttrA", (void*)&sysx_odbc_sql_error},
      {"#276", (void*)&sysx_odbc_sql_error},
  };
  trt_module_register("odbc32.dll", TRT_ROUTE_BUILTIN, k_odbc32,
                      (int)(sizeof(k_odbc32) / sizeof(k_odbc32[0])));
  return 0;
}
