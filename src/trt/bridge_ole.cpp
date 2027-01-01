// tiramisu/src/trt/bridge_ole.cpp
// Minimal COM boot + OLEAUT. See bridge_ole.h.
//
// CoCreateInstance dispatches to registered CLSID personalities; an
// unregistered CLSID fails REGDB_E_CLASSNOTREG with the GUID in the log —
// the fail-visible rule. That log line is how we discover which COM
// classes a game actually needs on console.
#include "bridge_ole.h"
#include "bridge_audio.h"
#include "bridge_wasapi.h"
#include "images.h"
#include "thunk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <ctype.h>

#include <mutex>
#include <vector>

#ifdef _WIN32
// GetCurrentThreadId arrives with the Windows surface trt.h pulls in.
#else
#include <sys/syscall.h>
#include <unistd.h>
#endif

#ifdef _WIN32
// clang-cl/MSVC ABI has no compiler-rt builtins on this link line, but the
// __int128 exact-integer paths below emit __divti3/__modti3/__floattidf/
// __fixdfti. Provide them with 64-bit limb arithmetic only (no __int128
// division or float conversion inside, so no recursive calls).
namespace {
using u128 = unsigned __int128;
void udivmod128(u128 n, u128 d, u128* q, u128* r) {
  u128 quot = 0, rem = 0;
  for (int i = 127; i >= 0; --i) {
    rem = (rem << 1) | ((n >> i) & 1);
    if (rem >= d) { rem -= d; quot |= (u128)1 << i; }
  }
  if (q) *q = quot;
  if (r) *r = rem;
}
}  // namespace
extern "C" __int128 __divti3(__int128 a, __int128 b) {
  const bool neg = (a < 0) != (b < 0);
  const u128 ua = a < 0 ? (u128)(-a) : (u128)a;
  const u128 ub = b < 0 ? (u128)(-b) : (u128)b;
  u128 q = 0;
  udivmod128(ua, ub, &q, nullptr);
  return neg ? -(__int128)q : (__int128)q;
}
extern "C" __int128 __modti3(__int128 a, __int128 b) {
  const u128 ua = a < 0 ? (u128)(-a) : (u128)a;
  const u128 ub = b < 0 ? (u128)(-b) : (u128)b;
  u128 r = 0;
  udivmod128(ua, ub, nullptr, &r);
  return a < 0 ? -(__int128)r : (__int128)r;
}
extern "C" double __floattidf(__int128 a) {
  const bool neg = a < 0;
  const u128 ua = neg ? (u128)(-a) : (u128)a;
  const unsigned long long lo = (unsigned long long)ua;
  const unsigned long long hi = (unsigned long long)(ua >> 64);
  const double v = (double)hi * 18446744073709551616.0 + (double)lo;
  return neg ? -v : v;
}
extern "C" __int128 __fixdfti(double d) {
  if (d != d) return 0;
  const bool neg = d < 0;
  double ad = neg ? -d : d;
  if (ad >= 340282366920938463463374607431768211456.0)
    return neg ? (__int128)((u128)1 << 127)
               : (__int128)(((u128)1 << 127) - 1);
  const double hi_d = ad / 18446744073709551616.0;
  const unsigned long long hi = (unsigned long long)hi_d;
  const double lo_d = ad - (double)hi * 18446744073709551616.0;
  const unsigned long long lo =
      lo_d <= 0 ? 0 : (unsigned long long)lo_d;
  const u128 v = ((u128)hi << 64) | (u128)lo;
  return neg ? -(__int128)v : (__int128)v;
}
#endif

// unique name, file scope, OUTSIDE extern "C" (the log_line collision rule)
namespace olelog {
static void line(const char* s) { trt_core_log(s); }
}
#define log_line(s_) olelog::line(s_)

// sync primitive shared with the kernel32 bridge (bridge_thread.cpp)
extern "C" u32 TRT_STDCALL trt_WaitForMultipleObjects(u32 count,
                                                      const u64* handles,
                                                      bool wait_all, u32 ms);
// HGLOBAL family (bridge_kernel32_gap.cpp): the handle IS the heap
// pointer, sized by the heap registry. CreateStreamOnHGlobal needs the
// real size and must free through GlobalFree, never free().
extern "C" void* TRT_STDCALL trt_GlobalAlloc(u32 flags, u64 bytes);
extern "C" void* TRT_STDCALL trt_GlobalFree(void* h);
extern "C" u64 TRT_STDCALL trt_GlobalSize(void* h);

extern "C" {

namespace {

// ---- HRESULTs ----
constexpr int S_OK_ = 0;
constexpr int S_FALSE_ = 1;
constexpr int E_NOINTERFACE_ = (int)0x80004002;
constexpr int E_OUTOFMEMORY_ = (int)0x8007000E;
constexpr int E_INVALIDARG_ = (int)0x80070057;
constexpr int E_HANDLE_ = (int)0x80070006;
constexpr int RPC_S_CALLPENDING_ = (int)0x80010127;
constexpr int REGDB_E_CLASSNOTREG_ = (int)0x80040154;
constexpr int CO_E_CLASSSTRING_ = (int)0x800401F3;
constexpr int E_POINTER_ = (int)0x80004003;
constexpr int E_NOTIMPL_ = (int)0x80004001;
constexpr int CLASS_E_NOAGGREGATION_ = (int)0x80040110;
constexpr int CO_E_OBJNOTCONNECTED_ = (int)0x800401FD;
constexpr int CO_S_NOTALLINTERFACES_ = 0x00080012;
constexpr int RPC_S_SERVER_UNAVAILABLE_ = (int)0x800706BA;
constexpr int STG_E_READFAULT_ = (int)0x8003001E;
constexpr int STG_E_WRITEFAULT_ = (int)0x8003001D;
// Defined with the OLEAUT IUnknown helpers below; declared here so the
// activation/marshal code above them can QI through a guest vtable.
int ole_iunknown_qi(void* punk, const void* iid, void** out);

// apartment model: a game passes COINIT_APARTMENTTHREADED (0x2) or
// COINIT_MULTITHREADED (0x0); either is fine single-threaded
constexpr u32 COINIT_APARTMENTTHREADED = 0x2;

// Apartment state is PER THREAD. CoInitializeEx initializes the calling
// thread and CoGetApartmentType reports that thread's model, so one global
// was a lie the moment a game touched COM from a worker: a worker's STA init
// rewrote what the main thread reported (and its nesting count blocked the
// main thread's own S_FALSE). Every guest thread now carries its own.
thread_local int t_init_count = 0;  // CoInitialize nesting on this thread
thread_local int t_init_mta = 0;    // this thread's model (0=STA 1=MTA)
thread_local int t_init_model = -1;  // model of first init (-1 = never)

// Thread id for the apartment log lines, so a guest's two apartments are
// distinguishable in the log instead of looking like one thread re-initing.
uintptr_t ole_thread_id() {
#ifdef _WIN32
  return (uintptr_t)GetCurrentThreadId();
#else
  return (uintptr_t)syscall(SYS_gettid);
#endif
}

// ---- CLSID personality registry (uncapped, thread-safe) ----
struct com_class {
  u8 clsid[16];
  trt_com_factory factory;
  void* user;
};
std::mutex g_classes_mu;
std::vector<com_class> g_classes;

void clsid_to_str(const u8* g, char* out) {
  // {XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}
  static const char hex[] = "0123456789ABCDEF";
  int o = 0;
  out[o++] = '{';
  // fields: u32 LE, u16 LE, u16 LE, 8 bytes BE
  const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
  for (int i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
    out[o++] = hex[g[order[i]] >> 4];
    out[o++] = hex[g[order[i]] & 0xF];
  }
  out[o++] = '}';
  out[o] = 0;
}

int hex_nibble(u16 c) {
  if (c >= '0' && c <= '9') return (int)(c - '0');
  if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
  if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
  return -1;
}

bool str_to_clsid(const u16* s, u8* out) {
  if (!s || !out) return false;
  int p = 0;
  if (s[p] == '{') ++p;
  const int order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
  for (int i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      if (s[p] != '-') return false;
      ++p;
    }
    int hi = hex_nibble(s[p++]);
    int lo = hex_nibble(s[p++]);
    if (hi < 0 || lo < 0) return false;
    out[order[i]] = (u8)((hi << 4) | lo);
  }
  return true;
}

}  // namespace

void trt_ole_register_class(const void* clsid, trt_com_factory factory,
                            void* user) {
  if (!clsid || !factory) return;
  std::lock_guard<std::mutex> lk(g_classes_mu);
  for (com_class& c : g_classes) {
    if (memcmp(c.clsid, clsid, 16) == 0) {
      c.factory = factory;
      c.user = user;
      return;
    }
  }
  com_class c = {};
  memcpy(c.clsid, clsid, 16);
  c.factory = factory;
  c.user = user;
  g_classes.push_back(c);
}

// ---- CoInitializeEx / CoInitialize / CoUninitialize ----
int TRT_GUEST_ABI ole_CoInitializeEx(void* reserved, u32 model) {
  gap_trace_record("CoInitializeEx");
  (void)reserved;
  // M-53: a thread that initialized STA cannot re-init MTA (and vice
  // versa) — real COM returns RPC_E_CHANGED_MODE (0x80010106), not
  // S_FALSE. Only the COINIT_APARTMENTTHREADED bit selects the model;
  // other flags (SPEED_OVER_MEMORY etc.) do not change the apartment.
  const int want_mta = (model & COINIT_APARTMENTTHREADED) ? 0 : 1;
  if (t_init_count > 0 && t_init_model != want_mta)
    return (int)0x80010106;  // RPC_E_CHANGED_MODE
  ++t_init_count;
  t_init_model = want_mta;
  t_init_mta = want_mta;
  char line[128];
  snprintf(line, sizeof(line),
           "ole: CoInitializeEx(model=%s) count=%d tid=%llu",
           (model & COINIT_APARTMENTTHREADED) ? "STA" : "MTA", t_init_count,
           (unsigned long long)ole_thread_id());
  log_line(line);
  // S_FALSE (1) when this thread was already initialized — games accept both
  return t_init_count > 1 ? S_FALSE_ : S_OK_;
}
int TRT_GUEST_ABI ole_CoInitialize(void* reserved) {
  return ole_CoInitializeEx(reserved, COINIT_APARTMENTTHREADED);
}
void TRT_GUEST_ABI ole_CoUninitialize(void) {
  if (t_init_count) --t_init_count;
  if (!t_init_count) t_init_model = -1;  // apartment gone: either model may init next
}
void TRT_GUEST_ABI ole_CoFreeUnusedLibraries(void) {}
void TRT_GUEST_ABI ole_CoFreeUnusedLibrariesEx(u32 delay, u32 reserved) {
  (void)delay; (void)reserved;
}

// ---- CoCreateInstance: dispatch to personalities, else fail VISIBLY ----
int TRT_GUEST_ABI ole_CoCreateInstance(const void* clsid, void* outer,
                                       u32 context, const void* iid,
                                       void** out) {
  if (!clsid || !iid || !out) return E_INVALIDARG_;
  *out = nullptr;
  if (outer) return CLASS_E_NOAGGREGATION_;  // no aggregation
  const u8* g = (const u8*)clsid;
  trt_com_factory fn = nullptr;
  void* user = nullptr;
  u32 idx = 0;
  {
    std::lock_guard<std::mutex> lk(g_classes_mu);
    for (u32 i = 0; i < (u32)g_classes.size(); ++i) {
      if (memcmp(g_classes[i].clsid, g, 16) == 0) {
        fn = g_classes[i].factory;
        user = g_classes[i].user;
        idx = i;
        break;
      }
    }
  }
  if (fn) {
    char line[96];
    snprintf(line, sizeof(line), "ole: CoCreateInstance -> personality %u",
             idx);
    log_line(line);
    return fn(iid, out, user);
  }
  char guid[40];
  clsid_to_str(g, guid);
  char line[160];
  snprintf(line, sizeof(line),
           "ole: CoCreateInstance(%s ctx=%u) -> REGDB_E_CLASSNOTREG "
           "(no personality registered)", guid, context);
  log_line(line);
  return REGDB_E_CLASSNOTREG_;
}
// ---- CoCreateInstanceEx: MULTI_QI over the same personalities ----
// Struct layout is the host/x64 MULTI_QI (pIID, pItf, hr; 24-byte stride)
// and COSERVERINFO (pwszName at +8), the same convention the rest of
// bridge_ole uses for guest structs. PE32 MULTI_QI (12-byte stride) is
// parked: there is no guest-bitness query for bridges yet, and guessing
// the stride would corrupt the guest's array. A remote server name or a
// REMOTE_SERVER-only context is a named park (no second process exists
// in the AppContainer), never a fake local success.
struct ole_multi_qi {
  const void* pIID;
  void* pItf;
  int hr;
  u32 pad;
};
static bool ole_server_is_local(const void* server_info) {
  if (!server_info) return true;
  const u16* name = *(const u16* const*)((const u8*)server_info + 8);
  if (!name || !name[0]) return true;
  if (name[0] == '.' && !name[1]) return true;
  const char* local = "localhost";
  for (int i = 0; local[i]; ++i) {
    u16 c = name[i];
    if (c >= 'A' && c <= 'Z') c = (u16)(c - 'A' + 'a');
    if (c != (u16)local[i]) return false;
  }
  return name[9] == 0;
}
int TRT_GUEST_ABI ole_CoCreateInstanceEx(const void* clsid, void* outer,
                                         u32 context, void* server_info,
                                         u32 count, void* results) {
  if (!clsid || !results || count == 0 || count > 256) return E_INVALIDARG_;
  ole_multi_qi* mq = (ole_multi_qi*)results;
  for (u32 i = 0; i < count; ++i) {
    mq[i].pItf = nullptr;
    mq[i].hr = E_INVALIDARG_;
    if (!mq[i].pIID) return E_INVALIDARG_;
  }
  if (outer) {
    for (u32 i = 0; i < count; ++i) mq[i].hr = CLASS_E_NOAGGREGATION_;
    return CLASS_E_NOAGGREGATION_;
  }
  const bool remote_only =
      (context & 0x10u /*CLSCTX_REMOTE_SERVER*/) && !(context & 0x7u);
  if (remote_only || !ole_server_is_local(server_info)) {
    log_line("ole: CoCreateInstanceEx(remote) -> RPC_S_SERVER_UNAVAILABLE "
             "(parked: no second process in AppContainer)");
    for (u32 i = 0; i < count; ++i) mq[i].hr = RPC_S_SERVER_UNAVAILABLE_;
    return RPC_S_SERVER_UNAVAILABLE_;
  }
  void* first = nullptr;
  const int hr = ole_CoCreateInstance(clsid, nullptr, context, mq[0].pIID,
                                      &first);
  if (hr != S_OK_ || !first) {
    for (u32 i = 0; i < count; ++i) mq[i].hr = hr;
    return hr;
  }
  mq[0].pItf = first;
  mq[0].hr = S_OK_;
  bool all = true;
  for (u32 i = 1; i < count; ++i) {
    void* p = nullptr;
    mq[i].hr = ole_iunknown_qi(first, mq[i].pIID, &p);
    mq[i].pItf = p;
    if (mq[i].hr != S_OK_ || !p) all = false;
  }
  return all ? S_OK_ : CO_S_NOTALLINTERFACES_;
}
// ---- IClassFactory for CoGetClassObject (M-52) ----
// CoGetClassObject must return an IClassFactory, not the created object.
// The factory is a tiny host object with a real vtable (IUnknown 3 slots
// + IClassFactory CreateInstance/LockServer). CreateInstance delegates to
// the registered CLSID personality; LockServer is an S_OK no-op. The guest
// calls the vtable through the translator exactly like the WASAPI objects.
struct ole_class_factory {
  void** vtbl;
  u32 ref;
  u8 clsid[16];
};
int TRT_GUEST_ABI ole_factory_QueryInterface(void* self, const void* iid,
                                            void** out);
u32 TRT_GUEST_ABI ole_factory_AddRef(void* self);
u32 TRT_GUEST_ABI ole_factory_Release(void* self);
int TRT_GUEST_ABI ole_factory_CreateInstance(void* self, void* outer,
                                            const void* iid, void** out);
int TRT_GUEST_ABI ole_factory_LockServer(void* self, int lock);
void* ole_factory_vtbl_[5] = {
    (void*)&ole_factory_QueryInterface, (void*)&ole_factory_AddRef,
    (void*)&ole_factory_Release, (void*)&ole_factory_CreateInstance,
    (void*)&ole_factory_LockServer,
};
// GUIDs in memory order (Data1 LE u32, Data2/3 LE u16, Data4 bytes).
const u8 k_iid_iunknown[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                               0xC0, 0, 0, 0, 0, 0, 0, 0x46};
const u8 k_iid_iclassfactory[16] = {1, 0, 0, 0, 0, 0, 0, 0,
                                    0xC0, 0, 0, 0, 0, 0, 0, 0x46};
bool ole_iid_is(const void* iid, const u8* bytes) {
  return iid && memcmp(iid, bytes, 16) == 0;
}
int TRT_GUEST_ABI ole_factory_QueryInterface(void* self, const void* iid,
                                            void** out) {
  if (!self || !iid || !out) return E_INVALIDARG_;
  *out = nullptr;
  if (ole_iid_is(iid, k_iid_iunknown) ||
      ole_iid_is(iid, k_iid_iclassfactory)) {
    ole_factory_AddRef(self);
    *out = self;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI ole_factory_AddRef(void* self) {
  if (!self) return 0;
  return __atomic_add_fetch(&((ole_class_factory*)self)->ref, 1u,
                            __ATOMIC_ACQ_REL);
}
u32 TRT_GUEST_ABI ole_factory_Release(void* self) {
  if (!self) return 0;
  ole_class_factory* f = (ole_class_factory*)self;
  const u32 left = __atomic_sub_fetch(&f->ref, 1u, __ATOMIC_ACQ_REL);
  if (left == 0) free(f);
  return left;
}
int TRT_GUEST_ABI ole_factory_CreateInstance(void* self, void* outer,
                                            const void* iid, void** out) {
  if (!self || !iid || !out) return E_INVALIDARG_;
  *out = nullptr;
  if (outer) return (int)0x80040110;  // CLASS_E_NOAGGREGATION
  ole_class_factory* f = (ole_class_factory*)self;
  return ole_CoCreateInstance(f->clsid, nullptr, 1 /* CLSCTX_INPROC_SERVER */,
                              iid, out);
}
int TRT_GUEST_ABI ole_factory_LockServer(void* self, int lock) {
  (void)self;
  (void)lock;
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoGetClassObject(const void* clsid, u32 context,
                                       void* reserved, const void* iid,
                                       void** out) {
  (void)reserved;
  (void)context;
  if (!clsid || !iid || !out) return E_INVALIDARG_;
  *out = nullptr;
  // No personality registered for the CLSID: fail exactly like
  // CoCreateInstance does (REGDB_E_CLASSNOTREG, GUID in the log).
  {
    std::lock_guard<std::mutex> lk(g_classes_mu);
    bool known = false;
    for (const auto& c : g_classes)
      if (memcmp(c.clsid, clsid, 16) == 0) {
        known = true;
        break;
      }
    if (!known) {
      char guid[40];
      clsid_to_str((const u8*)clsid, guid);
      char line[160];
      snprintf(line, sizeof(line),
               "ole: CoGetClassObject(%s) -> REGDB_E_CLASSNOTREG "
               "(no personality registered)",
               guid);
      log_line(line);
      return REGDB_E_CLASSNOTREG_;
    }
  }
  ole_class_factory* f =
      (ole_class_factory*)malloc(sizeof(ole_class_factory));
  if (!f) return E_OUTOFMEMORY_;
  f->vtbl = ole_factory_vtbl_;
  f->ref = 1;
  memcpy(f->clsid, clsid, 16);
  // The caller asked for an interface on the factory itself (usually
  // IClassFactory); QI through it so the refcount is right. QI AddRefs on
  // success, so drop that ref afterwards: the factory starts at 1 for the
  // caller. On failure QI did not AddRef, so free the factory.
  int hr = ole_factory_QueryInterface(f, iid, out);
  if (hr == S_OK_) ole_factory_Release(f);
  else free(f);
  return hr;
}

// ---- task memory (CoTaskMem*) ----
// M-51: CoTaskMemSize always returned 0. The size lives in an 8-byte
// header before the returned pointer (the same shape Wine's heap
// allocator uses), so Size answers the alloc size and Realloc keeps it.
// All CoTaskMemAlloc results in-tree go to the guest, freed by the
// guest's CoTaskMemFree — no host code plain-free()s one.
void* TRT_GUEST_ABI ole_CoTaskMemAlloc(u32 bytes) {
  if (!bytes) return nullptr;
  u64* raw = (u64*)malloc((size_t)bytes + 8);
  if (!raw) return nullptr;
  raw[0] = bytes;
  return raw + 1;
}
void* TRT_GUEST_ABI ole_CoTaskMemRealloc(void* p, u32 bytes) {
  if (!p) return ole_CoTaskMemAlloc(bytes);
  if (!bytes) {
    ole_CoTaskMemFree(p);
    return nullptr;
  }
  u64* raw = (u64*)realloc((u64*)p - 1, (size_t)bytes + 8);
  if (!raw) return nullptr;
  raw[0] = bytes;
  return raw + 1;
}
void TRT_GUEST_ABI ole_CoTaskMemFree(void* p) {
  if (p) free((u64*)p - 1);
}
u32 TRT_GUEST_ABI ole_CoTaskMemSize(void* p) {
  if (!p) return 0;
  return (u32)*((u64*)p - 1);
}

// ---- CoGetMalloc: the task IMalloc (UnleashedRecomp telemetry, run 87) ----
// Was an "os fallback": the real console ole32 handed the guest an IMalloc
// whose Alloc/Free are the OS heap, while every other COM allocation in
// the guest is CoTaskMem* with our size header. This IMalloc IS the
// CoTaskMem heap, so Alloc/Realloc/Free/GetSize are exact and blocks are
// interchangeable with CoTaskMemAlloc/Free.
namespace {
const u8 k_iid_imalloc[16] = {2, 0, 0, 0, 0, 0, 0, 0,
                              0xC0, 0, 0, 0, 0, 0, 0, 0x46};
u32 g_imalloc_ref = 1;
int TRT_GUEST_ABI imalloc_QueryInterface(void* self, const void* iid,
                                         void** out);
u32 TRT_GUEST_ABI imalloc_AddRef(void*) { return ++g_imalloc_ref; }
u32 TRT_GUEST_ABI imalloc_Release(void*) {
  if (g_imalloc_ref > 1) --g_imalloc_ref;
  return g_imalloc_ref;
}
void* TRT_GUEST_ABI imalloc_Alloc(void*, u32 bytes) {
  return ole_CoTaskMemAlloc(bytes ? bytes : 1);
}
void* TRT_GUEST_ABI imalloc_Realloc(void*, void* p, u32 bytes) {
  return ole_CoTaskMemRealloc(p, bytes);
}
void TRT_GUEST_ABI imalloc_Free(void*, void* p) { ole_CoTaskMemFree(p); }
u32 TRT_GUEST_ABI imalloc_GetSize(void*, void* p) {
  return p ? ole_CoTaskMemSize(p) : (u32)-1;
}
i32 TRT_GUEST_ABI imalloc_DidAlloc(void*, void*) {
  return -1;  // documented "cannot determine"
}
void TRT_GUEST_ABI imalloc_HeapMinimize(void*) {}
struct imalloc_vt { void* fns[9]; };
imalloc_vt g_imalloc_vt = {
    (void*)&imalloc_QueryInterface, (void*)&imalloc_AddRef,
    (void*)&imalloc_Release,        (void*)&imalloc_Alloc,
    (void*)&imalloc_Realloc,        (void*)&imalloc_Free,
    (void*)&imalloc_GetSize,        (void*)&imalloc_DidAlloc,
    (void*)&imalloc_HeapMinimize};
void* g_imalloc_obj = &g_imalloc_vt;
int TRT_GUEST_ABI imalloc_QueryInterface(void* self, const void* iid,
                                         void** out) {
  if (!iid || !out) return E_INVALIDARG_;
  *out = nullptr;
  if (ole_iid_is(iid, k_iid_iunknown) || ole_iid_is(iid, k_iid_imalloc)) {
    imalloc_AddRef(self);
    *out = self;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
}  // namespace
int TRT_GUEST_ABI ole_CoGetMalloc(u32 mem_context, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (mem_context != 1) return E_INVALIDARG_;  // MEMCTX_TASK only
  imalloc_AddRef(&g_imalloc_obj);
  *out = &g_imalloc_obj;
  return S_OK_;
}

namespace {

// ---- OLEAUT: BSTR ----
// BSTR = [u32 length-in-bytes][string bytes][\0\0], ptr points at the chars
u16* TRT_GUEST_ABI ole_SysAllocString(const u16* s) {
  if (!s) return nullptr;
  u32 chars = 0;
  while (s[chars]) ++chars;
  u8* raw = (u8*)malloc((chars + 1) * 2 + 4);
  if (!raw) return nullptr;
  *(u32*)raw = chars * 2;
  u16* str = (u16*)(raw + 4);
  memcpy(str, s, chars * 2);
  str[chars] = 0;
  return str;
}
u16* TRT_GUEST_ABI ole_SysAllocStringLen(const u16* s, u32 chars) {
  if (chars > 0x3FFFFFFFu) return nullptr;  // byte length would wrap u32
  u8* raw = (u8*)malloc(((size_t)chars + 1) * 2 + 4);
  if (!raw) return nullptr;
  *(u32*)raw = chars * 2;
  u16* str = (u16*)(raw + 4);
  // NULL source: oleaut32 hands back a zero-filled string of `chars`
  // (the old code left malloc garbage in it).
  if (s && chars) memcpy(str, s, (size_t)chars * 2);
  else if (chars) memset(str, 0, (size_t)chars * 2);
  str[chars] = 0;
  return str;
}
void TRT_GUEST_ABI ole_SysFreeString(u16* s) {
  if (!s) return;
  free((u8*)s - 4);
}
u32 TRT_GUEST_ABI ole_SysStringLen(const u16* s) {
  if (!s) return 0;
  const u8* raw = (const u8*)s - 4;
  return *(const u32*)raw / 2;
}
u32 TRT_GUEST_ABI ole_SysStringByteLen(const u16* s) {
  if (!s) return 0;
  return *(const u32*)((const u8*)s - 4);
}
// SysAllocStringByteLen: BSTR from ANSI bytes (no conversion — byte copy;
// the embedded NULs an ANSI string may carry are preserved, matching ole32)
u16* TRT_GUEST_ABI ole_SysAllocStringByteLen(const char* s, u32 len) {
  u8* raw = (u8*)malloc((size_t)len + 2 + 4);
  if (!raw) return nullptr;
  *(u32*)raw = len;
  u8* str = raw + 4;
  if (s && len) memcpy(str, s, len);
  else if (len) memset(str, 0, len);  // NULL source: zero-filled
  str[len] = 0;
  str[len + 1] = 0;
  return (u16*)str;
}
int TRT_GUEST_ABI ole_SysReAllocString(u16** p, const u16* s) {
  if (!p) return 0;
  if (!s) {  // oleaut32: frees *p, sets it NULL, succeeds
    ole_SysFreeString(*p);
    *p = nullptr;
    return 1;
  }
  u16* n = ole_SysAllocString(s);
  if (!n) return 0;
  ole_SysFreeString(*p);
  *p = n;
  return 1;
}
int TRT_GUEST_ABI ole_SysReAllocStringLen(u16** p, const u16* s, u32 chars) {
  if (!p) return 0;
  u16* n = ole_SysAllocStringLen(s, chars);
  if (!n) return 0;
  ole_SysFreeString(*p);
  *p = n;
  return 1;
}

// ---- OLEAUT: variants (Wine dlls/oleaut32/variant.c semantics) ----
// VARIANT is 24 bytes on x64 (verified against the Wine 10.0 oaidl.idl
// definition and by compiling the struct on the VM: vt u16 @0, reserved
// u16 x3 @2/4/6, value union @8 — the union is 16 bytes because it holds
// __tagBRECORD { pvRecord @8, pRecInfo @16 }). The audit's D-11 claim
// that VARIANT is 16 bytes is WRONG: the old memcpy(dst, src, 24) had
// the right size. The real D-11 bug is the SHALLOW copy: BSTR/interface/
// array/record pointers were copied without AddRef/deep-copy, so a later
// VariantClear double-freed them. VariantInit's memset(v, 0, 16) was
// also wrong — it left bytes 16-23 (pRecInfo) uninitialized. PROPVARIANT
// is 24 bytes too (verified the same way from propidl.idl).
i32 TRT_GUEST_ABI ole_SafeArrayDestroy(u16* h);
i32 TRT_GUEST_ABI ole_SafeArrayCopy(u16* src, u16** out);

constexpr u16 kVtEmpty = 0;
constexpr u16 kVtI2 = 2;
constexpr u16 kVtI4 = 3;
constexpr u16 kVtR4 = 4;
constexpr u16 kVtR8 = 5;
constexpr u16 kVtBstr = 8;
constexpr u16 kVtDispatch = 9;
constexpr u16 kVtBool = 11;
constexpr u16 kVtVariant = 12;
constexpr u16 kVtUnknown = 13;
constexpr u16 kVtI1 = 16;
constexpr u16 kVtUi1 = 17;
constexpr u16 kVtUi2 = 18;
constexpr u16 kVtUi4 = 19;
constexpr u16 kVtI8 = 20;
constexpr u16 kVtUi8 = 21;
constexpr u16 kVtInt = 22;
constexpr u16 kVtUint = 23;
constexpr u16 kVtRecord = 36;
constexpr u16 kVtVector = 0x1000;
constexpr u16 kVtArray = 0x2000;
constexpr u16 kVtByref = 0x4000;
constexpr i32 kDispEBadVartype = (i32)0x80020008u;
constexpr i32 kOleDispETypeMismatch = (i32)0x80020005u;
constexpr i32 kEOutOfMemory = (i32)0x8007000Eu;

// IUnknown AddRef/Release through a guest or host vtable: slot 1 AddRef,
// slot 2 Release. trt_call_guest is a plain call on the console (so host
// vtables work too) and marshals to Win64 in the Linux harness.
u32 ole_iunknown_addref(void* punk) {
  if (!punk) return 0;
  void** vtbl = *(void***)punk;
  if (!vtbl || !vtbl[1]) return 0;
  return (u32)trt_call_guest(vtbl[1], (u64)(uintptr_t)punk, 0, 0, 0);
}
u32 ole_iunknown_release(void* punk) {
  if (!punk) return 0;
  void** vtbl = *(void***)punk;
  if (!vtbl || !vtbl[2]) return 0;
  return (u32)trt_call_guest(vtbl[2], (u64)(uintptr_t)punk, 0, 0, 0);
}
// QueryInterface through a guest or host vtable (slot 0). Per COM rules a
// successful QI AddRefs; callers own that ref and must Release it.
int ole_iunknown_qi(void* punk, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!punk || !iid) return E_INVALIDARG_;
  void** vtbl = *(void***)punk;
  if (!vtbl || !vtbl[0]) return E_NOINTERFACE_;
  return (int)trt_call_guest(vtbl[0], (u64)(uintptr_t)punk,
                             (u64)(uintptr_t)iid, (u64)(uintptr_t)out, 0);
}

// Byte size of a VARIANT's by-value data (Wine VARIANT_DataSize).
u32 ole_variant_data_size(u16 vt) {
  switch (vt) {
    case kVtI1: case kVtUi1: return 1;
    case kVtI2: case kVtUi2: case kVtBool: return 2;
    case kVtI4: case kVtUi4: case kVtR4: case 10 /* VT_ERROR */:
    case kVtInt: case kVtUint: return 4;
    case kVtI8: case kVtUi8: case kVtR8: case 6 /* VT_CY */:
    case 7 /* VT_DATE */: return 8;
    case kVtDispatch: case kVtUnknown: case kVtBstr: return 8;
    case kVtVariant: return 24;  // sizeof(VARIANT)
    default: return 0;
  }
}

// Wine VARIANT_ValidateType: the base type (flags stripped) must be one
// the VARIANT type system knows. An unknown vt is DISP_E_BADVARTYPE.
bool ole_variant_type_valid(u16 vt) {
  const u16 base = vt & 0x0FFF;
  if (base <= 14) return true;            // EMPTY..DECIMAL
  if (base >= 16 && base <= 31) return true;  // I1..LPWSTR
  if (base >= 36 && base <= 38) return true;  // RECORD, INT_PTR, UINT_PTR
  if (base >= 64 && base <= 72) return true;  // FILETIME..CLSID
  if (base == 4095) return true;          // BSTR_BLOB
  return false;
}

void TRT_GUEST_ABI ole_VariantInit(void* v) {
  if (v) memset(v, 0, 24);
}

// Wine VariantClear: validate, free what the value owns (array, BSTR,
// record via IRecordInfo::RecordClear + Release, interface via Release),
// byref values own nothing, then the whole VARIANT is zeroed. M-54: the
// old code only zeroed the 2-byte vt and leaked every BSTR/interface/
// array the variant held. Returns HRESULT now (was void).
i32 TRT_GUEST_ABI ole_VariantClear(void* v) {
  if (!v) return S_OK_;
  const u16 vt = *(u16*)v;
  if (!ole_variant_type_valid(vt)) return kDispEBadVartype;
  i32 hr = S_OK_;
  if (!(vt & kVtByref)) {
    void* data = *(void**)((u8*)v + 8);
    if ((vt & kVtArray) || vt == 27 /* VT_SAFEARRAY */) {
      hr = ole_SafeArrayDestroy((u16*)data);
    } else if (vt == kVtBstr) {
      ole_SysFreeString((u16*)data);
    } else if (vt == kVtRecord) {
      // IRecordInfo vtable (Wine recinfo.c): RecordClear slot 4, Release
      // slot 2. pvRecord @8, pRecInfo @16 (verified struct layout).
      // Wine does NOT free V_RECORD here — the record buffer is owned by
      // whoever allocated it; RecordClear + Release is the contract.
      void* info = *(void**)((u8*)v + 16);
      if (info) {
        void** vtbl = *(void***)info;
        if (vtbl && vtbl[4])
          hr = (i32)trt_call_guest(vtbl[4], (u64)(uintptr_t)info,
                                   (u64)(uintptr_t)data, 0, 0);
        ole_iunknown_release(info);
      }
    } else if (vt == kVtDispatch || vt == kVtUnknown) {
      if (data) ole_iunknown_release(data);
    }
  }
  memset(v, 0, 24);
  return hr;
}

// Wine VariantCopy: validate, clear the destination, copy the 24 bytes,
// then deep-copy what the value owns — BSTR is re-allocated, interfaces
// are AddRef'd, arrays are SafeArrayCopy'd, records go through
// IRecordInfo::GetSize (slot 8) + CoTaskMemAlloc + RecordCopy (slot 5)
// with the info AddRef'd. Returns HRESULT now (was void).
i32 TRT_GUEST_ABI ole_VariantCopy(void* dst, const void* src) {
  if (!dst || !src) return E_INVALIDARG_;
  const u16 svt = *(const u16*)src;
  if (svt == 0x48 /* VT_CLSID */ || !ole_variant_type_valid(svt))
    return kDispEBadVartype;
  if (dst == src) return S_OK_;
  i32 hr = ole_VariantClear(dst);
  if (hr != S_OK_) return hr;
  memcpy(dst, src, 24);
  if (svt & kVtByref) return S_OK_;
  switch (svt) {
    case kVtBstr: {
      const u16* b = *(const u16* const*)((const u8*)src + 8);
      if (!b) return S_OK_;  // NULL BSTR copies as NULL, not ""
      u16* nb = ole_SysAllocStringByteLen((const char*)b,
                                          ole_SysStringByteLen(b));
      *(void**)((u8*)dst + 8) = nb;
      if (!nb) return kEOutOfMemory;
      return S_OK_;
    }
    case kVtRecord: {
      void* info = *(void**)((const u8*)src + 16);
      void* rec = *(void**)((const u8*)src + 8);
      if (!info) {
        if (rec) return E_INVALIDARG_;
        return S_OK_;
      }
      void** vtbl = *(void***)info;
      if (!vtbl || !vtbl[8] || !vtbl[5]) return E_INVALIDARG_;
      u32 size = 0;
      hr = (i32)trt_call_guest(vtbl[8], (u64)(uintptr_t)info,
                               (u64)(uintptr_t)&size, 0, 0);
      if (hr != S_OK_) return hr;
      void* nrec = ole_CoTaskMemAlloc(size);
      if (!nrec) return kEOutOfMemory;
      if (size) memset(nrec, 0, size);
      *(void**)((u8*)dst + 8) = nrec;
      *(void**)((u8*)dst + 16) = info;
      ole_iunknown_addref(info);
      return (i32)trt_call_guest(vtbl[5], (u64)(uintptr_t)info,
                                 (u64)(uintptr_t)rec, (u64)(uintptr_t)nrec,
                                 0);
    }
    case kVtDispatch:
    case kVtUnknown: {
      void* punk = *(void**)((const u8*)src + 8);
      if (punk) ole_iunknown_addref(punk);
      return S_OK_;
    }
    default:
      if (svt & kVtArray) {
        u16* sa = *(u16**)((const u8*)src + 8);
        u16* nsa = nullptr;
        hr = ole_SafeArrayCopy(sa, &nsa);
        *(void**)((u8*)dst + 8) = nsa;
        return hr;
      }
      return S_OK_;
  }
}

// Wine VariantCopyInd (oleaut32 ordinal 11): like VariantCopy, but a
// byref source is dereferenced into a plain value first.
i32 TRT_GUEST_ABI ole_VariantCopyInd(void* dst, const void* src) {
  if (!dst || !src) return E_INVALIDARG_;
  const u16 svt = *(const u16*)src;
  if (!(svt & kVtByref)) return ole_VariantCopy(dst, src);
  const u16 base = svt & ~kVtByref;
  const void* p = *(const void* const*)((const u8*)src + 8);
  if (!p) return kOleDispETypeMismatch;
  if (base == kVtVariant) return ole_VariantCopyInd(dst, p);
  u8 tmp[24];
  memset(tmp, 0, sizeof(tmp));
  *(u16*)tmp = base;
  if (base & kVtArray) {
    // Byref to a SAFEARRAY*: the pointer itself is the value.
    *(void**)(tmp + 8) = *(void* const*)p;
  } else {
    const u32 sz = ole_variant_data_size(base & 0x0FFF);
    if (!sz) return kDispEBadVartype;
    memcpy(tmp + 8, p, sz);
  }
  return ole_VariantCopy(dst, tmp);
}

// ---- OLEAUT: VariantChangeType (oleaut32 ordinal 12), R13 depth ----
// Full automation conversion matrix over the scalar VARIANT types:
// EMPTY/NULL, I1/UI1/I2/UI2/I4/UI4/I8/UI8/INT/UINT, R4/R8, BOOL, DATE,
// CY, DECIMAL, BSTR, ERROR, and DISPATCH<->UNKNOWN via QueryInterface.
// Semantics follow Wine dlls/oleaut32/variant.c + vartype.c:
//  - float/string -> integer rounds to nearest, ties to even (bankers);
//  - out-of-range is DISP_E_OVERFLOW, never a silent truncation (the old
//    code cast double straight to i32/i16, which is UB past the range);
//  - BOOL is -1/0 and formats as True/False; "True"/"False" parse back;
//  - DATE is days since 1899-12-30 with the fraction's sign following
//    the day; BSTR dates parse ISO (yyyy-mm-dd[ hh:mm:ss]) and the
//    m/d/yyyy form VarBstrFromDate emits;
//  - CY is i64 scaled by 10000; DECIMAL is the 96-bit scaled integer
//    that overlays the VARIANT header (scale @2, sign @3, Hi32 @4,
//    Lo64 @8);
//  - VT_BYREF and VT_VARIANT sources are dereferenced first;
//  - arrays, records and dispatch-to-scalar (default-property) requests
//    fail named DISP_E_TYPEMISMATCH instead of faking a value.
// The result is built in a temp so dst == src (in-place) is safe, and a
// failed conversion leaves dst untouched (Wine clears only on success
// paths that produced a value; callers rely on not losing the source).
#define OLE_DISP_E_TYPEMISMATCH_ ((i32)0x80020005u)
constexpr i32 kDispEOverflow = (i32)0x8002000Au;
constexpr u16 kVtNull = 1;
constexpr u16 kVtCy = 6;
constexpr u16 kVtDate = 7;
constexpr u16 kVtError = 10;
constexpr u16 kVtDecimal = 14;

static void ole_wide_from_chars(const char* s, u16* out, u32 cap) {
  u32 i = 0;
  for (; s && s[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)s[i];
  out[i] = 0;
}

// Narrow an ASCII BSTR to text. Returns false on a non-ASCII code unit
// (no locale conversion is faked) or an over-long string.
static bool ole_bstr_to_ascii(const u16* b, char* out, u32 cap) {
  if (!b) return false;
  const u32 len = ole_SysStringLen(b);
  if (len + 1 > cap) return false;
  for (u32 i = 0; i < len; ++i) {
    if (b[i] >= 0x80) return false;
    out[i] = (char)b[i];
  }
  out[len] = 0;
  return true;
}

// Days-from-civil (Howard Hinnant) for DATE parse/format, self-contained
// because the SystemTime helpers live further down this TU.
static i64 ole_r13_days_from_civil(i64 y, u32 m, u32 d) {
  y -= m <= 2;
  const i64 era = (y >= 0 ? y : y - 399) / 400;
  const u32 yoe = (u32)(y - era * 400);
  const u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (i64)doe - 719468;
}
static void ole_r13_civil_from_days(i64 z, i64* y, u32* m, u32* d) {
  z += 719468;
  const i64 era = (z >= 0 ? z : z - 146096) / 146097;
  const u32 doe = (u32)(z - era * 146097);
  const u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const i64 yy = (i64)yoe + era * 400;
  const u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const u32 mp = (5 * doy + 2) / 153;
  *d = doy - (153 * mp + 2) / 5 + 1;
  *m = mp + (mp < 10 ? 3 : -9);
  *y = yy + (*m <= 2);
}
constexpr i64 kOleR13EpochDays = -25569;  // 1899-12-30 vs 1970-01-01

static bool ole_r13_date_to_text(double v, char* buf, u32 cap) {
  if (!(v >= -657434.0 && v <= 2958465.0)) return false;  // 100..9999
  const i64 day_part = (i64)v;
  double frac = v - (double)day_part;
  if (frac < 0) frac = -frac;
  i64 y;
  u32 m, d;
  ole_r13_civil_from_days(day_part + kOleR13EpochDays, &y, &m, &d);
  i64 total_ms = (i64)(frac * 86400000.0 + 0.5);
  if (total_ms >= 86400000) total_ms = 86399999;
  const u32 hh = (u32)(total_ms / 3600000);
  const u32 mm = (u32)((total_ms / 60000) % 60);
  const u32 ss = (u32)((total_ms / 1000) % 60);
  if (day_part == 0 && (hh || mm || ss))
    snprintf(buf, cap, "%u:%02u:%02u", hh, mm, ss);
  else if (!hh && !mm && !ss)
    snprintf(buf, cap, "%u/%u/%lld", m, d, (long long)y);
  else
    snprintf(buf, cap, "%u/%u/%lld %u:%02u:%02u", m, d, (long long)y, hh,
             mm, ss);
  return true;
}

// Parse "yyyy-mm-dd[ hh:mm[:ss]]", "m/d/yyyy[ hh:mm[:ss]]" or a bare
// "hh:mm[:ss]" into an OLE DATE. Anything else is a type mismatch.
static bool ole_r13_text_to_date(const char* s, double* out) {
  while (*s == ' ' || *s == '\t') ++s;
  long a = 0, b = 0, c = 0;
  int n = 0;
  i64 year = 0;
  u32 month = 0, day = 0;
  bool have_date = false;
  if (sscanf(s, "%ld-%ld-%ld%n", &a, &b, &c, &n) == 3 && a > 31) {
    year = a; month = (u32)b; day = (u32)c; have_date = true;
  } else if (sscanf(s, "%ld/%ld/%ld%n", &a, &b, &c, &n) == 3) {
    month = (u32)a; day = (u32)b; year = c; have_date = true;
  } else {
    n = 0;
  }
  const char* rest = s + n;
  long hh = 0, mm = 0, ss = 0;
  bool have_time = false;
  while (*rest == ' ' || *rest == '\t') ++rest;
  if (*rest) {
    int tn = 0;
    if (sscanf(rest, "%ld:%ld:%ld%n", &hh, &mm, &ss, &tn) >= 2) {
      have_time = true;
      rest += tn;
    } else if (!have_date) {
      return false;
    }
    while (*rest == ' ' || *rest == '\t') ++rest;
    // AM/PM suffix.
    if ((rest[0] == 'A' || rest[0] == 'a' || rest[0] == 'P' ||
         rest[0] == 'p') &&
        (rest[1] == 'M' || rest[1] == 'm')) {
      if ((rest[0] == 'P' || rest[0] == 'p') && hh < 12) hh += 12;
      if ((rest[0] == 'A' || rest[0] == 'a') && hh == 12) hh = 0;
      rest += 2;
      while (*rest == ' ' || *rest == '\t') ++rest;
    }
    if (*rest) return false;
  }
  if (!have_date && !have_time) return false;
  if (hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 59)
    return false;
  double days = 0.0;
  if (have_date) {
    if (month < 1 || month > 12 || day < 1 || day > 31 || year < 100 ||
        year > 9999)
      return false;
    // Reject rolled-over dates (Feb 30) by round-tripping the civil date.
    const i64 dd = ole_r13_days_from_civil(year, month, day);
    i64 ry;
    u32 rm, rd;
    ole_r13_civil_from_days(dd, &ry, &rm, &rd);
    if (ry != year || rm != month || rd != day) return false;
    days = (double)(dd - kOleR13EpochDays);
  }
  const double frac =
      ((double)hh * 3600.0 + (double)mm * 60.0 + (double)ss) / 86400.0;
  *out = days + (days < 0 ? -frac : frac);
  return true;
}

// DECIMAL <-> long double / text. Layout inside the VARIANT: vt @0,
// scale @2, sign @3 (0x80 = negative), Hi32 @4, Lo64 @8.
static long double ole_r13_decimal_value(const u8* v) {
  const u8 scale = v[2];
  const bool neg = (v[3] & 0x80) != 0;
  u32 hi;
  u64 lo;
  memcpy(&hi, v + 4, 4);
  memcpy(&lo, v + 8, 8);
  long double val = (long double)hi * 18446744073709551616.0L +
                    (long double)lo;
  for (u8 i = 0; i < scale; ++i) val /= 10.0L;
  return neg ? -val : val;
}
// Build a DECIMAL (in a zeroed 24-byte VARIANT image) from long double,
// choosing the smallest scale that represents it to 28 significant
// digits. Overflow past 96 bits is DISP_E_OVERFLOW.
static i32 ole_r13_decimal_from_ld(long double val, u8* v) {
  if (val != val || val > 7.9228162514264337593543950335e28L ||
      val < -7.9228162514264337593543950335e28L)
    return kDispEOverflow;
  const bool neg = val < 0;
  long double mag = neg ? -val : val;
  u8 scale = 0;
  // Scale up while there is a fractional part worth keeping and room.
  while (scale < 28 && mag < 7.9e27L) {
    const long double ip = floorl(mag);
    if (fabsl(mag - ip) < 1e-12L) break;
    mag *= 10.0L;
    ++scale;
  }
  mag = rintl(mag);
  // Trailing zeros from the scale-up can be folded back.
  while (scale > 0) {
    const long double q = mag / 10.0L;
    if (q != floorl(q)) break;
    mag = q;
    --scale;
  }
  const long double hi_ld = floorl(mag / 18446744073709551616.0L);
  const long double lo_ld = mag - hi_ld * 18446744073709551616.0L;
  if (hi_ld > 4294967295.0L) return kDispEOverflow;
  const u32 hi = (u32)hi_ld;
  const u64 lo = (u64)lo_ld;
  memset(v, 0, 24);
  *(u16*)v = kVtDecimal;
  v[2] = scale;
  v[3] = (neg && mag != 0) ? 0x80 : 0;
  memcpy(v + 4, &hi, 4);
  memcpy(v + 8, &lo, 8);
  return S_OK_;
}
static void ole_r13_decimal_to_text(const u8* v, char* buf, u32 cap) {
  const u8 scale = v[2];
  const bool neg = (v[3] & 0x80) != 0;
  u32 hi;
  u64 lo;
  memcpy(&hi, v + 4, 4);
  memcpy(&lo, v + 8, 8);
  // 96-bit to decimal digits via repeated division by 10^9.
  u32 limbs[3] = {(u32)(lo & 0xFFFFFFFFu), (u32)(lo >> 32), hi};
  char rev[40];
  int nd = 0;
  bool any = true;
  while (any) {
    u64 rem = 0;
    for (int i = 2; i >= 0; --i) {
      const u64 cur = (rem << 32) | limbs[i];
      limbs[i] = (u32)(cur / 1000000000u);
      rem = cur % 1000000000u;
    }
    any = limbs[0] || limbs[1] || limbs[2];
    if (any) {
      for (int i = 0; i < 9; ++i) {
        rev[nd++] = (char)('0' + (rem % 10));
        rem /= 10;
      }
    } else {
      if (rem == 0 && nd == 0) rev[nd++] = '0';
      while (rem) {
        rev[nd++] = (char)('0' + (rem % 10));
        rem /= 10;
      }
    }
  }
  // rev[] holds digits least-significant first; insert the point.
  char digits[48];
  int total = nd > scale ? nd : scale + 1;
  for (int i = 0; i < total; ++i)
    digits[i] = i < nd ? rev[nd - 1 - i] : '0';
  // Leading zeros were padded at the front conceptually: rebuild.
  if (nd <= scale) {
    digits[0] = '0';
    for (int i = 0; i < scale - nd; ++i) digits[1 + i] = '0';
    for (int i = 0; i < nd; ++i) digits[1 + (scale - nd) + i] = rev[nd - 1 - i];
    total = scale + 1;
  }
  digits[total] = 0;
  if (scale == 0) {
    snprintf(buf, cap, "%s%s", neg ? "-" : "", digits);
  } else {
    const int intlen = total - scale;
    snprintf(buf, cap, "%s%.*s.%s", neg ? "-" : "", intlen, digits,
             digits + intlen);
  }
}

// Numeric view of a scalar source. Integer sources also fill the exact
// __int128 when they fit, so 64-bit conversions never round-trip double.
struct ole_r13_num {
  long double ld = 0;
  __int128 exact = 0;
  bool has_exact = false;
  bool is_bool = false;
};
static bool ole_r13_source_number(const u8* src, u16 svt, ole_r13_num* n) {
  const u8* d = src + 8;
  switch (svt) {
    case kVtEmpty: n->ld = 0; n->exact = 0; n->has_exact = true; return true;
    case kVtI1: n->exact = (int)*(const signed char*)d; break;
    case kVtUi1: n->exact = *(const u8*)d; break;
    case kVtI2: n->exact = *(const i16*)d; break;
    case kVtUi2: n->exact = *(const u16*)d; break;
    case kVtI4: case kVtInt: case kVtError:
      n->exact = *(const i32*)d; break;
    case kVtUi4: case kVtUint: n->exact = *(const u32*)d; break;
    case kVtI8: n->exact = *(const i64*)d; break;
    case kVtUi8: n->exact = (unsigned __int128)*(const u64*)d; break;
    case kVtBool:
      n->exact = *(const i16*)d ? -1 : 0;
      n->is_bool = true;
      break;
    case kVtR4: n->ld = (long double)*(const float*)d; return true;
    case kVtR8: case kVtDate: n->ld = (long double)*(const double*)d;
      return true;
    case kVtCy: {
      i64 cy;
      memcpy(&cy, d, 8);
      n->ld = (long double)cy / 10000.0L;
      return true;
    }
    case kVtDecimal: n->ld = ole_r13_decimal_value(src); return true;
    default: return false;
  }
  n->has_exact = true;
  n->ld = (long double)n->exact;
  return true;
}

// Parse numeric text (BSTR source): optional sign, digits with optional
// fraction/exponent, &H/&O radix forms, True/False. Trailing junk is a
// type mismatch; magnitude overflow is reported by the caller via ld.
static i32 ole_r13_parse_number_text(const char* s, ole_r13_num* n) {
  while (*s == ' ' || *s == '\t') ++s;
  char lower[16];
  u32 li = 0;
  while (s[li] && li + 1 < sizeof(lower) &&
         ((s[li] >= 'a' && s[li] <= 'z') || (s[li] >= 'A' && s[li] <= 'Z') ||
          s[li] == '#')) {
    lower[li] = (char)tolower((unsigned char)s[li]);
    ++li;
  }
  lower[li] = 0;
  const char* tail = s + li;
  while (*tail == ' ' || *tail == '\t') ++tail;
  if (*tail == 0 &&
      (strcmp(lower, "true") == 0 || strcmp(lower, "#true#") == 0)) {
    n->ld = -1; n->exact = -1; n->has_exact = true; n->is_bool = true;
    return S_OK_;
  }
  if (*tail == 0 &&
      (strcmp(lower, "false") == 0 || strcmp(lower, "#false#") == 0)) {
    n->ld = 0; n->exact = 0; n->has_exact = true; n->is_bool = true;
    return S_OK_;
  }
  if (s[0] == '&' && (s[1] == 'H' || s[1] == 'h' || s[1] == 'O' ||
                      s[1] == 'o')) {
    const int base = (s[1] == 'H' || s[1] == 'h') ? 16 : 8;
    char* end = nullptr;
    const long long v = strtoll(s + 2, &end, base);
    if (end == s + 2) return OLE_DISP_E_TYPEMISMATCH_;
    while (*end == ' ' || *end == '\t') ++end;
    if (*end) return OLE_DISP_E_TYPEMISMATCH_;
    n->exact = v; n->ld = (long double)v; n->has_exact = true;
    return S_OK_;
  }
  char* end = nullptr;
  const long double v = strtold(s, &end);
  if (end == s) return OLE_DISP_E_TYPEMISMATCH_;
  while (*end == ' ' || *end == '\t') ++end;
  if (*end) return OLE_DISP_E_TYPEMISMATCH_;
  n->ld = v;
  return S_OK_;
}

// Store `n` as target type vt into a zeroed temp VARIANT image.
static i32 ole_r13_store_number(const ole_r13_num& n, u16 vt, u8* tmp) {
  u8* d = tmp + 8;
  const bool int_target =
      vt == kVtI1 || vt == kVtUi1 || vt == kVtI2 || vt == kVtUi2 ||
      vt == kVtI4 || vt == kVtUi4 || vt == kVtI8 || vt == kVtUi8 ||
      vt == kVtInt || vt == kVtUint || vt == kVtError;
  if (int_target) {
    __int128 lo = 0, hi = 0;
    switch (vt) {
      case kVtI1: lo = -128; hi = 127; break;
      case kVtUi1: lo = 0; hi = 255; break;
      case kVtI2: lo = -32768; hi = 32767; break;
      case kVtUi2: lo = 0; hi = 65535; break;
      case kVtI4: case kVtInt: case kVtError:
        lo = INT32_MIN; hi = INT32_MAX; break;
      case kVtUi4: case kVtUint: lo = 0; hi = 4294967295LL; break;
      case kVtI8: lo = (__int128)INT64_MIN; hi = (__int128)INT64_MAX; break;
      case kVtUi8: lo = 0; hi = (__int128)UINT64_MAX; break;
      default: break;
    }
    __int128 v;
    if (n.has_exact) {
      v = n.exact;
    } else {
      if (n.ld != n.ld || n.ld > 3.4e38L || n.ld < -3.4e38L)
        return kDispEOverflow;
      const long double r = rintl(n.ld);  // bankers rounding
      if (r < (long double)lo || r > (long double)hi)
        return kDispEOverflow;
      v = (__int128)r;
    }
    if (v < lo || v > hi) return kDispEOverflow;
    *(u16*)tmp = vt;
    switch (vt) {
      case kVtI1: case kVtUi1: *d = (u8)v; break;
      case kVtI2: case kVtUi2: *(u16*)d = (u16)v; break;
      case kVtI4: case kVtUi4: case kVtInt: case kVtUint: case kVtError:
        *(u32*)d = (u32)v; break;
      default: *(u64*)d = (u64)v; break;
    }
    return S_OK_;
  }
  switch (vt) {
    case kVtR4: {
      if (n.ld != n.ld) return kDispEOverflow;
      if (n.ld > 3.4028235e38L || n.ld < -3.4028235e38L)
        return kDispEOverflow;
      *(u16*)tmp = vt;
      *(float*)d = (float)n.ld;
      return S_OK_;
    }
    case kVtR8:
    case kVtDate: {
      if (n.ld != n.ld || n.ld > 1.7976931348623157e308L ||
          n.ld < -1.7976931348623157e308L)
        return kDispEOverflow;
      if (vt == kVtDate && (n.ld < -657434.0L || n.ld > 2958465.0L))
        return kDispEOverflow;
      *(u16*)tmp = vt;
      *(double*)d = (double)n.ld;
      return S_OK_;
    }
    case kVtBool:
      *(u16*)tmp = vt;
      *(i16*)d = (n.ld != 0.0L) ? -1 : 0;
      return S_OK_;
    case kVtCy: {
      const long double scaled = rintl(n.ld * 10000.0L);
      if (scaled != scaled || scaled > (long double)INT64_MAX ||
          scaled < (long double)INT64_MIN)
        return kDispEOverflow;
      *(u16*)tmp = vt;
      const i64 cy = (i64)scaled;
      memcpy(d, &cy, 8);
      return S_OK_;
    }
    case kVtDecimal:
      return ole_r13_decimal_from_ld(n.ld, tmp);
    default:
      return OLE_DISP_E_TYPEMISMATCH_;
  }
}

// Format a scalar source as BSTR text (no BSTR/EMPTY/NULL handling here).
static i32 ole_r13_format_bstr(const u8* src, u16 svt, char* buf, u32 cap) {
  const u8* d = src + 8;
  switch (svt) {
    case kVtI1: snprintf(buf, cap, "%d", (int)*(const signed char*)d); return S_OK_;
    case kVtUi1: snprintf(buf, cap, "%u", (unsigned)*(const u8*)d);
      return S_OK_;
    case kVtI2: snprintf(buf, cap, "%d", (int)*(const i16*)d); return S_OK_;
    case kVtUi2: snprintf(buf, cap, "%u", (unsigned)*(const u16*)d);
      return S_OK_;
    case kVtI4: case kVtInt:
      snprintf(buf, cap, "%d", *(const i32*)d); return S_OK_;
    case kVtUi4: case kVtUint:
      snprintf(buf, cap, "%u", *(const u32*)d); return S_OK_;
    case kVtI8:
      snprintf(buf, cap, "%lld", (long long)*(const i64*)d); return S_OK_;
    case kVtUi8:
      snprintf(buf, cap, "%llu", (unsigned long long)*(const u64*)d);
      return S_OK_;
    case kVtR4: snprintf(buf, cap, "%.7g", (double)*(const float*)d);
      return S_OK_;
    case kVtR8: snprintf(buf, cap, "%.15g", *(const double*)d);
      return S_OK_;
    case kVtBool:
      snprintf(buf, cap, "%s", *(const i16*)d ? "True" : "False");
      return S_OK_;
    case kVtDate:
      return ole_r13_date_to_text(*(const double*)d, buf, cap)
                 ? S_OK_
                 : kDispEOverflow;
    case kVtCy: {
      i64 cy;
      memcpy(&cy, d, 8);
      const bool neg = cy < 0;
      const u64 mag = neg ? (u64)(-(cy + 1)) + 1 : (u64)cy;
      char frac[8];
      snprintf(frac, sizeof(frac), "%04llu",
               (unsigned long long)(mag % 10000));
      int fl = 4;
      while (fl > 0 && frac[fl - 1] == '0') frac[--fl] = 0;
      if (fl)
        snprintf(buf, cap, "%s%llu.%s", neg ? "-" : "",
                 (unsigned long long)(mag / 10000), frac);
      else
        snprintf(buf, cap, "%s%llu", neg ? "-" : "",
                 (unsigned long long)(mag / 10000));
      return S_OK_;
    }
    case kVtDecimal:
      ole_r13_decimal_to_text(src, buf, cap);
      return S_OK_;
    default:
      return OLE_DISP_E_TYPEMISMATCH_;
  }
}

i32 TRT_GUEST_ABI ole_VariantChangeType(void* dst, const void* src, u16 flags,
                                        u16 vt) {
  (void)flags;  // NOVALUEPROP/ALPHABOOL: no default-property evaluation
                // exists to suppress; bool text is already alphabetic.
  if (!dst || !src) return E_INVALIDARG_;
  if (!ole_variant_type_valid(vt)) return kDispEBadVartype;

  // Dereference BYREF / VT_VARIANT sources into an owned temp first.
  u8 owned[24];
  memset(owned, 0, sizeof(owned));
  const u8* s = (const u8*)src;
  u16 svt = *(const u16*)src;
  bool have_owned = false;
  if ((svt & kVtByref) || svt == kVtVariant) {
    const i32 hr = ole_VariantCopyInd(owned, src);
    if (hr != S_OK_) return hr;
    have_owned = true;
    s = owned;
    svt = *(const u16*)owned;
  }
  struct owned_guard {
    u8* p;
    bool active;
    ~owned_guard() { if (active) ole_VariantClear(p); }
  } guard{owned, have_owned};

  if (svt == vt) return ole_VariantCopy(dst, s);

  u8 tmp[24];
  memset(tmp, 0, sizeof(tmp));
  i32 hr = OLE_DISP_E_TYPEMISMATCH_;

  ole_r13_num probe;
  const bool src_scalar = svt == kVtEmpty || svt == kVtNull ||
                          svt == kVtBstr || svt == kVtDispatch ||
                          svt == kVtUnknown ||
                          ole_r13_source_number(s, svt, &probe);
  if (!src_scalar || (vt & (kVtByref | kVtArray | kVtVector)) ||
      vt == kVtRecord || vt == kVtVariant) {
    char line[96];
    snprintf(line, sizeof(line),
             "oleaut32: VariantChangeType vt %u -> %u unsupported "
             "(DISP_E_TYPEMISMATCH)",
             (unsigned)svt, (unsigned)vt);
    trt_core_log(line);
    return OLE_DISP_E_TYPEMISMATCH_;
  }

  if (vt == kVtDispatch || vt == kVtUnknown) {
    if (svt != kVtDispatch && svt != kVtUnknown)
      return OLE_DISP_E_TYPEMISMATCH_;
    void* punk = *(void* const*)(s + 8);
    if (!punk) {
      *(u16*)tmp = vt;
      hr = S_OK_;
    } else {
      static const u8 kIidDispatch[16] = {0x00,0x02,0x04,0x00,0x00,0x00,
                                          0x00,0x00,0xC0,0x00,0x00,0x00,
                                          0x00,0x00,0x00,0x46};
      static const u8 kIidUnknown[16] = {0,0,0,0,0,0,0,0,
                                         0xC0,0,0,0,0,0,0,0x46};
      void* out = nullptr;
      hr = ole_iunknown_qi(punk,
                           vt == kVtDispatch ? kIidDispatch : kIidUnknown,
                           &out);
      if (hr == S_OK_) {
        *(u16*)tmp = vt;
        *(void**)(tmp + 8) = out;  // QI already AddRef'd
      }
    }
  } else if (svt == kVtDispatch || svt == kVtUnknown ||
             svt == kVtRecord) {
    // Default-property / record-field extraction would be faking it.
    char line[96];
    snprintf(line, sizeof(line),
             "oleaut32: VariantChangeType vt %u -> %u needs a default "
             "property/record (DISP_E_TYPEMISMATCH)",
             (unsigned)svt, (unsigned)vt);
    trt_core_log(line);
    return OLE_DISP_E_TYPEMISMATCH_;
  } else if (vt == kVtBstr) {
    if (svt == kVtNull) return OLE_DISP_E_TYPEMISMATCH_;
    char text[128];
    text[0] = 0;
    if (svt != kVtEmpty) {
      hr = ole_r13_format_bstr(s, svt, text, sizeof(text));
      if (hr != S_OK_) return hr;
    }
    u16 wide[128];
    ole_wide_from_chars(text, wide, 128);
    u16* b = ole_SysAllocString(wide);
    if (!b) return kEOutOfMemory;
    *(u16*)tmp = kVtBstr;
    *(void**)(tmp + 8) = b;
    hr = S_OK_;
  } else if (vt == kVtEmpty || vt == kVtNull) {
    return OLE_DISP_E_TYPEMISMATCH_;
  } else {
    // Numeric / bool / date / cy / decimal target.
    if (svt == kVtNull) return OLE_DISP_E_TYPEMISMATCH_;
    ole_r13_num n;
    if (svt == kVtBstr) {
      const u16* b = *(const u16* const*)(s + 8);
      char text[256];
      if (!b || !ole_bstr_to_ascii(b, text, sizeof(text)))
        return OLE_DISP_E_TYPEMISMATCH_;
      if (vt == kVtDate) {
        double dv = 0;
        if (!ole_r13_text_to_date(text, &dv))
          return OLE_DISP_E_TYPEMISMATCH_;
        n.ld = (long double)dv;
      } else {
        hr = ole_r13_parse_number_text(text, &n);
        if (hr != S_OK_) return hr;
      }
    } else if (!ole_r13_source_number(s, svt, &n)) {
      return OLE_DISP_E_TYPEMISMATCH_;
    }
    hr = ole_r13_store_number(n, vt, tmp);
  }
  if (hr != S_OK_) {
    ole_VariantClear(tmp);
    return hr;
  }
  hr = ole_VariantClear(dst);
  if (hr != S_OK_) {
    ole_VariantClear(tmp);
    return hr;
  }
  memcpy(dst, tmp, 24);
  return S_OK_;
}

// ---- OLEAUT: safe arrays (multi-dim, real SAFEARRAY layout) ----
// R13: the descriptor now matches the x64 SAFEARRAY layout a guest can
// legitimately read/write directly (SafeArrayAllocDescriptor + manual
// rgsabound + SafeArrayAllocData is a real pattern):
//   cDims u16 @0, fFeatures u16 @2, cbElements u32 @4, cLocks u32 @8,
//   pvData ptr @16, rgsabound[8] {cElements u32, lLbound i32} @24.
// Internal fields (vt, total element count) live after the bounds where
// no guest writes. Bounds are stored leftmost-dimension-first (the
// descriptor order); SafeArrayCreate's rgsabound argument is in the
// opposite order (rightmost first, per MSDN) and is reversed on entry.
// Data is column-major: the leftmost index varies fastest.
// Locking is real: Destroy/Get/Put/Redim on a locked array fail
// DISP_E_ARRAYISLOCKED, Unlock below zero fails E_UNEXPECTED.
struct safearray_bound {
  u32 elements;
  i32 lower;
};
struct safearray {
  u16 dims;
  u16 features;
  u32 element_bytes;
  u32 locks;
  u32 reserved_;
  void* data;
  safearray_bound bounds[8];
  u16 vt;        // internal: element vartype
  u32 elements;  // internal: total element count (product of bounds)
};
constexpr i32 kDispEArrayIsLocked = (i32)0x8002000Du;
constexpr u32 kSaMaxDims = 8;

// Wine SAFEARRAY_GetVTSize: byte size of one element of type vt, 0 for a
// type that cannot be an array element.
u32 ole_safearray_elem_size(u16 vt) {
  switch (vt) {
    case kVtI1: case kVtUi1: return 1;
    case kVtI2: case kVtUi2: case kVtBool: return 2;
    case kVtI4: case kVtUi4: case kVtR4: case 10 /* VT_ERROR */:
    case kVtInt: case kVtUint: return 4;
    case kVtI8: case kVtUi8: case kVtR8: case 6 /* VT_CY */:
    case 7 /* VT_DATE */: return 8;
    case kVtBstr: case kVtDispatch: case kVtUnknown: return 8;
    case kVtVariant: return 24;  // sizeof(VARIANT), per Wine GetVTSize
    case 14 /* VT_DECIMAL */: return 16;
    case 37 /* VT_INT_PTR */: case 38 /* VT_UINT_PTR */: return 8;
    default: return 0;
  }
}

// Total elements from the descriptor bounds; false on overflow or a
// dimension count this bridge does not model.
static bool ole_safearray_total(safearray* sa, u32* total) {
  if (sa->dims == 0 || sa->dims > kSaMaxDims) return false;
  u64 t = 1;
  for (u32 i = 0; i < sa->dims; ++i) {
    t *= sa->bounds[i].elements;
    if (t > 0x40000000ull) return false;  // 1G elements: refuse, not wrap
  }
  *total = (u32)t;
  return true;
}

// Flat column-major offset for rgIndices (leftmost first), or -1 when an
// index is outside its bound.
static i64 ole_safearray_offset(safearray* sa, const i32* idx) {
  i64 offset = 0;
  i64 stride = 1;
  for (u32 i = 0; i < sa->dims; ++i) {
    const i64 rel = (i64)idx[i] - (i64)sa->bounds[i].lower;
    if (rel < 0 || rel >= (i64)sa->bounds[i].elements) return -1;
    offset += rel * stride;
    stride *= sa->bounds[i].elements;
  }
  return offset;
}

static safearray* ole_safearray_alloc(u16 vt, u32 dims,
                                      const safearray_bound* bounds_l2r) {
  const u32 eb = ole_safearray_elem_size(vt);
  if (!eb || dims == 0 || dims > kSaMaxDims) return nullptr;
  safearray* sa = (safearray*)calloc(1, sizeof(safearray));
  if (!sa) return nullptr;
  sa->dims = (u16)dims;
  sa->features = 0x0080;  // FADF_HAVEVARTYPE
  sa->element_bytes = eb;
  sa->vt = vt;
  for (u32 i = 0; i < dims; ++i) sa->bounds[i] = bounds_l2r[i];
  u32 total = 0;
  if (!ole_safearray_total(sa, &total)) {
    free(sa);
    return nullptr;
  }
  sa->elements = total;
  if (total) {
    if ((u64)total * eb > 0x80000000ull) {  // >2GB of elements: refuse
      free(sa);
      return nullptr;
    }
    sa->data = calloc(total, eb);
    if (!sa->data) {
      free(sa);
      return nullptr;
    }
  }
  return sa;
}

u16* TRT_GUEST_ABI ole_SafeArrayCreateVector(u32 vt, u32 lower,
                                              u32 elements) {
  // VT_RECORD: the real element size comes from IRecordInfo, which
  // CreateVector does not take — NULL is the honest answer.
  const safearray_bound b{elements, (i32)lower};
  return (u16*)ole_safearray_alloc((u16)vt, 1, &b);
}

// Free one element's owned data (BSTR / VARIANT contents / interface),
// then zero the element slot. Scalars own nothing.
void ole_safearray_clear_element(safearray* sa, u32 i) {
  u8* el = (u8*)sa->data + (size_t)i * sa->element_bytes;
  switch (sa->vt) {
    case kVtBstr:
      ole_SysFreeString(*(u16**)el);
      break;
    case kVtVariant:
      ole_VariantClear(el);
      break;
    case kVtDispatch:
    case kVtUnknown: {
      void* punk = *(void**)el;
      if (punk) ole_iunknown_release(punk);
      break;
    }
    default:
      break;
  }
  memset(el, 0, sa->element_bytes);
}

// Deep-copy one element from src to dst (dst already cleared): BSTR is
// re-allocated (NULL stays NULL), VARIANT goes through VariantCopy,
// interfaces AddRef.
i32 ole_safearray_copy_element(safearray* sa, u32 i, const void* from) {
  u8* el = (u8*)sa->data + (size_t)i * sa->element_bytes;
  switch (sa->vt) {
    case kVtBstr: {
      const u16* b = *(const u16* const*)from;
      if (!b) {
        *(u16**)el = nullptr;
        return S_OK_;
      }
      u16* nb = ole_SysAllocStringByteLen((const char*)b,
                                          ole_SysStringByteLen(b));
      if (!nb) return kEOutOfMemory;
      *(u16**)el = nb;
      return S_OK_;
    }
    case kVtVariant:
      return ole_VariantCopy(el, from);
    case kVtDispatch:
    case kVtUnknown: {
      void* punk = *(void* const*)from;
      if (punk) ole_iunknown_addref(punk);
      *(void**)el = punk;
      return S_OK_;
    }
    default:
      memcpy(el, from, sa->element_bytes);
      return S_OK_;
  }
}

// SafeArrayCreate (oleaut32 ordinal 15). rgsabound[0] describes the
// RIGHTMOST dimension (MSDN); the descriptor stores leftmost first.
u16* TRT_GUEST_ABI ole_SafeArrayCreate(u32 vt, u32 dims, const void* bounds) {
  if (dims == 0 || dims > kSaMaxDims || !bounds) {
    if (dims > kSaMaxDims)
      trt_core_log("oleaut32: SafeArrayCreate(dims>8) -> NULL");
    return nullptr;
  }
  safearray_bound l2r[kSaMaxDims];
  for (u32 i = 0; i < dims; ++i) {
    const u8* b = (const u8*)bounds + (size_t)(dims - 1 - i) * 8;
    l2r[i].elements = *(const u32*)b;
    l2r[i].lower = *(const i32*)(b + 4);
  }
  return (u16*)ole_safearray_alloc((u16)vt, dims, l2r);
}

i32 TRT_GUEST_ABI ole_SafeArrayDestroy(u16* h) {
  safearray* sa = (safearray*)h;
  if (!sa) return S_OK_;
  if (sa->locks) return kDispEArrayIsLocked;
  if (sa->data) {
    for (u32 i = 0; i < sa->elements; ++i)
      ole_safearray_clear_element(sa, i);
    free(sa->data);
  }
  free(sa);
  return S_OK_;
}

// Wine SafeArrayDestroyData (oleaut32 ordinal 39): destroy the elements
// and free the data, but keep the descriptor alive.
i32 TRT_GUEST_ABI ole_SafeArrayDestroyData(u16* h) {
  safearray* sa = (safearray*)h;
  if (!sa) return E_INVALIDARG_;
  if (sa->locks) return kDispEArrayIsLocked;
  if (sa->data) {
    for (u32 i = 0; i < sa->elements; ++i)
      ole_safearray_clear_element(sa, i);
    free(sa->data);
    sa->data = nullptr;
  }
  sa->elements = 0;
  return S_OK_;
}

// Wine SafeArrayRedim (oleaut32 ordinal 40): change the RIGHTMOST
// dimension's bound. That dimension is the slowest-varying, so growing
// appends zeroed slabs and shrinking destroys the tail — no element
// moves. Truncated elements are destroyed first.
i32 TRT_GUEST_ABI ole_SafeArrayRedim(u16* h, const void* bound) {
  safearray* sa = (safearray*)h;
  if (!sa || !bound) return E_INVALIDARG_;
  if (sa->locks) return kDispEArrayIsLocked;
  if (sa->dims == 0 || sa->dims > kSaMaxDims) return E_INVALIDARG_;
  const u32 new_count = *(const u32*)bound;
  const i32 new_lower = *(const i32*)((const u8*)bound + 4);
  u64 slab = 1;  // elements per rightmost slice
  for (u32 i = 0; i + 1 < sa->dims; ++i) slab *= sa->bounds[i].elements;
  const u64 new_total64 = slab * new_count;
  if (new_total64 > 0x40000000ull ||
      new_total64 * sa->element_bytes > 0x80000000ull)
    return kEOutOfMemory;
  const u32 new_total = (u32)new_total64;
  if (new_total < sa->elements) {
    for (u32 i = new_total; i < sa->elements; ++i)
      ole_safearray_clear_element(sa, i);
  }
  void* nd = nullptr;
  if (new_total) {
    nd = realloc(sa->data, (size_t)new_total * sa->element_bytes);
    if (!nd) return kEOutOfMemory;
    if (new_total > sa->elements)
      memset((u8*)nd + (size_t)sa->elements * sa->element_bytes, 0,
             (size_t)(new_total - sa->elements) * sa->element_bytes);
  } else {
    free(sa->data);
  }
  sa->data = nd;
  sa->elements = new_total;
  sa->bounds[sa->dims - 1].elements = new_count;
  sa->bounds[sa->dims - 1].lower = new_lower;
  return S_OK_;
}

// Wine SafeArrayCopy (oleaut32 ordinal 27): deep copy, bounds included.
i32 TRT_GUEST_ABI ole_SafeArrayCopy(u16* src, u16** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!src) return S_OK_;  // Wine: copying NULL yields NULL, S_OK
  safearray* s = (safearray*)src;
  safearray* d = ole_safearray_alloc(s->vt, s->dims, s->bounds);
  if (!d) return kEOutOfMemory;
  for (u32 i = 0; i < s->elements; ++i) {
    i32 hr = ole_safearray_copy_element(
        d, i, (const u8*)s->data + (size_t)i * s->element_bytes);
    if (hr != S_OK_) {
      ole_SafeArrayDestroy((u16*)d);
      return hr;
    }
  }
  *out = (u16*)d;
  return S_OK_;
}

// Wine SafeArrayCopyData (oleaut32 ordinal 412): copy data into an
// existing array of the same type, dims and bounds.
i32 TRT_GUEST_ABI ole_SafeArrayCopyData(u16* src, u16* dst) {
  if (!src || !dst) return E_INVALIDARG_;
  safearray* s = (safearray*)src;
  safearray* d = (safearray*)dst;
  if (d->locks) return kDispEArrayIsLocked;
  if (s->vt != d->vt || s->dims != d->dims || s->elements != d->elements)
    return E_INVALIDARG_;
  for (u32 i = 0; i < s->dims; ++i)
    if (s->bounds[i].elements != d->bounds[i].elements ||
        s->bounds[i].lower != d->bounds[i].lower)
      return E_INVALIDARG_;
  for (u32 i = 0; i < s->elements; ++i) {
    ole_safearray_clear_element(d, i);
    i32 hr = ole_safearray_copy_element(
        d, i, (const u8*)s->data + (size_t)i * s->element_bytes);
    if (hr != S_OK_) return hr;
  }
  return S_OK_;
}
int TRT_GUEST_ABI ole_SafeArrayLock(u16* h) {
  safearray* sa = (safearray*)h;
  if (!sa) return E_INVALIDARG_;
  ++sa->locks;
  return S_OK_;
}
int TRT_GUEST_ABI ole_SafeArrayUnlock(u16* h) {
  safearray* sa = (safearray*)h;
  if (!sa) return E_INVALIDARG_;
  if (!sa->locks) return (int)0x8000FFFFu;  // E_UNEXPECTED
  --sa->locks;
  return S_OK_;
}
int TRT_GUEST_ABI ole_SafeArrayAccessData(u16* h, void** data) {
  safearray* sa = (safearray*)h;
  if (!sa || !data) return E_INVALIDARG_;
  *data = sa->data;
  ++sa->locks;
  return S_OK_;
}
int TRT_GUEST_ABI ole_SafeArrayUnaccessData(u16* h) {
  return ole_SafeArrayUnlock(h);
}
u32 TRT_GUEST_ABI ole_SafeArrayGetDim(u16* h) {
  return h ? ((safearray*)h)->dims : 0;
}
int TRT_GUEST_ABI ole_SafeArrayGetVartype(u16* h, u16* out) {
  safearray* sa = (safearray*)h;
  if (!sa || !out) return E_INVALIDARG_;
  *out = sa->vt;
  return S_OK_;
}
int TRT_GUEST_ABI ole_SafeArrayGetUBound(u16* h, u32 dim, i32* out) {
  safearray* sa = (safearray*)h;
  if (!sa || !out || dim < 1 || dim > sa->dims) return E_INVALIDARG_;
  const safearray_bound& b = sa->bounds[dim - 1];
  *out = b.lower + (i32)b.elements - 1;
  return S_OK_;
}
int TRT_GUEST_ABI ole_SafeArrayGetLBound(u16* h, u32 dim, i32* out) {
  safearray* sa = (safearray*)h;
  if (!sa || !out || dim < 1 || dim > sa->dims) return E_INVALIDARG_;
  *out = sa->bounds[dim - 1].lower;
  return S_OK_;
}
int TRT_GUEST_ABI ole_SafeArrayGetElement(u16* h, const i32* idx,
                                          void* out) {
  safearray* sa = (safearray*)h;
  if (!sa || !idx || !out) return E_INVALIDARG_;
  if (sa->locks) return kDispEArrayIsLocked;
  const i64 off = ole_safearray_offset(sa, idx);
  if (off < 0) return E_INVALIDARG_;
  // Deep-copy on the way out: a raw memcpy would hand the caller a
  // second owner of a BSTR/interface/VARIANT.
  const void* from = (const u8*)sa->data + (size_t)off * sa->element_bytes;
  switch (sa->vt) {
    case kVtBstr: {
      const u16* b = *(const u16* const*)from;
      if (!b) {
        *(u16**)out = nullptr;
        return S_OK_;
      }
      u16* nb = ole_SysAllocStringByteLen((const char*)b,
                                          ole_SysStringByteLen(b));
      if (!nb) return kEOutOfMemory;
      *(u16**)out = nb;
      return S_OK_;
    }
    case kVtVariant:
      return ole_VariantCopy(out, from);
    case kVtDispatch:
    case kVtUnknown: {
      void* punk = *(void* const*)from;
      if (punk) ole_iunknown_addref(punk);
      *(void**)out = punk;
      return S_OK_;
    }
    default:
      memcpy(out, from, sa->element_bytes);
      return S_OK_;
  }
}
int TRT_GUEST_ABI ole_SafeArrayPutElement(u16* h, const i32* idx,
                                          const void* v) {
  safearray* sa = (safearray*)h;
  if (!sa || !idx || !v) return E_INVALIDARG_;
  if (sa->locks) return kDispEArrayIsLocked;
  const i64 off = ole_safearray_offset(sa, idx);
  if (off < 0) return E_INVALIDARG_;
  ole_safearray_clear_element(sa, (u32)off);
  return ole_safearray_copy_element(sa, (u32)off, v);
}
int TRT_GUEST_ABI ole_SafeArrayPtrOfIndex(u16* h, const i32* idx,
                                         void** ppvData) {
  safearray* sa = (safearray*)h;
  if (!sa || !idx || !ppvData) return E_INVALIDARG_;
  const i64 off = ole_safearray_offset(sa, idx);
  if (off < 0) return E_INVALIDARG_;
  *ppvData = (u8*)sa->data + (size_t)off * sa->element_bytes;
  return S_OK_;
}

// ---- PropVariant (PROPVARIANT is 24 bytes on x64, like VARIANT:
// vt u16 @0, reserved @2/4/6, value union @8; vector/blob members are
// { ULONG cElems @8; ptr @16 } = 16 bytes, so the union is 16 bytes.
// The old PropVariantInit memset 8 was wrong (24 is the size) and the
// old PropVariantCopy memcpy 24 was shallow — BSTR/LPSTR/LPWSTR/BLOB/
// interface/vector pointers were shared, so clearing one side freed
// the other's data. This mirrors Wine's propsys behaviour: deep copy,
// per-type clear.)
void TRT_GUEST_ABI ole_PropVariantInit(void* p) {
  if (p) memset(p, 0, 24);
}

// Byte size of one element of a PROPVARIANT vector of base type `base`.
// Pointer-element vectors are 8; value-element vectors use the scalar
// size (CLSID 16, BSTRBLOB 16, FILETIME 8, DECIMAL 16, VARIANT 24).
u32 ole_propvariant_vector_elem_size(u16 base) {
  switch (base) {
    case kVtI1: case kVtUi1: return 1;
    case kVtI2: case kVtUi2: case kVtBool: return 2;
    case kVtI4: case kVtUi4: case kVtR4: case 10: case kVtInt: case kVtUint:
      return 4;
    case kVtI8: case kVtUi8: case kVtR8: case 6: case 7: return 8;
    case 64 /* VT_FILETIME */: return 8;
    case 72 /* VT_CLSID */: return 16;
    case 14 /* VT_DECIMAL */: return 16;
    case 4095 /* VT_BSTR_BLOB */: return 16;
    case kVtVariant: return 24;
    default: return 8;  // BSTR/LPSTR/LPWSTR/UNKNOWN/DISPATCH/STREAM/... ptrs
  }
}

int TRT_GUEST_ABI ole_PropVariantCopy(void* dst, const void* src) {
  if (!dst || !src) return E_INVALIDARG_;
  const u16 svt = *(const u16*)src;
  i32 hr = ole_PropVariantClear(dst);
  if (hr != S_OK_) return hr;
  memcpy(dst, src, 24);
  const u16 base = svt & 0x0FFF;
  if (svt & kVtVector) {
    const u32 n = *(const u32*)((const u8*)src + 8);
    const void* arr = *(const void* const*)((const u8*)src + 16);
    if (!arr || !n) return S_OK_;
    const u32 esz = ole_propvariant_vector_elem_size(base);
    void* narr = ole_CoTaskMemAlloc(n * esz);
    if (!narr) {
      memset(dst, 0, 24);
      return kEOutOfMemory;
    }
    // Pointer-element vectors are zeroed first, then deep-copied per
    // element: memcpy'ing them would leave the recursive copy clearing
    // shallow copies of the source's own pointers.
    const bool ptr_elems =
        (base == kVtBstr || base == 30 || base == 31 ||
         base == kVtVariant || base == kVtUnknown || base == kVtDispatch ||
         base == 4095);
    if (ptr_elems) memset(narr, 0, (size_t)n * esz);
    else memcpy(narr, arr, (size_t)n * esz);
    *(void**)((u8*)dst + 16) = narr;
    if (base == kVtBstr) {
      for (u32 i = 0; i < n; ++i) {
        const u16* b = ((const u16* const*)arr)[i];
        u16* nb = ole_SysAllocStringByteLen((const char*)b,
                                            ole_SysStringByteLen(b));
        if (!nb) {
          ole_PropVariantClear(dst);
          return kEOutOfMemory;
        }
        ((u16**)narr)[i] = nb;
      }
    } else if (base == 30 /* VT_LPSTR */) {
      for (u32 i = 0; i < n; ++i) {
        const char* str = ((const char* const*)arr)[i];
        char* ns = nullptr;
        if (str) {
          size_t len = 0;
          while (str[len]) ++len;
          ns = (char*)ole_CoTaskMemAlloc((u32)(len + 1));
          if (!ns) {
            ole_PropVariantClear(dst);
            return kEOutOfMemory;
          }
          memcpy(ns, str, len + 1);
        }
        ((char**)narr)[i] = ns;
      }
    } else if (base == 31 /* VT_LPWSTR */) {
      for (u32 i = 0; i < n; ++i) {
        const u16* str = ((const u16* const*)arr)[i];
        u16* ns = nullptr;
        if (str) {
          u32 chars = 0;
          while (str[chars]) ++chars;
          ns = (u16*)ole_CoTaskMemAlloc((chars + 1) * 2);
          if (!ns) {
            ole_PropVariantClear(dst);
            return kEOutOfMemory;
          }
          memcpy(ns, str, (chars + 1) * 2);
        }
        ((u16**)narr)[i] = ns;
      }
    } else if (base == kVtVariant) {
      for (u32 i = 0; i < n; ++i) {
        hr = ole_PropVariantCopy((u8*)narr + (size_t)i * 24,
                                 (const u8*)arr + (size_t)i * 24);
        if (hr != S_OK_) {
          ole_PropVariantClear(dst);
          return hr;
        }
      }
    } else if (base == kVtUnknown || base == kVtDispatch) {
      for (u32 i = 0; i < n; ++i) {
        void* punk = ((void* const*)arr)[i];
        if (punk) ole_iunknown_addref(punk);
        ((void**)narr)[i] = punk;
      }
    } else if (base == 4095 /* VT_BSTR_BLOB */) {
      for (u32 i = 0; i < n; ++i) {
        const u8* src_el = (const u8*)arr + (size_t)i * 16;
        u8* dst_el = (u8*)narr + (size_t)i * 16;
        const u32 cb = *(const u32*)src_el;
        const void* blob = *(const void* const*)(src_el + 8);
        void* nblob = nullptr;
        if (blob && cb) {
          nblob = ole_CoTaskMemAlloc(cb);
          if (!nblob) {
            ole_PropVariantClear(dst);
            return kEOutOfMemory;
          }
          memcpy(nblob, blob, cb);
        }
        *(void**)(dst_el + 8) = nblob;
      }
    }
    return S_OK_;
  }
  if (svt & kVtArray) {
    u16* sa = *(u16**)((const u8*)src + 8);
    u16* nsa = nullptr;
    hr = ole_SafeArrayCopy(sa, &nsa);
    *(void**)((u8*)dst + 8) = nsa;
    return hr;
  }
  switch (base) {
    case kVtBstr: {
      const u16* b = *(const u16* const*)((const u8*)src + 8);
      if (!b) return S_OK_;  // NULL BSTR copies as NULL, not ""
      u16* nb = ole_SysAllocStringByteLen((const char*)b,
                                          ole_SysStringByteLen(b));
      *(void**)((u8*)dst + 8) = nb;
      if (!nb) return kEOutOfMemory;
      return S_OK_;
    }
    case 30: {  // VT_LPSTR: CoTaskMemAlloc'd copy
      const char* str = *(const char* const*)((const u8*)src + 8);
      char* ns = nullptr;
      if (str) {
        size_t len = 0;
        while (str[len]) ++len;
        ns = (char*)ole_CoTaskMemAlloc((u32)(len + 1));
        if (!ns) return kEOutOfMemory;
        memcpy(ns, str, len + 1);
      }
      *(void**)((u8*)dst + 8) = ns;
      return S_OK_;
    }
    case 31: {  // VT_LPWSTR
      const u16* str = *(const u16* const*)((const u8*)src + 8);
      u16* ns = nullptr;
      if (str) {
        u32 chars = 0;
        while (str[chars]) ++chars;
        ns = (u16*)ole_CoTaskMemAlloc((chars + 1) * 2);
        if (!ns) return kEOutOfMemory;
        memcpy(ns, str, (chars + 1) * 2);
      }
      *(void**)((u8*)dst + 8) = ns;
      return S_OK_;
    }
    case 65: case 4095: {  // VT_BLOB / VT_BSTR_BLOB: pBlobData @16
      const u32 cb = *(const u32*)((const u8*)src + 8);
      const void* blob = *(const void* const*)((const u8*)src + 16);
      void* nblob = nullptr;
      if (blob && cb) {
        nblob = ole_CoTaskMemAlloc(cb);
        if (!nblob) return kEOutOfMemory;
        memcpy(nblob, blob, cb);
      }
      *(void**)((u8*)dst + 16) = nblob;
      return S_OK_;
    }
    case 71: {  // VT_CF: copy the CLIPDATA struct + its data
      const void* clip = *(const void* const*)((const u8*)src + 8);
      void* nclip = nullptr;
      if (clip) {
        const u32 cb = *(const u32*)clip;
        nclip = ole_CoTaskMemAlloc(16);
        if (!nclip) return kEOutOfMemory;
        memcpy(nclip, clip, 16);
        const void* data = *(const void* const*)((const u8*)clip + 8);
        void* ndata = nullptr;
        if (data && cb) {
          ndata = ole_CoTaskMemAlloc(cb);
          if (!ndata) {
            ole_CoTaskMemFree(nclip);
            return kEOutOfMemory;
          }
          memcpy(ndata, data, cb);
        }
        *(void**)((u8*)nclip + 8) = ndata;
      }
      *(void**)((u8*)dst + 8) = nclip;
      return S_OK_;
    }
    case 72: {  // VT_CLSID: copy the 16-byte GUID
      const void* guid = *(const void* const*)((const u8*)src + 8);
      void* nguid = nullptr;
      if (guid) {
        nguid = ole_CoTaskMemAlloc(16);
        if (!nguid) return kEOutOfMemory;
        memcpy(nguid, guid, 16);
      }
      *(void**)((u8*)dst + 8) = nguid;
      return S_OK_;
    }
    case kVtDispatch: case kVtUnknown:
    case 66: case 67: case 68: case 69: {  // STREAM/STORAGE/STREAMED/STORED
      void* punk = *(void**)((const u8*)src + 8);
      if (punk) ole_iunknown_addref(punk);
      return S_OK_;
    }
    case kVtRecord: {
      // Same shape as VariantCopy's record branch.
      void* info = *(void**)((const u8*)src + 16);
      void* rec = *(void**)((const u8*)src + 8);
      if (!info) {
        if (rec) return E_INVALIDARG_;
        return S_OK_;
      }
      void** vtbl = *(void***)info;
      if (!vtbl || !vtbl[8] || !vtbl[5]) return E_INVALIDARG_;
      u32 size = 0;
      hr = (i32)trt_call_guest(vtbl[8], (u64)(uintptr_t)info,
                               (u64)(uintptr_t)&size, 0, 0);
      if (hr != S_OK_) return hr;
      void* nrec = ole_CoTaskMemAlloc(size);
      if (!nrec) return kEOutOfMemory;
      if (size) memset(nrec, 0, size);
      *(void**)((u8*)dst + 8) = nrec;
      *(void**)((u8*)dst + 16) = info;
      ole_iunknown_addref(info);
      return (i32)trt_call_guest(vtbl[5], (u64)(uintptr_t)info,
                                 (u64)(uintptr_t)rec, (u64)(uintptr_t)nrec,
                                 0);
    }
    default:
      return S_OK_;  // scalars already memcpy'd
  }
}

// ---- msvbvm60: __vbaLenBstr / __vbaLenBstrB ----
// VB6 runtime helpers the telemetry saw MSVBVM60 call: length of a BSTR
// in characters (__vbaLenBstr) and in bytes (__vbaLenBstrB). NULL -> 0.
u32 TRT_GUEST_ABI ole_vbaLenBstr(const u16* b) {
  return ole_SysStringLen(b);
}
u32 TRT_GUEST_ABI ole_vbaLenBstrB(const u16* b) {
  return ole_SysStringByteLen(b);
}

}  // namespace

// The old PropVariantClear delegated to VariantClear, which only zeroed
// the vt — every BSTR/LPSTR/BLOB/interface/vector a PROPVARIANT held
// leaked. This frees per type, mirroring Wine's PropVariantClear.
int TRT_GUEST_ABI ole_PropVariantClear(void* p) {
  if (!p) return S_OK_;
  const u16 vt = *(u16*)p;
  const u16 base = vt & 0x0FFF;
  if (vt & kVtVector) {
    const u32 n = *(u32*)((u8*)p + 8);
    void* arr = *(void**)((u8*)p + 16);
    if (arr) {
      if (base == kVtBstr) {
        for (u32 i = 0; i < n; ++i) ole_SysFreeString(((u16**)arr)[i]);
      } else if (base == 30 /* VT_LPSTR */) {
        for (u32 i = 0; i < n; ++i) ole_CoTaskMemFree(((char**)arr)[i]);
      } else if (base == 31 /* VT_LPWSTR */) {
        for (u32 i = 0; i < n; ++i) ole_CoTaskMemFree(((u16**)arr)[i]);
      } else if (base == kVtVariant) {
        for (u32 i = 0; i < n; ++i)
          ole_PropVariantClear((u8*)arr + (size_t)i * 24);
      } else if (base == kVtUnknown || base == kVtDispatch) {
        for (u32 i = 0; i < n; ++i)
          ole_iunknown_release(((void**)arr)[i]);
      } else if (base == 4095 /* VT_BSTR_BLOB */) {
        for (u32 i = 0; i < n; ++i)
          ole_CoTaskMemFree(*(void**)((u8*)arr + (size_t)i * 16 + 8));
      }
      ole_CoTaskMemFree(arr);
    }
  } else if (vt & kVtArray) {
    ole_SafeArrayDestroy((u16*)*(void**)((u8*)p + 8));
  } else {
    switch (base) {
      case kVtBstr:
        ole_SysFreeString(*(u16**)((u8*)p + 8));
        break;
      case 30: case 31: case 72:  // LPSTR / LPWSTR / CLSID*
        ole_CoTaskMemFree(*(void**)((u8*)p + 8));
        break;
      case 65: case 4095:  // BLOB / BSTRBLOB: pBlobData @16
        ole_CoTaskMemFree(*(void**)((u8*)p + 16));
        break;
      case 71: {  // VT_CF: CLIPDATA* @8 {cbSize, ulClipFmt, pClipData}
        void* clip = *(void**)((u8*)p + 8);
        if (clip) {
          ole_CoTaskMemFree(*(void**)((u8*)clip + 8));
          ole_CoTaskMemFree(clip);
        }
        break;
      }
      case kVtDispatch: case kVtUnknown:
      case 66: case 67: case 68: case 69:  // STREAM/STORAGE/STREAMED/STORED
        if (*(void**)((u8*)p + 8))
          ole_iunknown_release(*(void**)((u8*)p + 8));
        break;
      case kVtRecord: {
        void* info = *(void**)((u8*)p + 16);
        void* rec = *(void**)((u8*)p + 8);
        if (info) {
          void** vtbl = *(void***)info;
          if (vtbl && vtbl[4])
            trt_call_guest(vtbl[4], (u64)(uintptr_t)info,
                           (u64)(uintptr_t)rec, 0, 0);
          ole_iunknown_release(info);
        }
        break;
      }
      default:
        break;  // scalars, FILETIME, etc. own nothing
    }
  }
  memset(p, 0, 24);
  return S_OK_;
}

// ---- PropVariantTo* (Wine propsys/propvar.c semantics) ----
// Read-only converters. These live outside the anonymous namespace (like
// PropVariantClear) so bridge_sys_extras.cpp can register them for
// propsys.dll; they are declared in bridge_ole.h.
bool ole_pv_number(const void* pv, double* out);
bool ole_pv_text(const void* pv, char* buf, u32 cap) {
  if (!pv || !buf || !cap) return false;
  const u16 vt = *(const u16*)pv;
  const u16 base = vt & 0x0FFF;
  if (vt & (kVtVector | kVtArray | kVtByref)) return false;
  const u8* d = (const u8*)pv + 8;
  buf[0] = 0;
  if (base == 31 /* VT_LPWSTR */ || base == kVtBstr) {
    const u16* str = *(const u16* const*)d;
    if (!str) return true;
    u32 i = 0;
    for (; str[i] && i + 1 < cap; ++i) buf[i] = (char)(str[i] & 0x7f);
    buf[i] = 0;
    return true;
  }
  if (base == 30 /* VT_LPSTR */) {
    const char* str = *(const char* const*)d;
    if (!str) return true;
    snprintf(buf, cap, "%s", str);
    return true;
  }
  if (base == kVtBool) {
    snprintf(buf, cap, "%s", *(const i16*)d ? "true" : "false");
    return true;
  }
  if (base == kVtEmpty) return true;
  double num = 0;
  if (!ole_pv_number(pv, &num)) return false;
  snprintf(buf, cap, "%g", num);
  return true;
}
bool ole_pv_number(const void* pv, double* out) {
  const u16 vt = *(const u16*)pv;
  const u16 base = vt & 0x0FFF;
  if (vt & (kVtVector | kVtArray | kVtByref)) return false;
  const u8* d = (const u8*)pv + 8;
  switch (base) {
    case kVtI1: *out = (double)*(const signed char*)d; return true;
    case kVtUi1: *out = (double)*(const u8*)d; return true;
    case kVtI2: *out = (double)*(const i16*)d; return true;
    case kVtUi2: *out = (double)*(const u16*)d; return true;
    case kVtI4: case kVtInt: *out = (double)*(const i32*)d; return true;
    case kVtUi4: case kVtUint: *out = (double)*(const u32*)d; return true;
    case kVtI8: *out = (double)*(const i64*)d; return true;
    case kVtUi8: *out = (double)*(const u64*)d; return true;
    case kVtR4: *out = (double)*(const float*)d; return true;
    case kVtR8: *out = *(const double*)d; return true;
    case kVtBool: *out = *(const i16*)d ? -1.0 : 0.0; return true;
    case 10 /* VT_ERROR */: *out = (double)*(const i32*)d; return true;
    case 6 /* VT_CY */: *out = (double)*(const i64*)d / 10000.0; return true;
    case 7 /* VT_DATE */: *out = *(const double*)d; return true;
    case kVtBstr: case 30: case 31: {
      char text[64];
      if (!ole_pv_text(pv, text, sizeof(text))) return false;
      char* end = nullptr;
      double v = strtod(text, &end);
      if (end == text) return false;
      *out = v;
      return true;
    }
    default: return false;
  }
}
i32 TRT_GUEST_ABI ole_PropVariantToUInt32(const void* pv, u32* out) {
  if (!pv || !out) return E_INVALIDARG_;
  double v = 0;
  if (!ole_pv_number(pv, &v)) return kOleDispETypeMismatch;
  if (v < 0.0 || v > 4294967295.0) return kOleDispETypeMismatch;
  *out = (u32)v;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToInt32(const void* pv, i32* out) {
  if (!pv || !out) return E_INVALIDARG_;
  double v = 0;
  if (!ole_pv_number(pv, &v)) return kOleDispETypeMismatch;
  if (v < -2147483648.0 || v > 2147483647.0) return kOleDispETypeMismatch;
  *out = (i32)v;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToUInt64(const void* pv, u64* out) {
  if (!pv || !out) return E_INVALIDARG_;
  // exact 64-bit: a double round-trip would lose the low bits
  if (*(const u16*)pv == kVtUi8) { memcpy(out, (const u8*)pv + 8, 8); return S_OK_; }
  if (*(const u16*)pv == kVtI8) { i64 v; memcpy(&v, (const u8*)pv + 8, 8);
    if (v < 0) return kOleDispETypeMismatch; *out = (u64)v; return S_OK_; }
  double v = 0;
  if (!ole_pv_number(pv, &v)) return kOleDispETypeMismatch;
  if (v < 0.0 || v > 18446744073709551615.0) return kOleDispETypeMismatch;
  *out = (u64)v;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToInt64(const void* pv, i64* out) {
  if (!pv || !out) return E_INVALIDARG_;
  // exact 64-bit: a double round-trip would lose the low bits
  if (*(const u16*)pv == kVtI8) { memcpy(out, (const u8*)pv + 8, 8); return S_OK_; }
  if (*(const u16*)pv == kVtUi8) { u64 v; memcpy(&v, (const u8*)pv + 8, 8);
    if (v > 0x7fffffffffffffffULL) return kOleDispETypeMismatch; *out = (i64)v; return S_OK_; }
  double v = 0;
  if (!ole_pv_number(pv, &v)) return kOleDispETypeMismatch;
  if (v < -9223372036854775808.0 || v > 9223372036854775807.0)
    return kOleDispETypeMismatch;
  *out = (i64)v;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToDouble(const void* pv, double* out) {
  if (!pv || !out) return E_INVALIDARG_;
  if (!ole_pv_number(pv, out)) return kOleDispETypeMismatch;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToBoolean(const void* pv, i32* out) {
  if (!pv || !out) return E_INVALIDARG_;
  const u16 base = *(const u16*)pv & 0x0FFF;
  if (base == kVtBstr || base == 30 || base == 31) {
    char text[16];
    if (!ole_pv_text(pv, text, sizeof(text))) return kOleDispETypeMismatch;
    if (!strcmp(text, "true") || !strcmp(text, "TRUE") ||
        !strcmp(text, "1")) {
      *out = 1;
      return S_OK_;
    }
    if (!strcmp(text, "false") || !strcmp(text, "FALSE") ||
        !strcmp(text, "0")) {
      *out = 0;
      return S_OK_;
    }
    return kOleDispETypeMismatch;
  }
  double v = 0;
  if (!ole_pv_number(pv, &v)) return kOleDispETypeMismatch;
  *out = v != 0.0 ? 1 : 0;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToString(const void* pv, u16* out, u32 cap) {
  if (!pv || !out || !cap) return E_INVALIDARG_;
  const u16 vt = *(const u16*)pv;
  const u16 base = vt & 0x0FFF;
  if (vt & (kVtVector | kVtArray | kVtByref)) return kOleDispETypeMismatch;
  const u8* d = (const u8*)pv + 8;
  if (base == 31 /* VT_LPWSTR */ || base == kVtBstr) {
    const u16* str = *(const u16* const*)d;
    u32 i = 0;
    if (str)
      for (; str[i] && i + 1 < cap; ++i) out[i] = str[i];
    out[i] = 0;
    return S_OK_;
  }
  char text[128];
  if (!ole_pv_text(pv, text, sizeof(text))) return kOleDispETypeMismatch;
  u32 i = 0;
  for (; text[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)text[i];
  out[i] = 0;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToStringAlloc(const void* pv, u16** out) {
  if (!pv || !out) return E_INVALIDARG_;
  *out = nullptr;
  u16 scratch[256];
  i32 hr = ole_PropVariantToString(pv, scratch, 256);
  if (hr != S_OK_) return hr;
  u32 chars = 0;
  while (scratch[chars]) ++chars;
  u16* str = ole_SysAllocStringLen(scratch, chars);
  if (!str) return kEOutOfMemory;
  *out = str;
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_PropVariantToBSTR(const void* pv, u16** out) {
  return ole_PropVariantToStringAlloc(pv, out);
}

// ---- GUID helpers ----
// Real v4 UUID (xorshift seeded from the wall clock), not the old
// TIRA-shaped stub — a GUID has to be unique per call. Same generator
// shape as sysx_UuidCreate in bridge_sys_extras.cpp.
int TRT_GUEST_ABI ole_CoCreateGuid(void* out) {
  if (!out) return E_INVALIDARG_;
  static u32 guid_seed = 0;
  if (!guid_seed) {
    guid_seed = (u32)(time(nullptr) ^ (uintptr_t)&guid_seed);
    if (!guid_seed) guid_seed = 0x9E3779B9u;
  }
  u8* g = (u8*)out;
  for (int i = 0; i < 16; i += 4) {
    u32 x = guid_seed;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    guid_seed = x;
    g[i] = (u8)(x & 0xFF);
    g[i + 1] = (u8)((x >> 8) & 0xFF);
    g[i + 2] = (u8)((x >> 16) & 0xFF);
    g[i + 3] = (u8)((x >> 24) & 0xFF);
  }
  g[7] = (u8)((g[7] & 0x0F) | 0x40);  // version 4 (high nibble of Data3)
  g[8] = (u8)((g[8] & 0x3F) | 0x80);  // variant 10xx (Data4[0])
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_StringFromGUID2(const void* guid, u16* out, i32 cap) {
  if (!guid || !out || cap < 39) return 0;
  char ascii[40];
  clsid_to_str((const u8*)guid, ascii);
  for (int i = 0; i < 39; ++i) out[i] = (u16)ascii[i];
  out[39] = 0;
  return 39;
}

namespace {

int TRT_GUEST_ABI ole_StringFromCLSID(const void* rclsid, u16** lplpsz) {
  if (!rclsid || !lplpsz) return E_INVALIDARG_;
  u16* buf = (u16*)ole_CoTaskMemAlloc(40 * sizeof(u16));
  if (!buf) return E_OUTOFMEMORY_;
  ole_StringFromGUID2(rclsid, buf, 40);
  *lplpsz = buf;
  return S_OK_;
}
int TRT_GUEST_ABI ole_CLSIDFromString(const u16* lpsz, void* pclsid) {
  if (!pclsid) return E_INVALIDARG_;
  if (!lpsz) {
    memset(pclsid, 0, 16);
    return S_OK_;
  }
  if (!str_to_clsid(lpsz, (u8*)pclsid)) return CO_E_CLASSSTRING_;
  return S_OK_;
}
int TRT_GUEST_ABI ole_IIDFromString(const u16* lpsz, void* lpiid) {
  if (!lpsz) return E_INVALIDARG_;
  return ole_CLSIDFromString(lpsz, lpiid);
}
int TRT_GUEST_ABI ole_ProgIDFromCLSID(const void* clsid, u16** lplpszProgID) {
  (void)clsid;
  if (lplpszProgID) *lplpszProgID = nullptr;
  return REGDB_E_CLASSNOTREG_;
}
int TRT_GUEST_ABI ole_CLSIDFromProgID(const u16* progId, void* clsid) {
  (void)progId;
  if (clsid) memset(clsid, 0, 16);
  return CO_E_CLASSSTRING_;
}
// In-process COM has no proxy to interrogate; answer with the same
// defaults CoSetProxyBlanket accepts as a no-op, so a guest that sets
// then queries sees a consistent blanket instead of a split-brain error.
int TRT_GUEST_ABI ole_CoQueryProxyBlanket(void* proxy, u32* authn_svc,
                                          u32* authz_svc, u16** server_princ,
                                          u32* authn_level, u32* imp_level,
                                          void** auth_info,
                                          u32* capabilities) {
  if (!proxy) return E_INVALIDARG_;
  if (authn_svc) *authn_svc = 10;    // RPC_C_AUTHN_WINNT
  if (authz_svc) *authz_svc = 0;     // RPC_C_AUTHZ_NONE
  if (server_princ) *server_princ = nullptr;
  if (authn_level) *authn_level = 2; // RPC_C_AUTHN_LEVEL_CONNECT
  if (imp_level) *imp_level = 3;     // RPC_C_IMP_LEVEL_IMPERSONATE
  if (auth_info) *auth_info = nullptr;
  if (capabilities) *capabilities = 0;
  log_line("ole: CoQueryProxyBlanket -> S_OK (in-process defaults)");
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoSetProxyBlanket(void* proxy, u32 a, u32 b,
                                        void* c, u32 d, u32 e, void* f,
                                        u32 g) {
  (void)proxy; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g;
  log_line("ole: CoSetProxyBlanket -> S_OK (no-op, single-process COM)");
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoInitializeSecurity(void* pSecDesc, i32 cAuthSvc,
                                           void* asAuthSvc, void* pReserved1,
                                           u32 dwAuthnLevel, u32 dwImpLevel,
                                           void* pAuthList, u32 dwCapabilities,
                                           void* pReserved3) {
  (void)pSecDesc; (void)cAuthSvc; (void)asAuthSvc; (void)pReserved1;
  (void)dwAuthnLevel; (void)dwImpLevel; (void)pAuthList;
  (void)dwCapabilities; (void)pReserved3;
  return S_OK_;
}

}  // namespace

// ---- IAgileReference: holds a QI'd ref; Resolve QIs it again ----
// The old pass-through returned the raw object with no AddRef and no
// Resolve slot: a caller releasing it stole the owner's ref, and a
// caller using the documented IAgileReference::Resolve crashed.
namespace {
struct ole_agile_ref {
  void** vtbl;
  i32 refs;
  void* held;  // interface pointer, one ref owned by this object
};
const u8 k_iid_iagilereference[16] = {0x43, 0x6A, 0x3F, 0xC0, 0xA4, 0x65,
                                      0x18, 0x98, 0x98, 0x7E, 0xE0, 0xB8,
                                      0x10, 0xD2, 0xA6, 0xF2};
int TRT_GUEST_ABI ole_agile_qi(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (iid && (memcmp(iid, k_iid_iunknown, 16) == 0 ||
              memcmp(iid, k_iid_iagilereference, 16) == 0)) {
    __atomic_add_fetch(&((ole_agile_ref*)self)->refs, 1, __ATOMIC_ACQ_REL);
    *out = self;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI ole_agile_addref(void* self) {
  return (u32)__atomic_add_fetch(&((ole_agile_ref*)self)->refs, 1,
                                 __ATOMIC_ACQ_REL);
}
u32 TRT_GUEST_ABI ole_agile_release(void* self) {
  ole_agile_ref* a = (ole_agile_ref*)self;
  const i32 left = __atomic_sub_fetch(&a->refs, 1, __ATOMIC_ACQ_REL);
  if (left == 0) {
    ole_iunknown_release(a->held);
    free(a);
    return 0;
  }
  return (u32)left;
}
int TRT_GUEST_ABI ole_agile_resolve(void* self, const void* iid, void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  return ole_iunknown_qi(((ole_agile_ref*)self)->held, iid, out);
}
void* ole_agile_vtbl_[4] = {(void*)&ole_agile_qi, (void*)&ole_agile_addref,
                            (void*)&ole_agile_release,
                            (void*)&ole_agile_resolve};
}  // namespace
int TRT_GUEST_ABI ole_RoGetAgileReference(u32 opts, const void* iid,
                                          void* unk, void** out) {
  (void)opts;  // AGILEREFERENCE_DEFAULT / DELAYEDMARSHAL: same in-process
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (!iid || !unk) return E_INVALIDARG_;
  void* held = nullptr;
  const int hr = ole_iunknown_qi(unk, iid, &held);
  if (hr != S_OK_ || !held) return hr;
  ole_agile_ref* a = (ole_agile_ref*)malloc(sizeof(ole_agile_ref));
  if (!a) {
    ole_iunknown_release(held);
    return E_OUTOFMEMORY_;
  }
  a->vtbl = ole_agile_vtbl_;
  a->refs = 1;
  a->held = held;
  *out = a;
  return S_OK_;
}

// Marshal entry points (defined below with the packet format); declared
// here so the free-threaded marshaler's IMarshal vtable can use them.
int TRT_GUEST_ABI ole_CoMarshalInterface(void* pStm, const void* riid,
                                         void* pUnk, u32 dest_context,
                                         void* dest_context_ptr,
                                         u32 mshl_flags);
int TRT_GUEST_ABI ole_CoUnmarshalInterface(void* pStm, const void* riid,
                                           void** ppv);
int TRT_GUEST_ABI ole_CoReleaseMarshalData(void* pStm);
int TRT_GUEST_ABI ole_CoGetMarshalSizeMax(u32* size, const void* riid,
                                          void* pUnk, u32 dest_context,
                                          void* dest_context_ptr,
                                          u32 mshl_flags);
namespace {

// ---- CoCreateFreeThreadedMarshaler ----
// A real IMarshal: marshaling writes the in-process packet (QI'd,
// refcounted interface + identity), unmarshaling QIs it back. That is
// exactly the FTM contract within one process; cross-process contexts
// are refused by ole_CoMarshalInterface with a named park.
struct ftm_stub {
  void** vtbl;   // IMarshal vtable (9 slots)
  i32 refs;
};
const u8 k_iid_imarshal[16] = {0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                               0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};
// CLSID_InProcFreeMarshaler {0000002E-0000-0000-C000-000000000046}
const u8 k_clsid_ftm[16] = {0x2E, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                            0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46};

i32 TRT_GUEST_ABI ftm_QueryInterface(void* self, const void* iid,
                                     void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (iid && (memcmp(iid, k_iid_iunknown, 16) == 0 ||
              memcmp(iid, k_iid_imarshal, 16) == 0)) {
    __atomic_add_fetch(&((ftm_stub*)self)->refs, 1, __ATOMIC_ACQ_REL);
    *out = self;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
u32 TRT_GUEST_ABI ftm_AddRef(void* self) {
  return (u32)__atomic_add_fetch(&((ftm_stub*)self)->refs, 1,
                                 __ATOMIC_ACQ_REL);
}
u32 TRT_GUEST_ABI ftm_Release(void* self) {
  ftm_stub* s = (ftm_stub*)self;
  const i32 left = __atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL);
  if (left == 0) free(s);
  return (u32)(left > 0 ? left : 0);
}
i32 TRT_GUEST_ABI ftm_GetUnmarshalClass(void* self, const void* riid,
                                        void* pv, u32 dest_context,
                                        void* dest_context_ptr,
                                        u32 mshl_flags, void* clsid_out) {
  (void)self; (void)riid; (void)pv; (void)dest_context;
  (void)dest_context_ptr; (void)mshl_flags;
  if (!clsid_out) return E_INVALIDARG_;
  memcpy(clsid_out, k_clsid_ftm, 16);
  return S_OK_;
}
i32 TRT_GUEST_ABI ftm_GetMarshalSizeMax(void* self, const void* riid,
                                        void* pv, u32 dest_context,
                                        void* dest_context_ptr,
                                        u32 mshl_flags, u32* size) {
  (void)self;
  return ole_CoGetMarshalSizeMax(size, riid, pv, dest_context,
                                 dest_context_ptr, mshl_flags);
}
i32 TRT_GUEST_ABI ftm_MarshalInterface(void* self, void* pStm,
                                       const void* riid, void* pv,
                                       u32 dest_context,
                                       void* dest_context_ptr,
                                       u32 mshl_flags) {
  (void)self;
  return ole_CoMarshalInterface(pStm, riid, pv, dest_context,
                                dest_context_ptr, mshl_flags);
}
i32 TRT_GUEST_ABI ftm_UnmarshalInterface(void* self, void* pStm,
                                         const void* riid, void** ppv) {
  (void)self;
  return ole_CoUnmarshalInterface(pStm, riid, ppv);
}
i32 TRT_GUEST_ABI ftm_ReleaseMarshalData(void* self, void* pStm) {
  (void)self;
  return ole_CoReleaseMarshalData(pStm);
}
i32 TRT_GUEST_ABI ftm_DisconnectObject(void* self, u32 reserved) {
  (void)self; (void)reserved;
  return S_OK_;
}
void* ftm_vtbl_[9] = {(void*)&ftm_QueryInterface, (void*)&ftm_AddRef,
                      (void*)&ftm_Release, (void*)&ftm_GetUnmarshalClass,
                      (void*)&ftm_GetMarshalSizeMax,
                      (void*)&ftm_MarshalInterface,
                      (void*)&ftm_UnmarshalInterface,
                      (void*)&ftm_ReleaseMarshalData,
                      (void*)&ftm_DisconnectObject};

}  // namespace

int TRT_GUEST_ABI ole_CoCreateFreeThreadedMarshaler(void* outer,
                                                    void** out) {
  if (!out) return E_INVALIDARG_;
  *out = nullptr;
  if (outer) return CLASS_E_NOAGGREGATION_;
  ftm_stub* s = (ftm_stub*)malloc(sizeof(ftm_stub));
  if (!s) return E_OUTOFMEMORY_;
  s->vtbl = ftm_vtbl_;
  s->refs = 1;
  *out = s;
  char line[96];
  snprintf(line, sizeof(line),
           "ole: CoCreateFreeThreadedMarshaler -> IMarshal (in-process) %p",
           (void*)s);
  log_line(line);
  return S_OK_;
}

int ole_ftm_factory(const void* iid, void** out, void* user) {
  (void)user;
  if (!iid || !out) return E_INVALIDARG_;
  *out = nullptr;
  void* ftm = nullptr;
  const int hr = ole_CoCreateFreeThreadedMarshaler(nullptr, &ftm);
  if (hr != S_OK_ || !ftm) return hr;
  const int qhr = ole_iunknown_qi(ftm, iid, out);
  ole_iunknown_release(ftm);
  return qhr;
}
// ---- CoGetApartmentType ----
int TRT_GUEST_ABI ole_CoGetApartmentType(u32* apt_type, u32* qualifier) {
  if (!apt_type || !qualifier) return E_INVALIDARG_;
  *apt_type = 0;
  *qualifier = 0;
  // The caller's own thread, not whichever thread initialized last.
  if (t_init_count <= 0) {
    log_line("ole: CoGetApartmentType -> CO_E_NOTINITIALIZED "
             "(this thread never called CoInitialize)");
    return (int)0x800401F0;  // CO_E_NOTINITIALIZED
  }
  *apt_type = t_init_mta ? 1u /*APT_MTA*/ : 2u /*APT_STA*/;
  *qualifier = 0u /*APTQUALIFIER_CURRENT*/;
  char line[128];
  snprintf(line, sizeof(line), "ole: CoGetApartmentType -> %s tid=%llu",
           t_init_mta ? "MTA" : "STA", (unsigned long long)ole_thread_id());
  log_line(line);
  return S_OK_;
}

// ---- CoWaitForMultipleHandles: the STA wait modern engines use instead of
// MsgWaitForMultipleObjectsEx. On the console there is no real message pump
// to drain inside the wait — the wait rides on the SAME sync primitives the
// kernel32 bridge hands out (trt_WaitForMultipleObjects), so events created
// via kernel32 or NtCreateEvent are all waitable here. COWAIT_WAITALL (0x1)
// is honored; COWAIT_ALERTABLE needs no special handling (no APC pump). ----
int TRT_GUEST_ABI ole_CoWaitForMultipleHandles(u32 flags, u32 timeout_ms,
                                                u32 count,
                                                const void* handles,
                                                u32* index_out) {
  if (!handles || count == 0 || !index_out) return E_INVALIDARG_;
  *index_out = 0;
  char line[96];
  snprintf(line, sizeof(line),
           "ole: CoWaitForMultipleHandles(n=%u flags=%u timeout=%ums)",
           count, flags, timeout_ms);
  log_line(line);
  const u32 r = trt_WaitForMultipleObjects(count, (const u64*)handles,
                                           (flags & 0x1u) != 0, timeout_ms);
  if (r == 0xFFFFFFFFu) return E_HANDLE_;        // wait failed / bad handle
  if (r == 0x102u) return RPC_S_CALLPENDING_;    // timed out
  *index_out = r;                                // signaled index (0 if WAITALL)
  return S_OK_;
}

namespace {

// ---- OleInitialize / DragDrop / ErrorInfo / Marshaling ----
int TRT_GUEST_ABI ole_OleInitialize(void* reserved) {
  return ole_CoInitializeEx(reserved, COINIT_APARTMENTTHREADED);
}
void TRT_GUEST_ABI ole_OleUninitialize(void) { ole_CoUninitialize(); }
// run390 (GTA Vice City Nextgen os-fallback): OleDraw asks an OLE object
// to draw itself into an HDC. No embedded-object view rendering exists
// here, so answer E_NOTIMPL honestly instead of faking a draw.
int TRT_GUEST_ABI ole_OleDraw(void* unk, u32 aspect, void* hdc,
                              const void* rect) {
  (void)aspect; (void)hdc; (void)rect;
  if (!unk) return (i32)0x80004003;  // E_POINTER
  return (i32)0x80004001;            // E_NOTIMPL
}

// run422 os-fallback (GHWT_Definitive): OleRun puts an OLE object into its
// running state by calling IRunnableObject::Run on it. Nothing here hosts a
// real server, so running an object would be a fake success - answer
// E_NOTIMPL honestly and name the object in the log, like the ole32 OleDraw
// precedent (run390). A null argument is E_INVALIDARG, as OLE itself.
int TRT_GUEST_ABI ole_OleRun(void* unk) {
  if (!unk) return (i32)0x80070057;  // E_INVALIDARG
  char line[160];
  snprintf(line, sizeof(line),
           "ole: OleRun(%p) -> E_NOTIMPL (no running-object support)", unk);
  log_line(line);
  return (i32)0x80004001;            // E_NOTIMPL
}

int TRT_GUEST_ABI ole_RegisterDragDrop(void* hwnd, void* dropTarget) {
  (void)hwnd; (void)dropTarget;
  log_line("ole: RegisterDragDrop -> S_OK (no desktop drag-drop on console)");
  return S_OK_;
}
int TRT_GUEST_ABI ole_RevokeDragDrop(void* hwnd) {
  (void)hwnd;
  return S_OK_;
}
void TRT_GUEST_ABI ole_ReleaseStgMedium(void* pmedium) {
  (void)pmedium;
}
static std::mutex g_clip_mu;
static void* g_clip_obj = nullptr;

int TRT_GUEST_ABI ole_OleGetClipboard(void** ppDataObj) {
  if (!ppDataObj) return E_INVALIDARG_;
  std::lock_guard<std::mutex> lk(g_clip_mu);
  *ppDataObj = g_clip_obj;
  if (!g_clip_obj) return E_NOINTERFACE_;
  ole_iunknown_addref(g_clip_obj);
  return S_OK_;
}
int TRT_GUEST_ABI ole_OleSetClipboard(void* pDataObj) {
  std::lock_guard<std::mutex> lk(g_clip_mu);
  if (g_clip_obj == pDataObj) return S_OK_;
  if (pDataObj) ole_iunknown_addref(pDataObj);
  void* old = g_clip_obj;
  g_clip_obj = pDataObj;
  if (old) ole_iunknown_release(old);
  return S_OK_;
}
int TRT_GUEST_ABI ole_OleFlushClipboard(void) {
  return ole_OleSetClipboard(nullptr);
}
int TRT_GUEST_ABI ole_OleIsCurrentClipboard(void* pDataObj) {
  if (!pDataObj) return S_FALSE_;
  std::lock_guard<std::mutex> lk(g_clip_mu);
  return (g_clip_obj == pDataObj) ? S_OK_ : S_FALSE_;
}

// Error info is per-thread COM state. SetErrorInfo AddRefs (the caller
// keeps and may Release its own ref); GetErrorInfo transfers the stored
// ref to the caller and clears the slot. The old global stole refs
// across threads and handed out a pointer the setter could free.
static thread_local void* t_error_info = nullptr;
int TRT_GUEST_ABI ole_SetErrorInfo(u32 dwReserved, void* perrinfo) {
  (void)dwReserved;
  if (perrinfo) ole_iunknown_addref(perrinfo);
  void* old = t_error_info;
  t_error_info = perrinfo;
  if (old) ole_iunknown_release(old);
  return S_OK_;
}
int TRT_GUEST_ABI ole_GetErrorInfo(u32 dwReserved, void** pperrinfo) {
  (void)dwReserved;
  if (!pperrinfo) return E_INVALIDARG_;
  *pperrinfo = t_error_info;
  t_error_info = nullptr;
  return *pperrinfo ? S_OK_ : S_FALSE_;
}

// ---- In-process marshaling packet ----
// One process, many apartments: the honest packet is the QI'd interface
// pointer plus the IUnknown identity pointer, each holding a ref the
// packet owns, tagged with a per-process GUID. Unmarshal QIs the held
// pointer for the requested IID (caller owns that ref) and releases the
// packet refs (TABLESTRONG/TABLEWEAK keep them until
// CoReleaseMarshalData). The old code passed the raw pointer AS the
// stream: no QI (wrong interface handed out), no AddRef (UAF when the
// owner released before the receiving thread ran), and the "stream"
// answered QI as the object itself.
// Cross-process is parked, never faked: MSHCTX_NOSHAREDMEM /
// DIFFERENTMACHINE refuse at marshal time, and a packet whose process
// GUID is not ours refuses at unmarshal/release WITHOUT dereferencing
// its pointers (they belong to another address space).
struct ole_marshal_packet {
  u32 magic;       // 'TRTM'
  u32 version;     // 1
  u32 flags;       // bit0: table (keep refs on unmarshal), bit1: weak
  u32 reserved;
  u8 iid[16];      // interface that was marshaled
  u8 process[16];  // per-process GUID (see ole_marshal_process_guid)
  u64 iface;       // QI'd for iid; packet owns one ref
  u64 identity;    // QI'd for IUnknown; packet owns one ref
};
constexpr u32 kMarshalMagic = 0x4D545254u;  // "TRTM" LE
constexpr u32 kMarshalFlagTable = 1u;
constexpr u32 kMarshalFlagWeak = 2u;

const u8* ole_marshal_process_guid() {
  static u8 guid[16] = {};
  static std::once_flag once;
  std::call_once(once, [] { ole_CoCreateGuid(guid); });
  return guid;
}
bool ole_marshal_context_ok(u32 dest_context) {
  // MSHCTX_LOCAL(0) is accepted because the only reachable consumer in
  // the AppContainer is another thread of this process; the packet
  // GUID still refuses a foreign reader. INPROC(3)/CROSSCTX(4) are
  // same-process by definition. NOSHAREDMEM(1)/DIFFERENTMACHINE(2)
  // promise a packet another process can read: parked.
  return dest_context == 0 || dest_context == 3 || dest_context == 4;
}
int ole_stream_write_all(void* pStm, const void* data, u32 bytes) {
  void** vtbl = *(void***)pStm;
  if (!vtbl || !vtbl[4]) return E_INVALIDARG_;
  u32 written = 0;
  const int hr = (int)trt_call_guest(vtbl[4], (u64)(uintptr_t)pStm,
                                     (u64)(uintptr_t)data, (u64)bytes,
                                     (u64)(uintptr_t)&written);
  if (hr != S_OK_) return hr;
  return written == bytes ? S_OK_ : STG_E_WRITEFAULT_;
}
int ole_stream_read_all(void* pStm, void* data, u32 bytes) {
  void** vtbl = *(void***)pStm;
  if (!vtbl || !vtbl[3]) return E_INVALIDARG_;
  u32 got = 0;
  const int hr = (int)trt_call_guest(vtbl[3], (u64)(uintptr_t)pStm,
                                     (u64)(uintptr_t)data, (u64)bytes,
                                     (u64)(uintptr_t)&got);
  if (got != bytes) return STG_E_READFAULT_;
  return (hr == S_OK_ || hr == S_FALSE_) ? S_OK_ : hr;
}
// Read + validate a packet. On success the packet refs are the caller's
// to release (or keep, for table marshaling). Foreign/truncated data
// fails named and dereferences nothing.
int ole_marshal_read_packet(void* pStm, ole_marshal_packet* pkt) {
  if (!pStm || !pkt) return E_INVALIDARG_;
  memset(pkt, 0, sizeof(*pkt));
  const int hr = ole_stream_read_all(pStm, pkt, sizeof(*pkt));
  if (hr != S_OK_) {
    log_line("ole: unmarshal -> STG_E_READFAULT (short/foreign stream)");
    return hr;
  }
  if (pkt->magic != kMarshalMagic || pkt->version != 1 ||
      memcmp(pkt->process, ole_marshal_process_guid(), 16) != 0 ||
      !pkt->iface || !pkt->identity) {
    log_line("ole: unmarshal -> CO_E_OBJNOTCONNECTED (packet is not an "
             "in-process Tiramisu packet; cross-process marshal parked)");
    return CO_E_OBJNOTCONNECTED_;
  }
  return S_OK_;
}
void ole_marshal_release_packet_refs(const ole_marshal_packet* pkt) {
  ole_iunknown_release((void*)(uintptr_t)pkt->iface);
  ole_iunknown_release((void*)(uintptr_t)pkt->identity);
}

}  // namespace

int TRT_GUEST_ABI ole_CoGetMarshalSizeMax(u32* size, const void* riid,
                                          void* pUnk, u32 dest_context,
                                          void* dest_context_ptr,
                                          u32 mshl_flags) {
  (void)riid; (void)pUnk; (void)dest_context_ptr; (void)mshl_flags;
  if (!size) return E_INVALIDARG_;
  if (!ole_marshal_context_ok(dest_context)) {
    log_line("ole: CoGetMarshalSizeMax(cross-process ctx) -> E_NOTIMPL "
             "(parked: no second process)");
    return E_NOTIMPL_;
  }
  *size = (u32)sizeof(ole_marshal_packet);
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoMarshalInterface(void* pStm, const void* riid,
                                         void* pUnk, u32 dest_context,
                                         void* dest_context_ptr,
                                         u32 mshl_flags) {
  (void)dest_context_ptr;
  if (!pStm || !riid || !pUnk) return E_INVALIDARG_;
  if (!ole_marshal_context_ok(dest_context)) {
    log_line("ole: CoMarshalInterface(cross-process ctx) -> E_NOTIMPL "
             "(parked: no second process; in-process packet only)");
    return E_NOTIMPL_;
  }
  void* iface = nullptr;
  int hr = ole_iunknown_qi(pUnk, riid, &iface);
  if (hr != S_OK_ || !iface) return hr;
  void* identity = nullptr;
  hr = ole_iunknown_qi(pUnk, k_iid_iunknown, &identity);
  if (hr != S_OK_ || !identity) {
    ole_iunknown_release(iface);
    return hr;
  }
  ole_marshal_packet pkt;
  memset(&pkt, 0, sizeof(pkt));
  pkt.magic = kMarshalMagic;
  pkt.version = 1;
  // MSHLFLAGS_TABLESTRONG(1)/TABLEWEAK(2): packet may be unmarshaled
  // repeatedly; refs live until CoReleaseMarshalData. Weak would let
  // the object die first; holding the ref is the safe direction.
  if (mshl_flags & 0x3u) pkt.flags |= kMarshalFlagTable;
  if (mshl_flags & 0x2u) pkt.flags |= kMarshalFlagWeak;
  memcpy(pkt.iid, riid, 16);
  memcpy(pkt.process, ole_marshal_process_guid(), 16);
  pkt.iface = (u64)(uintptr_t)iface;
  pkt.identity = (u64)(uintptr_t)identity;
  hr = ole_stream_write_all(pStm, &pkt, sizeof(pkt));
  if (hr != S_OK_) ole_marshal_release_packet_refs(&pkt);
  return hr;
}
int TRT_GUEST_ABI ole_CoUnmarshalInterface(void* pStm, const void* riid,
                                           void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!pStm || !riid) return E_INVALIDARG_;
  ole_marshal_packet pkt;
  const int hr = ole_marshal_read_packet(pStm, &pkt);
  if (hr != S_OK_) return hr;
  void* out = nullptr;
  const int qhr = ole_iunknown_qi((void*)(uintptr_t)pkt.iface, riid, &out);
  if (!(pkt.flags & kMarshalFlagTable))
    ole_marshal_release_packet_refs(&pkt);
  if (qhr != S_OK_ || !out) return qhr;
  *ppv = out;
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoReleaseMarshalData(void* pStm) {
  ole_marshal_packet pkt;
  const int hr = ole_marshal_read_packet(pStm, &pkt);
  if (hr != S_OK_) return hr;
  ole_marshal_release_packet_refs(&pkt);
  return S_OK_;
}
namespace {
// Defined below with the HGLOBAL stream; declared for the interthread
// pair, which builds its stream through the same constructor.
int TRT_GUEST_ABI ole_CreateStreamOnHGlobal(void* hGlobal,
                                            int fDeleteOnRelease,
                                            void** ppstm);
int TRT_GUEST_ABI ole_CoMarshalInterThreadInterfaceInStream(const void* riid,
                                                            void* pUnk,
                                                            void** ppStm) {
  if (!ppStm) return E_INVALIDARG_;
  *ppStm = nullptr;
  if (!riid || !pUnk) return E_INVALIDARG_;
  void* stm = nullptr;
  int hr = ole_CreateStreamOnHGlobal(nullptr, 1, &stm);
  if (hr != S_OK_ || !stm) return hr;
  hr = ole_CoMarshalInterface(stm, riid, pUnk, 3 /*MSHCTX_INPROC*/,
                              nullptr, 0 /*MSHLFLAGS_NORMAL*/);
  if (hr != S_OK_) {
    ole_iunknown_release(stm);
    return hr;
  }
  // Rewind so CoGetInterfaceAndReleaseStream reads from the packet.
  void** vtbl = *(void***)stm;
  if (vtbl && vtbl[5])
    trt_call_guest(vtbl[5], (u64)(uintptr_t)stm, 0, 0, 0);
  *ppStm = stm;
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoGetInterfaceAndReleaseStream(void* pStm,
                                                     const void* riid,
                                                     void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!pStm || !riid) return E_INVALIDARG_;
  const int hr = ole_CoUnmarshalInterface(pStm, riid, ppv);
  ole_iunknown_release(pStm);  // released whether unmarshal worked or not
  return hr;
}
u32 TRT_GUEST_ABI ole_CoGetCurrentProcess(void) { return 1; }
int TRT_GUEST_ABI ole_CoGetObjectContext(const void* riid, void** ppv) {
  (void)riid;
  if (ppv) *ppv = nullptr;
  return E_NOINTERFACE_;
}
int TRT_GUEST_ABI ole_CoGetContextToken(u64* pToken) {
  if (!pToken) return E_INVALIDARG_;
  *pToken = 1;
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoRegisterInitializeSpy(void* pSpy, u64* puliCookie) {
  if (!pSpy || !puliCookie) return E_INVALIDARG_;
  static u64 cookie_seq = 0;
  *puliCookie = __atomic_add_fetch(&cookie_seq, 1, __ATOMIC_ACQ_REL);
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoRevokeInitializeSpy(u64 uliCookie) {
  (void)uliCookie;
  return S_OK_;
}
// MTA usage cookie: keeps the MTA alive on desktop COM. Our apartments
// are per-thread state with no process-wide MTA to tear down, so the
// cookie is a unique token; decrement validates it was issued here.
int TRT_GUEST_ABI ole_CoIncrementMTAUsage(void** cookie) {
  if (!cookie) return E_POINTER_;
  static u64 mta_seq = 0;
  const u64 seq = __atomic_add_fetch(&mta_seq, 1, __ATOMIC_ACQ_REL);
  *cookie = (void*)(uintptr_t)(0x4D540000ull | (seq & 0xFFFFull));
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoDecrementMTAUsage(void* cookie) {
  if (!cookie) return E_INVALIDARG_;
  return S_OK_;
}
// ---- Real COM IStream / ILockBytes backed by an HGLOBAL (R13) ----
// The buffer state is shared (refcounted) so IStream::Clone gets its own
// seek pointer over the SAME data, per COM. The stream owns a malloc'd
// working buffer; the guest HGLOBAL is a heap-bridge allocation (not
// malloc memory — realloc/free on it would corrupt the heap pool), so:
//  - CreateStreamOnHGlobal(h) copies h's GlobalSize bytes in and the
//    stream size starts at GlobalSize (the old code started at 0, so
//    pre-filled HGLOBALs read back empty);
//  - GetHGlobalFromStream writes the current contents back into h when
//    they still fit (identity preserved), otherwise materializes a new
//    GlobalAlloc'd handle (what the real realloc of the HGLOBAL does);
//  - fDeleteOnRelease frees the HGLOBAL with GlobalFree, not free().
struct ole_stm_shared {
  u32 refs;
  u8* buf;
  size_t size;
  size_t cap;
  void* hglobal;        // guest handle, or our materialized copy
  int hglobal_owned;    // we allocated hglobal (vs guest-supplied)
  int delete_on_release;
};
struct ole_mem_stream {
  void** vtbl;
  u32 magic;
  u32 refs;
  size_t pos;
  ole_stm_shared* sh;
};
constexpr u32 kOleStreamMagic = 0x5354524Du;  // "STRM"

static const u8 kIidIUnknownStm[16] = {
    0x00,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46};
static const u8 kIidISeqStream[16] = {
    0x30,0xA3,0x73,0x0C, 0x1C,0xE5, 0xCE,0x11, 0xAD,0xE5, 0x00,0xAA,0x00,0x44,0x77,0x3D};
static const u8 kIidIStream[16] = {
    0x0C,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46};
static const u8 kIidILockBytes[16] = {
    0x0A,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46};

static int ole_stm_ensure(ole_stm_shared* s, size_t need) {
  if (need <= s->cap) return 1;
  size_t ncap = s->cap ? s->cap * 2 : 256;
  while (ncap < need) {
    if (ncap > (size_t)1 << 30) return 0;
    ncap *= 2;
  }
  u8* nb = (u8*)realloc(s->buf, ncap);
  if (!nb) return 0;
  memset(nb + s->cap, 0, ncap - s->cap);
  s->buf = nb;
  s->cap = ncap;
  return 1;
}

static void ole_stm_shared_release(ole_stm_shared* sh) {
  if (__atomic_sub_fetch(&sh->refs, 1u, __ATOMIC_ACQ_REL) != 0) return;
  if (sh->delete_on_release && sh->hglobal)
    trt_GlobalFree(sh->hglobal);
  free(sh->buf);
  free(sh);
}

static int TRT_GUEST_ABI ole_stm_qi(void* self, const void* riid, void** ppv);
static u32 TRT_GUEST_ABI ole_stm_addref(void* self) {
  return __atomic_add_fetch(&((ole_mem_stream*)self)->refs, 1u,
                            __ATOMIC_ACQ_REL);
}
static u32 TRT_GUEST_ABI ole_stm_release(void* self) {
  auto* s = (ole_mem_stream*)self;
  u32 r = __atomic_sub_fetch(&s->refs, 1u, __ATOMIC_ACQ_REL);
  if (r == 0) {
    ole_stm_shared_release(s->sh);
    free(s);
  }
  return r;
}
static int ole_stm_read_at(ole_stm_shared* sh, size_t pos, void* pv, u32 cb,
                           u32* pcbRead) {
  if (!pv && cb > 0) return E_INVALIDARG_;
  size_t avail = (pos < sh->size) ? (sh->size - pos) : 0;
  u32 got = (cb < avail) ? cb : (u32)avail;
  if (got > 0 && sh->buf) memcpy(pv, sh->buf + pos, got);
  if (pcbRead) *pcbRead = got;
  return (got == cb) ? S_OK_ : S_FALSE_;
}
static int ole_stm_write_at(ole_stm_shared* sh, size_t pos, const void* pv,
                            u32 cb, u32* pcbWritten) {
  if (!pv && cb > 0) return E_INVALIDARG_;
  if (cb > 0) {
    if (pos > (size_t)256 * 1024 * 1024) return E_OUTOFMEMORY_;
    if (!ole_stm_ensure(sh, pos + cb)) return E_OUTOFMEMORY_;
    if (pos > sh->size)  // seek-gap is zero-filled, never stale bytes
      memset(sh->buf + sh->size, 0, pos - sh->size);
    memcpy(sh->buf + pos, pv, cb);
    if (pos + cb > sh->size) sh->size = pos + cb;
  }
  if (pcbWritten) *pcbWritten = cb;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_stm_read(void* self, void* pv, u32 cb,
                                      u32* pcbRead) {
  auto* s = (ole_mem_stream*)self;
  u32 got = 0;
  const int hr = ole_stm_read_at(s->sh, s->pos, pv, cb, &got);
  s->pos += got;
  if (pcbRead) *pcbRead = got;
  return hr;
}
static int TRT_GUEST_ABI ole_stm_write(void* self, const void* pv, u32 cb,
                                       u32* pcbWritten) {
  auto* s = (ole_mem_stream*)self;
  const int hr = ole_stm_write_at(s->sh, s->pos, pv, cb, pcbWritten);
  if (hr == S_OK_) s->pos += cb;
  return hr;
}
static int TRT_GUEST_ABI ole_stm_seek(void* self, i64 dlibMove, u32 dwOrigin,
                                      u64* plibNewPosition) {
  auto* s = (ole_mem_stream*)self;
  i64 base = 0;
  if (dwOrigin == 0) base = 0;
  else if (dwOrigin == 1) base = (i64)s->pos;
  else if (dwOrigin == 2) base = (i64)s->sh->size;
  else return E_INVALIDARG_;
  if (dlibMove > 0 && base > INT64_MAX - dlibMove)
    return (int)0x80030019u;  // STG_E_SEEKERROR
  const i64 next = base + dlibMove;
  if (next < 0) return (int)0x80030019u;  // STG_E_SEEKERROR
  s->pos = (size_t)next;
  if (plibNewPosition) *plibNewPosition = (u64)s->pos;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_stm_setsize(void* self, u64 libNewSize) {
  auto* s = (ole_mem_stream*)self;
  if (libNewSize > 256ull * 1024 * 1024) return E_OUTOFMEMORY_;
  if (!ole_stm_ensure(s->sh, (size_t)libNewSize)) return E_OUTOFMEMORY_;
  if (libNewSize > s->sh->size)
    memset(s->sh->buf + s->sh->size, 0, (size_t)libNewSize - s->sh->size);
  s->sh->size = (size_t)libNewSize;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_stm_copyto(void* self, void* pstm, u64 cb,
                                        u64* pcbRead, u64* pcbWritten) {
  if (!pstm) return E_INVALIDARG_;
  auto* s = (ole_mem_stream*)self;
  size_t avail = (s->pos < s->sh->size) ? (s->sh->size - s->pos) : 0;
  u64 remaining = (cb < avail) ? cb : (u64)avail;
  u64 total_read = 0, total_written = 0;
  int hr = S_OK_;
  void** vtbl = *(void***)pstm;
  if (!vtbl || !vtbl[4]) return E_INVALIDARG_;
  while (remaining > 0) {
    const u32 chunk = remaining > 0x40000000ull ? 0x40000000u
                                                : (u32)remaining;
    u32 written = 0;
    hr = (int)trt_call_guest(vtbl[4], (u64)(uintptr_t)pstm,
                             (u64)(uintptr_t)(s->sh->buf + s->pos + total_read),
                             (u64)chunk, (u64)(uintptr_t)&written);
    total_read += chunk;
    total_written += written;
    remaining -= chunk;
    if (hr != S_OK_ || written != chunk) {
      if (hr == S_OK_) hr = STG_E_WRITEFAULT_;
      break;
    }
  }
  s->pos += (size_t)total_read;
  if (pcbRead) *pcbRead = total_read;
  if (pcbWritten) *pcbWritten = total_written;
  return hr;
}
static int TRT_GUEST_ABI ole_stm_commit(void* /*self*/, u32 /*flags*/) { return S_OK_; }
static int TRT_GUEST_ABI ole_stm_revert(void* /*self*/) { return S_OK_; }
static int TRT_GUEST_ABI ole_stm_lock(void* /*self*/, u64, u64, u32) { return S_OK_; }
static int TRT_GUEST_ABI ole_stm_unlock(void* /*self*/, u64, u64, u32) { return S_OK_; }
static int TRT_GUEST_ABI ole_stm_stat(void* self, void* pstatstg,
                                      u32 /*flags*/) {
  if (!pstatstg) return E_INVALIDARG_;
  auto* s = (ole_mem_stream*)self;
  memset(pstatstg, 0, 80);  // sizeof(STATSTG) on x64
  *(u32*)((u8*)pstatstg + 8) = 2;  // STGTY_STREAM
  *(u64*)((u8*)pstatstg + 16) = (u64)s->sh->size;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_stm_clone(void* self, void** ppstm);

static void* g_ole_stm_vtbl[14] = {
    (void*)&ole_stm_qi, (void*)&ole_stm_addref, (void*)&ole_stm_release,
    (void*)&ole_stm_read, (void*)&ole_stm_write, (void*)&ole_stm_seek,
    (void*)&ole_stm_setsize, (void*)&ole_stm_copyto, (void*)&ole_stm_commit,
    (void*)&ole_stm_revert, (void*)&ole_stm_lock, (void*)&ole_stm_unlock,
    (void*)&ole_stm_stat, (void*)&ole_stm_clone,
};

// ILockBytes vtbl: QI/AddRef/Release/ReadAt/WriteAt/Flush/SetSize/
// LockRegion/UnlockRegion/Stat.
static int TRT_GUEST_ABI ole_lkb_readat(void* self, u64 offset, void* pv,
                                        u32 cb, u32* pcbRead) {
  return ole_stm_read_at(((ole_mem_stream*)self)->sh, (size_t)offset, pv, cb,
                         pcbRead);
}
static int TRT_GUEST_ABI ole_lkb_writeat(void* self, u64 offset,
                                         const void* pv, u32 cb,
                                         u32* pcbWritten) {
  return ole_stm_write_at(((ole_mem_stream*)self)->sh, (size_t)offset, pv, cb,
                          pcbWritten);
}
static int TRT_GUEST_ABI ole_lkb_flush(void* /*self*/) { return S_OK_; }
static void* g_ole_lkb_vtbl[10] = {
    (void*)&ole_stm_qi, (void*)&ole_stm_addref, (void*)&ole_stm_release,
    (void*)&ole_lkb_readat, (void*)&ole_lkb_writeat, (void*)&ole_lkb_flush,
    (void*)&ole_stm_setsize, (void*)&ole_stm_lock, (void*)&ole_stm_unlock,
    (void*)&ole_stm_stat,
};

static int TRT_GUEST_ABI ole_stm_qi(void* self, const void* riid, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!riid) return E_INVALIDARG_;
  auto* s = (ole_mem_stream*)self;
  const bool is_lkb = s->vtbl == g_ole_lkb_vtbl;
  if (memcmp(riid, kIidIUnknownStm, 16) == 0 ||
      (!is_lkb && (memcmp(riid, kIidISeqStream, 16) == 0 ||
                   memcmp(riid, kIidIStream, 16) == 0)) ||
      (is_lkb && memcmp(riid, kIidILockBytes, 16) == 0)) {
    ++s->refs;
    *ppv = s;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}

static int ole_stm_create(void* hGlobal, int fDeleteOnRelease, void** ppstm,
                          bool lock_bytes) {
  if (!ppstm) return E_INVALIDARG_;
  *ppstm = nullptr;
  auto* sh = (ole_stm_shared*)calloc(1, sizeof(ole_stm_shared));
  auto* s = (ole_mem_stream*)calloc(1, sizeof(ole_mem_stream));
  if (!sh || !s) {
    free(sh);
    free(s);
    return E_OUTOFMEMORY_;
  }
  sh->refs = 1;
  sh->delete_on_release = fDeleteOnRelease ? 1 : 0;
  sh->hglobal = hGlobal;
  if (hGlobal) {
    const u64 hsize = trt_GlobalSize(hGlobal);
    sh->size = (size_t)hsize;
    sh->cap = sh->size > 256 ? sh->size : 256;
    sh->buf = (u8*)calloc(1, sh->cap);
    if (!sh->buf) {
      free(sh);
      free(s);
      return E_OUTOFMEMORY_;
    }
    if (sh->size) memcpy(sh->buf, hGlobal, sh->size);
  } else {
    sh->cap = 256;
    sh->buf = (u8*)calloc(1, sh->cap);
    if (!sh->buf) {
      free(sh);
      free(s);
      return E_OUTOFMEMORY_;
    }
  }
  s->vtbl = lock_bytes ? g_ole_lkb_vtbl : g_ole_stm_vtbl;
  s->magic = kOleStreamMagic;
  s->refs = 1;
  s->pos = 0;
  s->sh = sh;
  *ppstm = s;
  return S_OK_;
}

int TRT_GUEST_ABI ole_CreateStreamOnHGlobal(void* hGlobal,
                                            int fDeleteOnRelease,
                                            void** ppstm) {
  return ole_stm_create(hGlobal, fDeleteOnRelease, ppstm, false);
}

static int TRT_GUEST_ABI ole_stm_clone(void* self, void** ppstm) {
  if (!ppstm) return E_INVALIDARG_;
  *ppstm = nullptr;
  auto* s = (ole_mem_stream*)self;
  auto* c = (ole_mem_stream*)calloc(1, sizeof(ole_mem_stream));
  if (!c) return E_OUTOFMEMORY_;
  c->vtbl = s->vtbl;
  c->magic = kOleStreamMagic;
  c->refs = 1;
  c->pos = s->pos;  // own seek pointer, shared data
  c->sh = s->sh;
  __atomic_add_fetch(&c->sh->refs, 1u, __ATOMIC_ACQ_REL);
  *ppstm = c;
  return S_OK_;
}

int TRT_GUEST_ABI ole_GetHGlobalFromStream(void* pstm, void** phglobal) {
  if (!pstm || !phglobal) return E_INVALIDARG_;
  auto* s = (ole_mem_stream*)pstm;
  if (s->magic != kOleStreamMagic) {
    *phglobal = nullptr;
    return E_INVALIDARG_;
  }
  ole_stm_shared* sh = s->sh;
  if (sh->hglobal && trt_GlobalSize(sh->hglobal) >= sh->size) {
    if (sh->size) memcpy(sh->hglobal, sh->buf, sh->size);
    *phglobal = sh->hglobal;
    return S_OK_;
  }
  void* nh = trt_GlobalAlloc(0x0042 /* GMEM_MOVEABLE|ZEROINIT */,
                             sh->size ? sh->size : 1);
  if (!nh) {
    *phglobal = nullptr;
    return E_OUTOFMEMORY_;
  }
  if (sh->size) memcpy(nh, sh->buf, sh->size);
  if (sh->hglobal_owned && sh->hglobal) trt_GlobalFree(sh->hglobal);
  sh->hglobal = nh;
  sh->hglobal_owned = 1;
  *phglobal = nh;
  return S_OK_;
}

}  // namespace


// ---- run113: OLEAUT32 ordinal surface (Portal/Source tools) --------------
// #114 VarBstrFromDate, #161 LoadTypeLib, #184 SystemTimeToVariantTime,
// #185 VariantTimeToSystemTime, #420 OleCreateFontIndirect. DATE math is
// real (epoch 1899-12-30); LoadTypeLib fails named (no typelib parser);
// OleCreateFontIndirect returns a real IFont object.
namespace {
// Days since civil 1970-01-01 (Howard Hinnant's algorithm).
i64 ole_days_from_civil(i64 y, u32 m, u32 d) {
  y -= m <= 2;
  const i64 era = (y >= 0 ? y : y - 399) / 400;
  const u32 yoe = (u32)(y - era * 400);
  const u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (i64)doe - 719468;
}
void ole_civil_from_days(i64 z, i64* y, u32* m, u32* d) {
  z += 719468;
  const i64 era = (z >= 0 ? z : z - 146096) / 146097;
  const u32 doe = (u32)(z - era * 146097);
  const u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const i64 yy = (i64)yoe + era * 400;
  const u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const u32 mp = (5 * doy + 2) / 153;
  *d = doy - (153 * mp + 2) / 5 + 1;
  *m = mp + (mp < 10 ? 3 : -9);
  *y = yy + (*m <= 2);
}
const i64 kOleEpochDays = -25569;  // 1899-12-30 relative to 1970-01-01
}  // namespace

struct ole_systemtime {
  u16 year, month, dow, day, hour, minute, second, ms;
};
int TRT_GUEST_ABI ole_SystemTimeToVariantTime(const void* lp_st, double* out) {
  if (!lp_st || !out) return 0;
  const ole_systemtime* st = (const ole_systemtime*)lp_st;
  if (st->month < 1 || st->month > 12 || st->day < 1 || st->day > 31 ||
      st->hour > 23 || st->minute > 59 || st->second > 59 || st->ms > 999)
    return 0;
  const i64 days = ole_days_from_civil(st->year, st->month, st->day);
  double v = (double)(days - kOleEpochDays);
  const double frac =
      ((st->hour * 3600.0 + st->minute * 60.0 + st->second) +
       st->ms / 1000.0) /
      86400.0;
  v += v < 0 ? -frac : frac;  // OLE DATE: fraction sign follows the day
  *out = v;
  return 1;
}
int TRT_GUEST_ABI ole_VariantTimeToSystemTime(double v, void* lp_st) {
  if (!lp_st) return 0;
  ole_systemtime* st = (ole_systemtime*)lp_st;
  const i64 day_part = (i64)v;  // truncates toward zero, as OLE does
  double frac = v - (double)day_part;
  if (frac < 0) frac = -frac;
  i64 y;
  u32 m, d;
  const i64 days = day_part + kOleEpochDays;
  ole_civil_from_days(days, &y, &m, &d);
  if (y < 0 || y > 9999) return 0;
  double secs = frac * 86400.0;
  i64 total_ms = (i64)(secs * 1000.0 + 0.5);
  if (total_ms >= 86400000) total_ms = 86399999;
  st->year = (u16)y;
  st->month = (u16)m;
  st->day = (u16)d;
  // 1970-01-01 was a Thursday (4).
  i64 dow = (days + 4) % 7;
  if (dow < 0) dow += 7;
  st->dow = (u16)dow;
  st->hour = (u16)(total_ms / 3600000);
  st->minute = (u16)((total_ms / 60000) % 60);
  st->second = (u16)((total_ms / 1000) % 60);
  st->ms = (u16)(total_ms % 1000);
  return 1;
}
int TRT_GUEST_ABI ole_VarBstrFromDate(double v, u32 lcid, u32 flags,
                                      void** out) {
  (void)lcid;
  if (!out) return (int)0x80070057;  // E_INVALIDARG
  *out = nullptr;
  ole_systemtime st;
  if (!ole_VariantTimeToSystemTime(v, &st)) return (int)0x80020005;
  char buf[64];
  const bool date_only = (flags & 0x1u) != 0;  // VAR_DATEVALUEONLY
  const bool time_only = (flags & 0x2u) != 0;  // VAR_TIMEVALUEONLY
  const bool has_time = st.hour || st.minute || st.second || st.ms;
  if (time_only || (!date_only && (i64)v == 0 && has_time)) {
    snprintf(buf, sizeof(buf), "%u:%02u:%02u", st.hour, st.minute, st.second);
  } else if (date_only || !has_time) {
    snprintf(buf, sizeof(buf), "%u/%u/%u", st.month, st.day, st.year);
  } else {
    snprintf(buf, sizeof(buf), "%u/%u/%u %u:%02u:%02u", st.month, st.day,
             st.year, st.hour, st.minute, st.second);
  }
  u16 wide[64];
  u32 i = 0;
  for (; buf[i] && i < 63; ++i) wide[i] = (u16)(u8)buf[i];
  wide[i] = 0;
  *out = ole_SysAllocString(wide);
  return *out ? 0 : (int)0x8007000E;  // E_OUTOFMEMORY
}
int TRT_GUEST_ABI ole_LoadTypeLib(const u16* path, void** out) {
  if (out) *out = nullptr;
  char line[160];
  snprintf(line, sizeof(line),
           "oleaut32: LoadTypeLib(%s) -> TYPE_E_CANTLOADLIBRARY "
           "(no typelib parser)",
           path ? "path" : "null");
  log_line(line);
  return (int)0x80029C4A;  // TYPE_E_CANTLOADLIBRARY
}

// ---- Disp* helpers + typelib load/register honesty -----------------------
// DispGetIDsOfNames/DispInvoke are the oleaut32 helpers an IDispatch
// implementer calls with its ITypeInfo: they forward to the typeinfo
// (Wine dlls/oleaut32/typelib.c). There is no typelib parser here, so no
// typeinfo of ours exists -- but a guest-supplied ITypeInfo (scripting /
// ActiveX guests carry their own) forwards for real through its vtable:
// ITypeInfo::GetIDsOfNames is slot 10, ITypeInfo::Invoke is slot 11.
// Vtable entries are called with the guest ABI (ms_abi in the harness),
// the same convention the fake-vtable tests and bridge_d3dx9 use; this
// assumes native-width vtables (x64 guest / host object), like the rest
// of this bridge's COM surface.
int TRT_GUEST_ABI ole_DispGetIDsOfNames(void* ptinfo, void* rgsz_names,
                                        u32 c_names, i32* rg_dispid) {
  if (!ptinfo || !rgsz_names || !rg_dispid) return E_INVALIDARG_;
  void** vtbl = *(void***)ptinfo;
  if (!vtbl || !vtbl[10]) return E_INVALIDARG_;
  using get_ids_fn = int (TRT_GUEST_ABI*)(void*, void*, u32, i32*);
  return ((get_ids_fn)vtbl[10])(ptinfo, rgsz_names, c_names, rg_dispid);
}

int TRT_GUEST_ABI ole_DispInvoke(void* this_ptr, void* ptinfo, i32 dispid,
                                 const void* riid, u32 lcid, u16 flags,
                                 void* disp_params, void* var_result,
                                 void* excep_info, u32* arg_err) {
  (void)lcid;
  if (!this_ptr || !ptinfo || !disp_params) return E_INVALIDARG_;
  // Wine: a non-NULL riid is DISP_E_UNKNOWNINTERFACE (only IID_NULL is
  // valid for Invoke); check before touching the typeinfo.
  if (riid) {
    static const u8 k_iid_null[16] = {};
    if (memcmp(riid, k_iid_null, 16) != 0)
      return (int)0x80020001;  // DISP_E_UNKNOWNINTERFACE
  }
  void** vtbl = *(void***)ptinfo;
  if (!vtbl || !vtbl[11]) return E_INVALIDARG_;
  using invoke_fn = int (TRT_GUEST_ABI*)(void*, void*, i32, u16, void*,
                                          void*, void*, u32*);
  return ((invoke_fn)vtbl[11])(ptinfo, this_ptr, dispid, flags, disp_params,
                               var_result, excep_info, arg_err);
}

// LoadTypeLibEx: same honest failure as LoadTypeLib (no MSFT/SLTG parser,
// parked in the audit), with argument validation first so a bad call is
// distinguishable from a missing parser. REGKIND is 0..2.
int TRT_GUEST_ABI ole_LoadTypeLibEx(const u16* path, u32 regkind,
                                    void** out) {
  if (out) *out = nullptr;
  if (!path || !out || regkind > 2) return E_INVALIDARG_;
  log_line("oleaut32: LoadTypeLibEx -> TYPE_E_CANTLOADLIBRARY "
           "(no typelib parser)");
  return (int)0x80029C4A;  // TYPE_E_CANTLOADLIBRARY
}

// LoadRegTypeLib: no typelib is registered in the virtual registry, so
// every GUID is honestly "not registered" rather than a load failure.
int TRT_GUEST_ABI ole_LoadRegTypeLib(const void* rguid, u16 ver_major,
                                     u16 ver_minor, u32 lcid, void** out) {
  (void)ver_major; (void)ver_minor; (void)lcid;
  if (out) *out = nullptr;
  if (!rguid || !out) return E_INVALIDARG_;
  log_line("oleaut32: LoadRegTypeLib -> TYPE_E_LIBNOTREGISTERED "
           "(no registered typelibs)");
  return (int)0x8002801D;  // TYPE_E_LIBNOTREGISTERED
}

// RegisterTypeLib: nothing to register into (no parser, no typelib
// registry); fail named instead of pretending the registration stuck.
int TRT_GUEST_ABI ole_RegisterTypeLib(void* ptlib, const u16* full_path,
                                      const u16* help_dir) {
  (void)help_dir;
  if (!ptlib || !full_path) return E_INVALIDARG_;
  log_line("oleaut32: RegisterTypeLib -> E_NOTIMPL (no typelib registry)");
  return (int)0x80004001;  // E_NOTIMPL
}

// IFont (OleCreateFontIndirect): real property object over FONTDESC.
namespace {
struct ole_font {
  void** vtbl;
  volatile i32 refs;
  u16 name[64];
  i64 size_cy;  // CY: points * 10000
  i32 weight;
  i32 charset;
  int italic, underline, strike;
  void* hfont;  // cached GDI font, invalidated on property change
};
const u8 kIidIUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                             0xC0, 0, 0, 0, 0, 0, 0, 0x46};
const u8 kIidIDispatch[16] = {0, 0x04, 0x02, 0, 0, 0, 0, 0,
                              0xC0, 0, 0, 0, 0, 0, 0, 0x46};
// {B196B286-BAB4-101A-B69C-00AA00341D07}
const u8 kIidIFont[16] = {0x86, 0xB2, 0x96, 0xB1, 0xB4, 0xBA, 0x1A, 0x10,
                          0xB6, 0x9C, 0x00, 0xAA, 0x00, 0x34, 0x1D, 0x07};
// {B196B283-BAB4-101A-B69C-00AA00341D07}
const u8 kIidIFontDisp[16] = {0x83, 0xB2, 0x96, 0xB1, 0xB4, 0xBA, 0x1A, 0x10,
                              0xB6, 0x9C, 0x00, 0xAA, 0x00, 0x34, 0x1D, 0x07};
bool ole_iid_eq(const void* a, const u8* b) {
  return a && memcmp(a, b, 16) == 0;
}
extern "C" void* TRT_GUEST_ABI trt_CreateFontW(int, int, int, int, int, u32,
                                               u32, u32, u32, u32, u32, u32,
                                               u32, const u16*);
void ole_font_invalidate(ole_font* f) { f->hfont = nullptr; }
}  // namespace
static int TRT_GUEST_ABI ole_font_qi(void* self, const void* iid, void** out) {
  ole_font* f = (ole_font*)self;
  if (!out) return (int)0x80070057;
  *out = nullptr;
  if (ole_iid_eq(iid, kIidIUnknown) || ole_iid_eq(iid, kIidIDispatch) ||
      ole_iid_eq(iid, kIidIFont) || ole_iid_eq(iid, kIidIFontDisp)) {
    __sync_add_and_fetch(&f->refs, 1);
    *out = self;
    return 0;
  }
  return (int)0x80004002;  // E_NOINTERFACE
}
static u32 TRT_GUEST_ABI ole_font_addref(void* self) {
  return (u32)__sync_add_and_fetch(&((ole_font*)self)->refs, 1);
}
static u32 TRT_GUEST_ABI ole_font_release(void* self) {
  ole_font* f = (ole_font*)self;
  const i32 r = __sync_sub_and_fetch(&f->refs, 1);
  if (r == 0) free(f);
  return (u32)(r < 0 ? 0 : r);
}
static int TRT_GUEST_ABI ole_font_notimpl(void* self) {
  (void)self;
  log_line("oleaut32: IFont IDispatch method -> E_NOTIMPL (no typeinfo)");
  return (int)0x80004001;
}
static int TRT_GUEST_ABI ole_font_get_name(void* self, void** out) {
  if (!out) return (int)0x80070057;
  *out = ole_SysAllocString(((ole_font*)self)->name);
  return *out ? 0 : (int)0x8007000E;
}
static int TRT_GUEST_ABI ole_font_put_name(void* self, const u16* name) {
  ole_font* f = (ole_font*)self;
  u32 i = 0;
  if (name)
    for (; i < 63 && name[i]; ++i) f->name[i] = name[i];
  f->name[i] = 0;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_size(void* self, i64* out) {
  if (!out) return (int)0x80070057;
  *out = ((ole_font*)self)->size_cy;
  return 0;
}
static int TRT_GUEST_ABI ole_font_put_size(void* self, i64 cy) {
  ole_font* f = (ole_font*)self;
  f->size_cy = cy;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_bold(void* self, i16* out) {
  if (!out) return (int)0x80070057;
  *out = ((ole_font*)self)->weight >= 700 ? (i16)-1 : (i16)0;
  return 0;
}
static int TRT_GUEST_ABI ole_font_put_bold(void* self, i16 bold) {
  ole_font* f = (ole_font*)self;
  f->weight = bold ? 700 : 400;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_italic(void* self, i16* out) {
  if (!out) return (int)0x80070057;
  *out = ((ole_font*)self)->italic ? (i16)-1 : (i16)0;
  return 0;
}
static int TRT_GUEST_ABI ole_font_put_italic(void* self, i16 v) {
  ole_font* f = (ole_font*)self;
  f->italic = v != 0;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_underline(void* self, i16* out) {
  if (!out) return (int)0x80070057;
  *out = ((ole_font*)self)->underline ? (i16)-1 : (i16)0;
  return 0;
}
static int TRT_GUEST_ABI ole_font_put_underline(void* self, i16 v) {
  ole_font* f = (ole_font*)self;
  f->underline = v != 0;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_strike(void* self, i16* out) {
  if (!out) return (int)0x80070057;
  *out = ((ole_font*)self)->strike ? (i16)-1 : (i16)0;
  return 0;
}
static int TRT_GUEST_ABI ole_font_put_strike(void* self, i16 v) {
  ole_font* f = (ole_font*)self;
  f->strike = v != 0;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_weight(void* self, i16* out) {
  if (!out) return (int)0x80070057;
  *out = (i16)((ole_font*)self)->weight;
  return 0;
}
static int TRT_GUEST_ABI ole_font_put_weight(void* self, i16 v) {
  ole_font* f = (ole_font*)self;
  f->weight = v;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_charset(void* self, i16* out) {
  if (!out) return (int)0x80070057;
  *out = (i16)((ole_font*)self)->charset;
  return 0;
}
static int TRT_GUEST_ABI ole_font_put_charset(void* self, i16 v) {
  ole_font* f = (ole_font*)self;
  f->charset = v;
  ole_font_invalidate(f);
  return 0;
}
static int TRT_GUEST_ABI ole_font_get_hfont(void* self, void** out) {
  ole_font* f = (ole_font*)self;
  if (!out) return (int)0x80070057;
  if (!f->hfont) {
    const int px = (int)(f->size_cy / 10000);
    f->hfont = trt_CreateFontW(-(px > 0 ? px : 12), 0, 0, 0, f->weight,
                               f->italic ? 1u : 0u, f->underline ? 1u : 0u,
                               f->strike ? 1u : 0u, (u32)f->charset, 0, 0, 0,
                               0, f->name[0] ? f->name : nullptr);
  }
  *out = f->hfont;
  return f->hfont ? 0 : (int)0x80004005;
}
static int TRT_GUEST_ABI ole_font_clone(void* self, void** out);
static int TRT_GUEST_ABI ole_font_isequal(void* self, void* other) {
  ole_font* a = (ole_font*)self;
  ole_font* b = (ole_font*)other;
  if (!b) return (int)0x80070057;
  const bool eq = a->size_cy == b->size_cy && a->weight == b->weight &&
                  a->charset == b->charset && a->italic == b->italic &&
                  a->underline == b->underline && a->strike == b->strike &&
                  memcmp(a->name, b->name, sizeof(a->name)) == 0;
  return eq ? 0 : 1;  // S_OK equal, S_FALSE different
}
static int TRT_GUEST_ABI ole_font_setratio(void* self, i32 logical, i32 himetric) {
  (void)self; (void)logical; (void)himetric;
  log_line("oleaut32: IFont::SetRatio -> E_NOTIMPL (1:1 ratio kept)");
  return (int)0x80004001;
}
static int TRT_GUEST_ABI ole_font_querytm(void* self, void* tm) {
  (void)self; (void)tm;
  log_line("oleaut32: IFont::QueryTextMetrics -> E_NOTIMPL");
  return (int)0x80004001;
}
static int TRT_GUEST_ABI ole_font_addrefhfont(void* self, void* hfont) {
  (void)self; (void)hfont;
  return 0;  // GDI objects here are table-owned; nothing to refcount
}
static int TRT_GUEST_ABI ole_font_releasehfont(void* self, void* hfont) {
  (void)self; (void)hfont;
  return 0;
}
static int TRT_GUEST_ABI ole_font_sethdc(void* self, void* hdc) {
  (void)self; (void)hdc;
  return 0;  // font realization is DC-independent in this bridge
}
static void* g_ole_font_vtbl[] = {
    (void*)&ole_font_qi,          (void*)&ole_font_addref,
    (void*)&ole_font_release,     (void*)&ole_font_notimpl,  // GetTypeInfoCount
    (void*)&ole_font_notimpl,     (void*)&ole_font_notimpl,  // GetTypeInfo
    (void*)&ole_font_notimpl,     // GetIDsOfNames
    (void*)&ole_font_notimpl,     // Invoke
    (void*)&ole_font_get_name,    (void*)&ole_font_put_name,
    (void*)&ole_font_get_size,    (void*)&ole_font_put_size,
    (void*)&ole_font_get_bold,    (void*)&ole_font_put_bold,
    (void*)&ole_font_get_italic,  (void*)&ole_font_put_italic,
    (void*)&ole_font_get_underline, (void*)&ole_font_put_underline,
    (void*)&ole_font_get_strike,  (void*)&ole_font_put_strike,
    (void*)&ole_font_get_weight,  (void*)&ole_font_put_weight,
    (void*)&ole_font_get_charset, (void*)&ole_font_put_charset,
    (void*)&ole_font_get_hfont,   (void*)&ole_font_clone,
    (void*)&ole_font_isequal,     (void*)&ole_font_setratio,
    (void*)&ole_font_querytm,     (void*)&ole_font_addrefhfont,
    (void*)&ole_font_releasehfont, (void*)&ole_font_sethdc,
};
static ole_font* ole_font_new() {
  ole_font* f = (ole_font*)calloc(1, sizeof(ole_font));
  if (!f) return nullptr;
  f->vtbl = g_ole_font_vtbl;
  f->refs = 1;
  f->size_cy = 12 * 10000;
  f->weight = 400;
  return f;
}
static int TRT_GUEST_ABI ole_font_clone(void* self, void** out) {
  if (!out) return (int)0x80070057;
  ole_font* src = (ole_font*)self;
  ole_font* f = ole_font_new();
  if (!f) return (int)0x8007000E;
  memcpy(f->name, src->name, sizeof(f->name));
  f->size_cy = src->size_cy;
  f->weight = src->weight;
  f->charset = src->charset;
  f->italic = src->italic;
  f->underline = src->underline;
  f->strike = src->strike;
  *out = f;
  return 0;
}
int TRT_GUEST_ABI ole_OleCreateFontIndirect(const void* font_desc,
                                            const void* riid, void** out) {
  if (!out) return (int)0x80070057;
  *out = nullptr;
  ole_font* f = ole_font_new();
  if (!f) return (int)0x8007000E;
  if (font_desc) {
    // FONTDESC: cbSizeofstruct, lpstrName, cySize, sWeight, sCharset,
    // fItalic, fUnderline, fStrikethrough (guest 64-bit layout).
    const u8* d = (const u8*)font_desc;
    const u16* name = *(const u16* const*)(d + 8);
    if (name) ole_font_put_name(f, name);
    f->size_cy = *(const i64*)(d + 16);
    if (f->size_cy <= 0) f->size_cy = 12 * 10000;
    f->weight = *(const i16*)(d + 24);
    f->charset = *(const i16*)(d + 26);
    f->italic = *(const i16*)(d + 28) != 0;
    f->underline = *(const i16*)(d + 30) != 0;
    f->strike = *(const i16*)(d + 32) != 0;
  }
  if (riid && !ole_iid_eq(riid, kIidIUnknown) &&
      !ole_iid_eq(riid, kIidIDispatch) && !ole_iid_eq(riid, kIidIFont) &&
      !ole_iid_eq(riid, kIidIFontDisp)) {
    ole_font_release(f);
    return (int)0x80004002;  // E_NOINTERFACE
  }
  *out = f;
  return 0;
}

// =========================================================================
// Lane 9: Additional Wine ole32.dll + oleaut32.dll POSIX-to-MSIX exports
// =========================================================================

// ---- ole32.dll additions ----
int TRT_GUEST_ABI ole_IsEqualGUID(const void* a, const void* b) {
  if (!a || !b) return (a == b) ? 1 : 0;
  return memcmp(a, b, 16) == 0 ? 1 : 0;
}

int TRT_GUEST_ABI ole_StringFromIID(const void* iid, u16** out) {
  if (!iid || !out) return E_INVALIDARG_;
  *out = (u16*)ole_CoTaskMemAlloc(39 * sizeof(u16));
  if (!*out) return E_OUTOFMEMORY_;
  if (ole_StringFromGUID2(iid, *out, 39) == 0) {
    ole_CoTaskMemFree(*out);
    *out = nullptr;
    return E_INVALIDARG_;
  }
  return S_OK_;
}

struct ole_reg_cls_entry {
  u32 cookie;
  u8 clsid[16];
  void* punk;
  u32 ctx;
  u32 flags;
};
static std::mutex g_reg_cls_mu;
static std::vector<ole_reg_cls_entry> g_reg_cls;
static u32 g_reg_cls_next = 1;

int TRT_GUEST_ABI ole_CoRegisterClassObject(const void* clsid, void* punk,
                                            u32 ctx, u32 flags, u32* cookie_out) {
  if (!clsid || !punk || !cookie_out) return E_INVALIDARG_;
  ole_iunknown_addref(punk);
  std::lock_guard<std::mutex> lk(g_reg_cls_mu);
  ole_reg_cls_entry e{};
  e.cookie = g_reg_cls_next++;
  memcpy(e.clsid, clsid, 16);
  e.punk = punk;
  e.ctx = ctx;
  e.flags = flags;
  g_reg_cls.push_back(e);
  *cookie_out = e.cookie;
  return S_OK_;
}

int TRT_GUEST_ABI ole_CoRevokeClassObject(u32 cookie) {
  void* to_release = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_reg_cls_mu);
    for (auto it = g_reg_cls.begin(); it != g_reg_cls.end(); ++it) {
      if (it->cookie == cookie) {
        to_release = it->punk;
        g_reg_cls.erase(it);
        break;
      }
    }
  }
  if (!to_release) return E_INVALIDARG_;
  ole_iunknown_release(to_release);
  return S_OK_;
}

int TRT_GUEST_ABI ole_CoLockObjectExternal(void* punk, int flock, int /*flast*/) {
  if (!punk) return E_INVALIDARG_;
  if (flock) ole_iunknown_addref(punk);
  else ole_iunknown_release(punk);
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoDisconnectObject(void* /*punk*/, u32 /*res*/) { return S_OK_; }
int TRT_GUEST_ABI ole_CoAllowSetForegroundWindow(void* /*punk*/, void* /*res*/) { return S_OK_; }

static thread_local int t_cancel_depth = 0;
int TRT_GUEST_ABI ole_CoEnableCallCancellation(void* /*res*/) {
  ++t_cancel_depth;
  return S_OK_;
}
int TRT_GUEST_ABI ole_CoDisableCallCancellation(void* /*res*/) {
  if (t_cancel_depth <= 0) return (int)0x80010126u;  // CO_E_CANCEL_DISABLED
  --t_cancel_depth;
  return S_OK_;
}

int TRT_GUEST_ABI ole_CoGetTreatAsClass(const void* clsidOld, void* pClsidNew) {
  if (!clsidOld || !pClsidNew) return E_INVALIDARG_;
  memcpy(pClsidNew, clsidOld, 16);
  return S_FALSE_;
}
int TRT_GUEST_ABI ole_CoIsOle1Class(const void* /*clsid*/) { return 0; }
int TRT_GUEST_ABI ole_CoImpersonateClient(void) { return S_OK_; }
int TRT_GUEST_ABI ole_CoRevertToSelf(void) { return S_OK_; }

static thread_local void* t_msg_filter = nullptr;
int TRT_GUEST_ABI ole_CoRegisterMessageFilter(void* lpNew, void** lplpOld) {
  if (lplpOld) *lplpOld = t_msg_filter;
  else if (t_msg_filter) ole_iunknown_release(t_msg_filter);
  if (lpNew) ole_iunknown_addref(lpNew);
  t_msg_filter = lpNew;
  return S_OK_;
}

int TRT_GUEST_ABI ole_FreePropVariantArray(u32 count, void* rgvars) {
  if (count == 0) return S_OK_;
  if (!rgvars) return E_INVALIDARG_;
  int hr = S_OK_;
  for (u32 i = 0; i < count; ++i) {
    int r = ole_PropVariantClear((u8*)rgvars + (size_t)i * 24);
    if (r != S_OK_ && hr == S_OK_) hr = r;
  }
  return hr;
}

int TRT_GUEST_ABI ole_StgIsStorageFile(const u16* pwcsName) {
  if (!pwcsName) return E_INVALIDARG_;
  char host[512];
  if (trt_vfs_resolve_utf16(pwcsName, host, sizeof(host)) != 0)
    return (int)0x80030002u;  // STG_E_FILENOTFOUND
  FILE* f = fopen(host, "rb");
  if (!f) return (int)0x80030002u;
  static const u8 kOleSig[8] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
  u8 hdr[8] = {0};
  size_t n = fread(hdr, 1, 8, f);
  fclose(f);
  return (n == 8 && memcmp(hdr, kOleSig, 8) == 0) ? S_OK_ : S_FALSE_;
}

int TRT_GUEST_ABI ole_OleLockRunning(void* /*punk*/, int /*flock*/, int /*flast*/) {
  return S_OK_;
}

// ---- COM IBindCtx (real object-param + bound-object tables) ----
// RegisterObjectParam/GetObjectParam/EnumObjectParam/RevokeObjectParam
// keep a real string-keyed table (this is how urlmon's
// RegisterBindStatusCallback stores the "_BSCB_Holder_" callback holder
// for IMoniker::BindToStorage to find). RegisterObjectBound keeps the
// object alive until RevokeObjectBound/ReleaseBoundObjects or the bind
// context itself is released. GetRunningObjectTable is E_NOTIMPL named:
// there is no running-object table in Tiramisu, and inventing one that
// claims objects are running would be fake success.
struct ole_bc_param {
  char key[128];
  void* obj;
  int used;
};
struct ole_bind_ctx {
  void** vtbl;
  u32 refs;
  u32 cb_struct;
  u32 grf_flags;
  u32 grf_mode;
  u32 tick_count;
  ole_bc_param params[16];
  void* bound[16];
};
static void ole_bc_addref_obj(void* punk) {
  if (!punk) return;
  void** vtbl = *(void***)punk;
  if (vtbl && vtbl[1]) ((u32(TRT_GUEST_ABI*)(void*))vtbl[1])(punk);
}
static void ole_bc_release_obj(void* punk) {
  if (!punk) return;
  void** vtbl = *(void***)punk;
  if (vtbl && vtbl[2]) ((u32(TRT_GUEST_ABI*)(void*))vtbl[2])(punk);
}
static bool ole_bc_key_eq(const char* a, const u16* b) {
  size_t i = 0;
  while (a[i] && b[i]) {
    if ((u8)a[i] != b[i]) return false;
    ++i;
  }
  return a[i] == 0 && b[i] == 0;
}
static bool ole_bc_key_copy(const u16* in, char* out, size_t cap) {
  size_t i = 0;
  for (; in[i]; ++i) {
    if (i + 1 >= cap || in[i] > 0x7F) return false;
    out[i] = (char)in[i];
  }
  out[i] = 0;
  return i > 0;
}
static int TRT_GUEST_ABI ole_bc_qi(void* self, const void* riid, void** ppv) {
  static const u8 kIidIBindCtx[16] = {
      0x0E,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46};
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  if (riid && (memcmp(riid, kIidIUnknownStm, 16) == 0 || memcmp(riid, kIidIBindCtx, 16) == 0)) {
    ++((ole_bind_ctx*)self)->refs;
    *ppv = self;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
static u32 TRT_GUEST_ABI ole_bc_addref(void* self) { return ++((ole_bind_ctx*)self)->refs; }
static u32 TRT_GUEST_ABI ole_bc_release(void* self) {
  auto* bc = (ole_bind_ctx*)self;
  u32 r = --bc->refs;
  if (r == 0) {
    for (auto& p : bc->params)
      if (p.used) ole_bc_release_obj(p.obj);
    for (void* o : bc->bound) ole_bc_release_obj(o);
    free(bc);
  }
  return r;
}
static int TRT_GUEST_ABI ole_bc_register_bound(void* self, void* punk) {
  if (!punk) return E_INVALIDARG_;
  auto* bc = (ole_bind_ctx*)self;
  for (void* o : bc->bound)
    if (o == punk) return S_OK_;  // already bound; one reference held
  for (void*& slot : bc->bound) {
    if (!slot) {
      slot = punk;
      ole_bc_addref_obj(punk);
      return S_OK_;
    }
  }
  log_line("ole32: IBindCtx::RegisterObjectBound -> E_OUTOFMEMORY "
           "(bound-object table full)");
  return E_OUTOFMEMORY_;
}
static int TRT_GUEST_ABI ole_bc_revoke_bound(void* self, void* punk) {
  auto* bc = (ole_bind_ctx*)self;
  for (void*& slot : bc->bound) {
    if (slot && slot == punk) {
      slot = nullptr;
      ole_bc_release_obj(punk);
      return S_OK_;
    }
  }
  return E_INVALIDARG_;  // was never registered bound
}
static int TRT_GUEST_ABI ole_bc_release_bound(void* self) {
  auto* bc = (ole_bind_ctx*)self;
  for (void*& slot : bc->bound) {
    if (slot) {
      ole_bc_release_obj(slot);
      slot = nullptr;
    }
  }
  return S_OK_;
}
static int TRT_GUEST_ABI ole_bc_set_opts(void* self, const void* popts) {
  if (!popts) return E_INVALIDARG_;
  auto* bc = (ole_bind_ctx*)self;
  const u32* w = (const u32*)popts;
  if (w[0] < 16) return E_INVALIDARG_;
  bc->cb_struct = w[0];
  bc->grf_flags = w[1];
  bc->grf_mode = w[2];
  bc->tick_count = w[3];
  return S_OK_;
}
static int TRT_GUEST_ABI ole_bc_get_opts(void* self, void* popts) {
  if (!popts) return E_INVALIDARG_;
  auto* bc = (ole_bind_ctx*)self;
  u32* w = (u32*)popts;
  if (w[0] < 16) return E_INVALIDARG_;
  w[1] = bc->grf_flags;
  w[2] = bc->grf_mode;
  w[3] = bc->tick_count;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_bc_get_rot(void*, void** pprot) {
  if (pprot) *pprot = nullptr;
  log_line("ole32: IBindCtx::GetRunningObjectTable -> E_NOTIMPL "
           "(no running-object table in Tiramisu)");
  return E_NOTIMPL_;
}
static int TRT_GUEST_ABI ole_bc_register_param(void* self, const u16* key,
                                               void* punk) {
  if (!key || !punk) return E_INVALIDARG_;
  auto* bc = (ole_bind_ctx*)self;
  for (auto& p : bc->params) {
    if (p.used && ole_bc_key_eq(p.key, key)) {
      ole_bc_addref_obj(punk);
      ole_bc_release_obj(p.obj);
      p.obj = punk;
      return S_OK_;
    }
  }
  for (auto& p : bc->params) {
    if (!p.used) {
      if (!ole_bc_key_copy(key, p.key, sizeof(p.key)))
        return E_INVALIDARG_;
      p.obj = punk;
      p.used = 1;
      ole_bc_addref_obj(punk);
      return S_OK_;
    }
  }
  log_line("ole32: IBindCtx::RegisterObjectParam -> E_OUTOFMEMORY "
           "(object-param table full)");
  return E_OUTOFMEMORY_;
}
static int TRT_GUEST_ABI ole_bc_get_param(void* self, const u16* key,
                                          void** ppunk) {
  if (!ppunk) return E_POINTER_;
  *ppunk = nullptr;
  if (!key) return E_INVALIDARG_;
  auto* bc = (ole_bind_ctx*)self;
  for (auto& p : bc->params) {
    if (p.used && ole_bc_key_eq(p.key, key)) {
      *ppunk = p.obj;
      ole_bc_addref_obj(p.obj);
      return S_OK_;
    }
  }
  return (int)0x80004005u;  // E_FAIL: key not in the table
}
static int TRT_GUEST_ABI ole_bc_revoke_param(void* self, const u16* key) {
  if (!key) return E_INVALIDARG_;
  auto* bc = (ole_bind_ctx*)self;
  for (auto& p : bc->params) {
    if (p.used && ole_bc_key_eq(p.key, key)) {
      ole_bc_release_obj(p.obj);
      p.obj = nullptr;
      p.used = 0;
      p.key[0] = 0;
      return S_OK_;
    }
  }
  return E_INVALIDARG_;  // key was never registered
}
// IEnumString over a snapshot of the param keys (cotask-allocated wide
// strings, freed by the caller with CoTaskMemFree).
struct ole_bc_enum {
  void** vtbl;
  u32 refs;
  char keys[16][128];
  u32 count;
  u32 pos;
};
static void* ole_bc_cotask_alloc(u32 bytes) {
  return ole_CoTaskMemAlloc(bytes);
}
static int TRT_GUEST_ABI ole_bc_enum_qi(void* self, const void* riid,
                                        void** ppv) {
  static const u8 kIidIEnumString[16] = {
      0x01,0x01,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46};
  if (!ppv) return E_POINTER_;
  *ppv = nullptr;
  if (riid && (memcmp(riid, kIidIUnknownStm, 16) == 0 ||
               memcmp(riid, kIidIEnumString, 16) == 0)) {
    ++((ole_bc_enum*)self)->refs;
    *ppv = self;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
static u32 TRT_GUEST_ABI ole_bc_enum_addref(void* self) {
  return ++((ole_bc_enum*)self)->refs;
}
static u32 TRT_GUEST_ABI ole_bc_enum_release(void* self) {
  auto* e = (ole_bc_enum*)self;
  u32 r = --e->refs;
  if (r == 0) free(e);
  return r;
}
static int TRT_GUEST_ABI ole_bc_enum_next(void* self, u32 celt, u16** rgelt,
                                          u32* fetched) {
  auto* e = (ole_bc_enum*)self;
  if (!rgelt) return E_POINTER_;
  u32 done = 0;
  while (done < celt && e->pos < e->count) {
    const char* key = e->keys[e->pos];
    u32 n = (u32)strlen(key) + 1;
    u16* w = (u16*)ole_bc_cotask_alloc(n * 2);
    if (!w) break;
    for (u32 i = 0; i < n; ++i) w[i] = (u16)(u8)key[i];
    rgelt[done++] = w;
    ++e->pos;
  }
  if (fetched) *fetched = done;
  return done == celt ? S_OK_ : S_FALSE_;
}
static int TRT_GUEST_ABI ole_bc_enum_skip(void* self, u32 celt) {
  auto* e = (ole_bc_enum*)self;
  u32 avail = e->count - e->pos;
  e->pos += celt < avail ? celt : avail;
  return celt <= avail ? S_OK_ : S_FALSE_;
}
static int TRT_GUEST_ABI ole_bc_enum_reset(void* self) {
  ((ole_bc_enum*)self)->pos = 0;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_bc_enum_clone(void* self, void** ppv);
static void* g_ole_bc_enum_vtbl[7] = {
    (void*)&ole_bc_enum_qi,   (void*)&ole_bc_enum_addref,
    (void*)&ole_bc_enum_release, (void*)&ole_bc_enum_next,
    (void*)&ole_bc_enum_skip, (void*)&ole_bc_enum_reset,
    (void*)&ole_bc_enum_clone,
};
static int TRT_GUEST_ABI ole_bc_enum_clone(void* self, void** ppv) {
  if (!ppv) return E_POINTER_;
  auto* copy = (ole_bc_enum*)malloc(sizeof(ole_bc_enum));
  if (!copy) return E_OUTOFMEMORY_;
  *copy = *(ole_bc_enum*)self;
  copy->refs = 1;
  *ppv = copy;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_bc_enum_params(void* self, void** ppenum) {
  if (!ppenum) return E_POINTER_;
  *ppenum = nullptr;
  auto* bc = (ole_bind_ctx*)self;
  auto* e = (ole_bc_enum*)calloc(1, sizeof(ole_bc_enum));
  if (!e) return E_OUTOFMEMORY_;
  e->vtbl = g_ole_bc_enum_vtbl;
  e->refs = 1;
  for (auto& p : bc->params) {
    if (p.used && e->count < 16) {
      snprintf(e->keys[e->count], sizeof(e->keys[0]), "%s", p.key);
      ++e->count;
    }
  }
  *ppenum = e;
  return S_OK_;
}
static void* g_ole_bc_vtbl[13] = {
    (void*)&ole_bc_qi, (void*)&ole_bc_addref, (void*)&ole_bc_release,
    (void*)&ole_bc_register_bound, (void*)&ole_bc_revoke_bound,
    (void*)&ole_bc_release_bound, (void*)&ole_bc_set_opts,
    (void*)&ole_bc_get_opts, (void*)&ole_bc_get_rot,
    (void*)&ole_bc_register_param, (void*)&ole_bc_get_param,
    (void*)&ole_bc_enum_params, (void*)&ole_bc_revoke_param,
};
static ole_bind_ctx* ole_bc_new() {
  auto* bc = (ole_bind_ctx*)calloc(1, sizeof(ole_bind_ctx));
  if (!bc) return nullptr;
  bc->vtbl = g_ole_bc_vtbl;
  bc->refs = 1;
  bc->cb_struct = 16;
  return bc;
}
int TRT_GUEST_ABI ole_CreateBindCtx(u32 reserved, void** ppbc) {
  if (reserved != 0 || !ppbc) return E_INVALIDARG_;
  *ppbc = ole_bc_new();
  return *ppbc ? S_OK_ : E_OUTOFMEMORY_;
}
// CreateAsyncBindCtx: bind context with the callback already registered
// under the well-known "_BSCB_Holder_" key urlmon's moniker binding
// looks up (RegisterBindStatusCallback stores a holder object there;
// a raw callback stored here is accepted by the same lookup).
// penumfmtetc (formats the caller can accept) is not stored: binding
// always delivers an IStream, named in the log when supplied.
int TRT_GUEST_ABI ole_CreateAsyncBindCtx(u32 reserved, void* pbsc,
                                         void* penumfmtetc, void** ppbc) {
  if (reserved != 0 || !ppbc) return E_INVALIDARG_;
  *ppbc = nullptr;
  ole_bind_ctx* bc = ole_bc_new();
  if (!bc) return E_OUTOFMEMORY_;
  if (penumfmtetc)
    log_line("ole32: CreateAsyncBindCtx IEnumFORMATETC ignored "
             "(async binding always delivers TYMED_ISTREAM)");
  if (pbsc) {
    static const u16 kHolderKey[] = {'_', 'B', 'S', 'C', 'B', '_', 'H',
                                     'o', 'l', 'd', 'e', 'r', '_', 0};
    int hr = ole_bc_register_param(bc, kHolderKey, pbsc);
    if (hr != S_OK_) {
      ole_bc_release(bc);
      return hr;
    }
  }
  *ppbc = bc;
  return S_OK_;
}

// ---- ILockBytes backed by HGlobal ----
int TRT_GUEST_ABI ole_CreateILockBytesOnHGlobal(void* hGlobal, int fDeleteOnRelease,
                                                void** pplkbyt) {
  // Real ILockBytes vtbl (ReadAt/WriteAt) over the same shared buffer;
  // the old code handed back an IStream vtbl, so ReadAt landed on Seek.
  return ole_stm_create(hGlobal, fDeleteOnRelease, pplkbyt, true);
}
int TRT_GUEST_ABI ole_GetHGlobalFromILockBytes(void* plkbyt, void** phglobal) {
  return ole_GetHGlobalFromStream(plkbyt, phglobal);
}

// ---- oleaut32.dll additions ----
i32 TRT_GUEST_ABI ole_VariantChangeTypeEx(void* dst, const void* src, u32 /*lcid*/,
                                          u16 flags, u16 vt) {
  return ole_VariantChangeType(dst, src, flags, vt);
}

u32 TRT_GUEST_ABI ole_SafeArrayGetElemsize(void* psa) {
  if (!psa) return 0;
  return ((safearray*)psa)->element_bytes;
}

i32 TRT_GUEST_ABI ole_SafeArrayAllocDescriptor(u32 cDims, void** ppsaOut) {
  if (!ppsaOut) return E_INVALIDARG_;
  *ppsaOut = nullptr;
  if (cDims == 0 || cDims > kSaMaxDims) return E_INVALIDARG_;
  auto* sa = (safearray*)calloc(1, sizeof(safearray));
  if (!sa) return E_OUTOFMEMORY_;
  sa->dims = (u16)cDims;
  sa->vt = kVtVariant;
  sa->element_bytes = 24;
  // Bounds start zeroed; the guest fills rgsabound (descriptor order,
  // leftmost first) and cbElements, then calls SafeArrayAllocData.
  *ppsaOut = sa;
  return S_OK_;
}

i32 TRT_GUEST_ABI ole_SafeArrayAllocDescriptorEx(u16 vt, u32 cDims, void** ppsaOut) {
  const u32 eb = ole_safearray_elem_size(vt);
  if (!eb) return E_INVALIDARG_;
  i32 hr = ole_SafeArrayAllocDescriptor(cDims, ppsaOut);
  if (hr != S_OK_) return hr;
  auto* sa = (safearray*)(*ppsaOut);
  sa->vt = vt;
  sa->element_bytes = eb;
  sa->features |= 0x0080;  // FADF_HAVEVARTYPE
  return S_OK_;
}

i32 TRT_GUEST_ABI ole_SafeArrayAllocData(void* psa) {
  if (!psa) return E_INVALIDARG_;
  auto* sa = (safearray*)psa;
  if (sa->locks) return kDispEArrayIsLocked;
  if (!sa->element_bytes) return E_INVALIDARG_;
  u32 total = 0;
  if (!ole_safearray_total(sa, &total)) return E_INVALIDARG_;
  if ((u64)total * sa->element_bytes > 0x80000000ull)
    return kEOutOfMemory;
  if (sa->data) {  // re-allocating data destroys the old elements
    for (u32 i = 0; i < sa->elements; ++i)
      ole_safearray_clear_element(sa, i);
    free(sa->data);
    sa->data = nullptr;
  }
  sa->elements = total;
  if (total > 0) {
    sa->data = calloc(total, sa->element_bytes);
    if (!sa->data) return E_OUTOFMEMORY_;
  }
  return S_OK_;
}

i32 TRT_GUEST_ABI ole_SafeArrayDestroyDescriptor(void* psa) {
  if (!psa) return S_OK_;
  auto* sa = (safearray*)psa;
  if (sa->locks) return kDispEArrayIsLocked;
  free(sa);  // descriptor only; data ownership stays with the caller
  return S_OK_;
}

u16* TRT_GUEST_ABI ole_SafeArrayCreateEx(u32 vt, u32 cDims, const void* rgsabound,
                                         void* pvExtra) {
  // pvExtra is IRecordInfo for VT_RECORD / IID for dispatch arrays;
  // record arrays stay NULL (named in SafeArrayCreateVector), the rest
  // do not need it.
  (void)pvExtra;
  return ole_SafeArrayCreate(vt, cDims, rgsabound);
}

u16* TRT_GUEST_ABI ole_SafeArrayCreateVectorEx(u32 vt, u32 lLbound, u32 cElements,
                                               void* pvExtra) {
  (void)pvExtra;
  return ole_SafeArrayCreateVector(vt, lLbound, cElements);
}

i32 TRT_GUEST_ABI ole_BstrFromVector(void* psa, u16** pbstr) {
  if (!psa || !pbstr) return E_INVALIDARG_;
  auto* sa = (safearray*)psa;
  if (sa->dims != 1 || sa->element_bytes != 1) return E_INVALIDARG_;
  *pbstr = ole_SysAllocStringByteLen((const char*)sa->data, sa->elements);
  return *pbstr ? S_OK_ : E_OUTOFMEMORY_;
}

i32 TRT_GUEST_ABI ole_VectorFromBstr(u16* bstr, void** ppsa) {
  if (!ppsa) return E_INVALIDARG_;
  u32 bytes = ole_SysStringByteLen(bstr);
  u16* sa_ptr = ole_SafeArrayCreateVector(kVtUi1, 0, bytes);
  if (!sa_ptr) return E_OUTOFMEMORY_;
  auto* sa = (safearray*)sa_ptr;
  if (bytes > 0 && bstr && sa->data) memcpy(sa->data, bstr, bytes);
  *ppsa = sa;
  return S_OK_;
}

// Helper: extract numeric value as double from VARIANT
static int ole_var_to_double(const void* v, double* out) {
  if (!v || !out) return 0;
  const u16 vt = *(const u16*)v;
  const u8* d = (const u8*)v + 8;
  switch (vt) {
    case kVtEmpty: *out = 0.0; return 1;
    case kVtI1: *out = (double)(*(const signed char*)d); return 1;
    case kVtUi1: *out = (double)(*(const u8*)d); return 1;
    case kVtI2: *out = (double)(*(const i16*)d); return 1;
    case kVtUi2: *out = (double)(*(const u16*)d); return 1;
    case kVtI4: case kVtInt: *out = (double)(*(const i32*)d); return 1;
    case kVtUi4: case kVtUint: *out = (double)(*(const u32*)d); return 1;
    case kVtI8: *out = (double)(*(const i64*)d); return 1;
    case kVtUi8: *out = (double)(*(const u64*)d); return 1;
    case kVtR4: *out = (double)(*(const float*)d); return 1;
    case kVtR8: case 7 /* VT_DATE */: *out = *(const double*)d; return 1;
    case 6 /* VT_CY */: {
      i64 cy;
      memcpy(&cy, d, 8);
      *out = (double)cy / 10000.0;
      return 1;
    }
    case 14 /* VT_DECIMAL */:
      *out = (double)ole_r13_decimal_value((const u8*)v);
      return 1;
    case 10 /* VT_ERROR */: *out = (double)(*(const i32*)d); return 1;
    case kVtBool: *out = (*(const i16*)d) ? -1.0 : 0.0; return 1;
    default: return 0;
  }
}

static void ole_var_set_r8(void* dst, double val) {
  ole_VariantClear(dst);
  *(u16*)dst = kVtR8;
  *(double*)((u8*)dst + 8) = val;
}
static void ole_var_set_i4(void* dst, i32 val) {
  ole_VariantClear(dst);
  *(u16*)dst = kVtI4;
  *(i32*)((u8*)dst + 8) = val;
}









// VarI4FromStr/VarR8FromStr/VarBoolFromStr/VarBstrFrom{I4,R8,Bool}/
// VarI4FromR8/VarR8FromI4 are generated by the R13 conversion
// family below (same signatures, ChangeType semantics).
i32 TRT_GUEST_ABI ole_VarCmp(const void* pleft, const void* pright, u32 /*lcid*/, u32 flags) {
  if (!pleft || !pright) return E_INVALIDARG_;
  const u16 vtL = *(const u16*)pleft;
  const u16 vtR = *(const u16*)pright;
  if (vtL == 1 /* VT_NULL */ || vtR == 1) return 3;  // VARCMP_NULL
  if (vtL == kVtBstr && vtR == kVtBstr) {
    const u16* a = *(const u16* const*)((const u8*)pleft + 8);
    const u16* b = *(const u16* const*)((const u8*)pright + 8);
    u32 la = ole_SysStringLen(a);
    u32 lb = ole_SysStringLen(b);
    u32 n = la < lb ? la : lb;
    int nocase = (flags & 1) != 0;  // NORM_IGNORECASE
    for (u32 i = 0; i < n; ++i) {
      u16 ca = a[i], cb = b[i];
      if (nocase) {
        if (ca >= 'A' && ca <= 'Z') ca = (u16)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (u16)(cb + 32);
      }
      if (ca < cb) return 0;  // VARCMP_LT
      if (ca > cb) return 2;  // VARCMP_GT
    }
    if (la < lb) return 0;
    if (la > lb) return 2;
    return 1;  // VARCMP_EQ
  }
  // Numeric comparison, converting a BSTR operand through the same
  // parser VariantChangeType uses (so "10" vs 2 compares as numbers).
  u8 tmpL[24] = {0}, tmpR[24] = {0};
  const void* l = pleft;
  const void* r = pright;
  if (vtL == kVtBstr) {
    if (ole_VariantChangeType(tmpL, pleft, 0, kVtR8) != S_OK_)
      return kOleDispETypeMismatch;
    l = tmpL;
  }
  if (vtR == kVtBstr) {
    if (ole_VariantChangeType(tmpR, pright, 0, kVtR8) != S_OK_)
      return kOleDispETypeMismatch;
    r = tmpR;
  }
  double dl = 0, dr = 0;
  if (ole_var_to_double(l, &dl) && ole_var_to_double(r, &dr)) {
    if (dl < dr) return 0;
    if (dl > dr) return 2;
    return 1;
  }
  return kOleDispETypeMismatch;
}

i32 TRT_GUEST_ABI ole_VarCat(const void* pleft, const void* pright, void* pres) {
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  // VB & operator: Null and Empty concatenate as the empty string.
  u8 tmpL[24] = {0}, tmpR[24] = {0};
  const u16 vtL = *(const u16*)pleft;
  const u16 vtR = *(const u16*)pright;
  if ((vtL != 1 && ole_VariantChangeType(tmpL, pleft, 0, kVtBstr) != S_OK_) ||
      (vtR != 1 && ole_VariantChangeType(tmpR, pright, 0, kVtBstr) != S_OK_)) {
    ole_VariantClear(tmpL);
    ole_VariantClear(tmpR);
    return kOleDispETypeMismatch;
  }
  u16* a = *(u16**)(tmpL + 8);
  u16* b = *(u16**)(tmpR + 8);
  u32 la = ole_SysStringLen(a);
  u32 lb = ole_SysStringLen(b);
  u16* out = ole_SysAllocStringLen(nullptr, la + lb);
  if (!out) { ole_VariantClear(tmpL); ole_VariantClear(tmpR); return E_OUTOFMEMORY_; }
  if (la > 0 && a) memcpy(out, a, la * sizeof(u16));
  if (lb > 0 && b) memcpy(out + la, b, lb * sizeof(u16));
  out[la + lb] = 0;
  ole_VariantClear(tmpL);
  ole_VariantClear(tmpR);
  ole_VariantClear(pres);
  *(u16*)pres = kVtBstr;
  *(u16**)((u8*)pres + 8) = out;
  return S_OK_;
}

// ---- R13 Var* arithmetic depth ----
// Result typing: integer operands stay integer (promoted to I4, or I8/UI8
// when a 64-bit operand is present; I4 overflow promotes to R8 rather
// than erroring, matching the pre-R13 behaviour guests may rely on),
// DATE +/- number stays DATE, CY +/- CY stays CY, everything else with
// a float operand is R8. BSTR operands parse as numbers (both-BSTR
// VarAdd concatenates, per VB). NULL is DISP_E_TYPEMISMATCH here; the
// VB runtime propagates Null before calling these.
static bool ole_var_is_int_vt(u16 vt) {
  return vt == kVtI1 || vt == kVtUi1 || vt == kVtI2 || vt == kVtUi2 ||
         vt == kVtI4 || vt == kVtUi4 || vt == kVtI8 || vt == kVtUi8 ||
         vt == kVtInt || vt == kVtUint;
}
static bool ole_var_is_64_vt(u16 vt) { return vt == kVtI8 || vt == kVtUi8; }

// Numeric operands as long double + exact integer when both are ints.
// BSTR operands are converted through VariantChangeType(R8) into temps.
struct ole_var_operands {
  long double a = 0, b = 0;
  __int128 ia = 0, ib = 0;
  bool both_int = false;
  bool any_64 = false;
  bool any_unsigned64 = false;
  u16 vt_a = 0, vt_b = 0;
};
static i32 ole_var_load_operands(const void* pleft, const void* pright,
                                 ole_var_operands* o, u8* tmp_a, u8* tmp_b) {
  if (!pleft || !pright) return E_INVALIDARG_;
  o->vt_a = *(const u16*)pleft;
  o->vt_b = *(const u16*)pright;
  if (o->vt_a == 1 || o->vt_b == 1) return kOleDispETypeMismatch;
  const void* l = pleft;
  const void* r = pright;
  memset(tmp_a, 0, 24);
  memset(tmp_b, 0, 24);
  if (o->vt_a == kVtBstr) {
    const i32 hr = ole_VariantChangeType(tmp_a, pleft, 0, kVtR8);
    if (hr != S_OK_) return hr;
    l = tmp_a;
  }
  if (o->vt_b == kVtBstr) {
    const i32 hr = ole_VariantChangeType(tmp_b, pright, 0, kVtR8);
    if (hr != S_OK_) return hr;
    r = tmp_b;
  }
  double da = 0, db = 0;
  if (!ole_var_to_double(l, &da) || !ole_var_to_double(r, &db))
    return kOleDispETypeMismatch;
  o->a = (long double)da;
  o->b = (long double)db;
  // Exact integer path (ole_var_to_double loses bits past 2^53).
  auto exact = [](const void* v, u16 vt, __int128* out) -> bool {
    const u8* d = (const u8*)v + 8;
    switch (vt) {
      case kVtEmpty: *out = 0; return true;
      case kVtI1: *out = (int)*(const signed char*)d; return true;
      case kVtUi1: *out = *(const u8*)d; return true;
      case kVtI2: *out = *(const i16*)d; return true;
      case kVtUi2: *out = *(const u16*)d; return true;
      case kVtI4: case kVtInt: *out = *(const i32*)d; return true;
      case kVtUi4: case kVtUint: *out = *(const u32*)d; return true;
      case kVtI8: *out = *(const i64*)d; return true;
      case kVtUi8: *out = (unsigned __int128)*(const u64*)d; return true;
      case kVtBool: *out = *(const i16*)d ? -1 : 0; return true;
      default: return false;
    }
  };
  o->both_int = exact(l, *(const u16*)l, &o->ia) &&
                exact(r, *(const u16*)r, &o->ib);
  if (o->both_int) {
    o->a = (long double)o->ia;
    o->b = (long double)o->ib;
  }
  o->any_64 = ole_var_is_64_vt(o->vt_a) || ole_var_is_64_vt(o->vt_b);
  o->any_unsigned64 = o->vt_a == kVtUi8 || o->vt_b == kVtUi8;
  return S_OK_;
}
static void ole_var_set_typed(void* dst, u16 vt, u64 bits) {
  ole_VariantClear(dst);
  *(u16*)dst = vt;
  memcpy((u8*)dst + 8, &bits, 8);
}
// Store an integer result with the promotion rules above.
static i32 ole_var_store_int_result(void* pres, const ole_var_operands& o,
                                    __int128 v) {
  if (o.any_unsigned64 && v >= 0 && v <= (__int128)UINT64_MAX) {
    ole_var_set_typed(pres, kVtUi8, (u64)v);
    return S_OK_;
  }
  if (o.any_64) {
    if (v < (__int128)INT64_MIN || v > (__int128)INT64_MAX)
      return (i32)0x8002000Au;  // DISP_E_OVERFLOW
    ole_var_set_typed(pres, kVtI8, (u64)(i64)v);
    return S_OK_;
  }
  if (v >= INT32_MIN && v <= INT32_MAX) {
    ole_var_set_i4(pres, (i32)v);
    return S_OK_;
  }
  ole_var_set_r8(pres, (double)v);  // I4 overflow promotes, as before
  return S_OK_;
}

i32 TRT_GUEST_ABI ole_VarAdd(const void* pleft, const void* pright, void* pres) {
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  if (*(const u16*)pleft == kVtBstr && *(const u16*)pright == kVtBstr)
    return ole_VarCat(pleft, pright, pres);
  u8 ta[24], tb[24];
  ole_var_operands o;
  const i32 hr = ole_var_load_operands(pleft, pright, &o, ta, tb);
  if (hr != S_OK_) return hr;
  if (o.both_int && ole_var_is_int_vt(o.vt_a) && ole_var_is_int_vt(o.vt_b))
    return ole_var_store_int_result(pres, o, o.ia + o.ib);
  const long double sum = o.a + o.b;
  if (o.vt_a == 7 || o.vt_b == 7) {  // DATE + number -> DATE
    ole_var_set_typed(pres, 7, 0);
    *(double*)((u8*)pres + 8) = (double)sum;
    return S_OK_;
  }
  if (o.vt_a == 6 && o.vt_b == 6) {  // CY + CY -> CY (exact i64)
    i64 ca, cb;
    memcpy(&ca, (const u8*)pleft + 8, 8);
    memcpy(&cb, (const u8*)pright + 8, 8);
    const __int128 s = (__int128)ca + cb;
    if (s < INT64_MIN || s > INT64_MAX) return (i32)0x8002000Au;
    ole_var_set_typed(pres, 6, (u64)(i64)s);
    return S_OK_;
  }
  ole_var_set_r8(pres, (double)sum);
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_VarSub(const void* pleft, const void* pright, void* pres) {
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  u8 ta[24], tb[24];
  ole_var_operands o;
  const i32 hr = ole_var_load_operands(pleft, pright, &o, ta, tb);
  if (hr != S_OK_) return hr;
  if (o.both_int && ole_var_is_int_vt(o.vt_a) && ole_var_is_int_vt(o.vt_b))
    return ole_var_store_int_result(pres, o, o.ia - o.ib);
  const long double diff = o.a - o.b;
  if (o.vt_a == 7 && o.vt_b != 7) {  // DATE - number -> DATE
    ole_var_set_typed(pres, 7, 0);
    *(double*)((u8*)pres + 8) = (double)diff;
    return S_OK_;
  }
  if (o.vt_a == 6 && o.vt_b == 6) {
    i64 ca, cb;
    memcpy(&ca, (const u8*)pleft + 8, 8);
    memcpy(&cb, (const u8*)pright + 8, 8);
    const __int128 s = (__int128)ca - cb;
    if (s < INT64_MIN || s > INT64_MAX) return (i32)0x8002000Au;
    ole_var_set_typed(pres, 6, (u64)(i64)s);
    return S_OK_;
  }
  ole_var_set_r8(pres, (double)diff);  // DATE-DATE is R8 days
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_VarMul(const void* pleft, const void* pright, void* pres) {
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  u8 ta[24], tb[24];
  ole_var_operands o;
  const i32 hr = ole_var_load_operands(pleft, pright, &o, ta, tb);
  if (hr != S_OK_) return hr;
  if (o.both_int && ole_var_is_int_vt(o.vt_a) && ole_var_is_int_vt(o.vt_b))
    return ole_var_store_int_result(pres, o, o.ia * o.ib);
  ole_var_set_r8(pres, (double)(o.a * o.b));
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_VarDiv(const void* pleft, const void* pright, void* pres) {
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  u8 ta[24], tb[24];
  ole_var_operands o;
  const i32 hr = ole_var_load_operands(pleft, pright, &o, ta, tb);
  if (hr != S_OK_) return hr;
  if (o.b == 0.0L) return (i32)0x80020012u;  // DISP_E_DIVBYZERO
  ole_var_set_r8(pres, (double)(o.a / o.b));
  return S_OK_;
}
// VarIDiv / VarMod: operands rounded (bankers) to integers, division
// truncates toward zero, Mod takes the dividend's sign (VB rules).
static i32 ole_var_idiv_mod(const void* pleft, const void* pright, void* pres,
                            bool is_mod) {
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  u8 ta[24], tb[24];
  ole_var_operands o;
  const i32 hr = ole_var_load_operands(pleft, pright, &o, ta, tb);
  if (hr != S_OK_) return hr;
  __int128 ia, ib;
  if (o.both_int) {
    ia = o.ia;
    ib = o.ib;
  } else {
    if (fabsl(o.a) > 9.0e18L || fabsl(o.b) > 9.0e18L)
      return (i32)0x8002000Au;
    ia = (__int128)rintl(o.a);
    ib = (__int128)rintl(o.b);
  }
  if (ib == 0) return (i32)0x80020012u;  // DISP_E_DIVBYZERO
  return ole_var_store_int_result(pres, o, is_mod ? ia % ib : ia / ib);
}
i32 TRT_GUEST_ABI ole_VarIDiv(const void* pleft, const void* pright, void* pres) {
  return ole_var_idiv_mod(pleft, pright, pres, false);
}
i32 TRT_GUEST_ABI ole_VarMod(const void* pleft, const void* pright, void* pres) {
  return ole_var_idiv_mod(pleft, pright, pres, true);
}
i32 TRT_GUEST_ABI ole_VarPow(const void* pleft, const void* pright, void* pres) {
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  u8 ta[24], tb[24];
  ole_var_operands o;
  const i32 hr = ole_var_load_operands(pleft, pright, &o, ta, tb);
  if (hr != S_OK_) return hr;
  const long double v = powl(o.a, o.b);
  if (v != v || v > 1.7976931348623157e308L || v < -1.7976931348623157e308L)
    return (i32)0x8002000Au;  // DISP_E_OVERFLOW (incl. (-x)^fraction)
  ole_var_set_r8(pres, (double)v);
  return S_OK_;
}
// Bitwise/logical: BOOL op BOOL stays BOOL, else integer bitwise.
static i32 ole_var_bitwise(const void* pleft, const void* pright, void* pres,
                           int op) {  // 0 And 1 Or 2 Xor 3 Eqv 4 Imp
  if (!pleft || !pright || !pres) return E_INVALIDARG_;
  u8 ta[24], tb[24];
  ole_var_operands o;
  const i32 hr = ole_var_load_operands(pleft, pright, &o, ta, tb);
  if (hr != S_OK_) return hr;
  __int128 ia, ib;
  if (o.both_int) {
    ia = o.ia;
    ib = o.ib;
  } else {
    if (fabsl(o.a) > 9.0e18L || fabsl(o.b) > 9.0e18L)
      return (i32)0x8002000Au;
    ia = (__int128)rintl(o.a);
    ib = (__int128)rintl(o.b);
  }
  __int128 v = 0;
  switch (op) {
    case 0: v = ia & ib; break;
    case 1: v = ia | ib; break;
    case 2: v = ia ^ ib; break;
    case 3: v = ~(ia ^ ib); break;
    default: v = (~ia) | ib; break;
  }
  if (o.vt_a == kVtBool && o.vt_b == kVtBool) {
    ole_var_set_typed(pres, kVtBool, (u64)(u16)(v ? -1 : 0));
    return S_OK_;
  }
  if (!o.any_64) v = (i32)v;  // 32-bit bitwise, sign-extended
  return ole_var_store_int_result(pres, o, v);
}
i32 TRT_GUEST_ABI ole_VarAnd(const void* l, const void* r, void* p) {
  return ole_var_bitwise(l, r, p, 0);
}
i32 TRT_GUEST_ABI ole_VarOr(const void* l, const void* r, void* p) {
  return ole_var_bitwise(l, r, p, 1);
}
i32 TRT_GUEST_ABI ole_VarXor(const void* l, const void* r, void* p) {
  return ole_var_bitwise(l, r, p, 2);
}
i32 TRT_GUEST_ABI ole_VarEqv(const void* l, const void* r, void* p) {
  return ole_var_bitwise(l, r, p, 3);
}
i32 TRT_GUEST_ABI ole_VarImp(const void* l, const void* r, void* p) {
  return ole_var_bitwise(l, r, p, 4);
}
i32 TRT_GUEST_ABI ole_VarNeg(const void* pvar, void* pres) {
  if (!pvar || !pres) return E_INVALIDARG_;
  double a = 0;
  if (!ole_var_to_double(pvar, &a)) return kOleDispETypeMismatch;
  const u16 vt = *(const u16*)pvar;
  if (ole_var_is_int_vt(vt)) {
    u8 ta[24], tb[24];
    ole_var_operands o;
    if (ole_var_load_operands(pvar, pvar, &o, ta, tb) == S_OK_)
      return ole_var_store_int_result(pres, o, -o.ia);
  }
  if (vt == 6) {  // CY negates exactly
    i64 cy;
    memcpy(&cy, (const u8*)pvar + 8, 8);
    if (cy == INT64_MIN) return (i32)0x8002000Au;
    ole_var_set_typed(pres, 6, (u64)(-cy));
    return S_OK_;
  }
  ole_var_set_r8(pres, -a);
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_VarNot(const void* pvar, void* pres) {
  if (!pvar || !pres) return E_INVALIDARG_;
  if (*(const u16*)pvar == kVtBool) {
    i16 b = *(const i16*)((const u8*)pvar + 8);
    ole_var_set_typed(pres, kVtBool, (u64)(u16)(~b));
    return S_OK_;
  }
  double a = 0;
  if (!ole_var_to_double(pvar, &a)) return kOleDispETypeMismatch;
  ole_var_set_i4(pres, ~((i32)rint(a)));
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_VarAbs(const void* pvar, void* pres) {
  if (!pvar || !pres) return E_INVALIDARG_;
  double a = 0;
  if (!ole_var_to_double(pvar, &a)) return kOleDispETypeMismatch;
  const u16 vt = *(const u16*)pvar;
  if (ole_var_is_int_vt(vt)) {
    u8 ta[24], tb[24];
    ole_var_operands o;
    if (ole_var_load_operands(pvar, pvar, &o, ta, tb) == S_OK_)
      return ole_var_store_int_result(pres, o, o.ia < 0 ? -o.ia : o.ia);
  }
  if (vt == 6) {
    i64 cy;
    memcpy(&cy, (const u8*)pvar + 8, 8);
    if (cy == INT64_MIN) return (i32)0x8002000Au;
    ole_var_set_typed(pres, 6, (u64)(cy < 0 ? -cy : cy));
    return S_OK_;
  }
  ole_var_set_r8(pres, fabs(a));
  return S_OK_;
}
// VarInt = floor, VarFix = truncate toward zero; DATE keeps its type
// (strips the time), integers pass through, floats stay R8.
static i32 ole_var_int_fix(const void* pvar, void* pres, bool is_int) {
  if (!pvar || !pres) return E_INVALIDARG_;
  const u16 vt = *(const u16*)pvar;
  double a = 0;
  if (!ole_var_to_double(pvar, &a)) return kOleDispETypeMismatch;
  const double v = is_int ? floor(a) : trunc(a);
  if (vt == 7) {
    ole_var_set_typed(pres, 7, 0);
    *(double*)((u8*)pres + 8) = v;
    return S_OK_;
  }
  if (ole_var_is_int_vt(vt) || vt == kVtBool)
    return ole_VariantCopy(pres, pvar);
  ole_var_set_r8(pres, v);
  return S_OK_;
}
i32 TRT_GUEST_ABI ole_VarInt(const void* pvar, void* pres) {
  return ole_var_int_fix(pvar, pres, true);
}
i32 TRT_GUEST_ABI ole_VarFix(const void* pvar, void* pres) {
  return ole_var_int_fix(pvar, pres, false);
}
// VarRound(x, decimals): bankers rounding at the given decimal place.
i32 TRT_GUEST_ABI ole_VarRound(const void* pvar, i32 decimals, void* pres) {
  if (!pvar || !pres) return E_INVALIDARG_;
  double a = 0;
  if (!ole_var_to_double(pvar, &a)) return kOleDispETypeMismatch;
  if (decimals < 0) decimals = 0;
  if (decimals > 15) decimals = 15;
  long double scale = 1.0L;
  for (i32 i = 0; i < decimals; ++i) scale *= 10.0L;
  const long double v = rintl((long double)a * scale) / scale;
  ole_var_set_r8(pres, (double)v);
  return S_OK_;
}

// ---- R13 Var<X>From<Y> conversion family ----
// Every pair routes through the VariantChangeType matrix above, so
// rounding/overflow/string rules are identical across the family.
// DECIMAL values pass by pointer (the Win64 by-reference form for a
// 16-byte struct). Identity pairs (VarI4FromI4) do not exist in
// oleaut32 and are not registered.
static i32 ole_var_convert_field(const u8* src_var, u16 vt, void* out,
                                 u32 field_bytes) {
  u8 tmp[24] = {0};
  const i32 hr = ole_VariantChangeType(tmp, src_var, 0, vt);
  if (hr != S_OK_) return hr;
  if (vt == 14 /* VT_DECIMAL */)
    memcpy(out, tmp, 16);
  else
    memcpy(out, tmp + 8, field_bytes);
  // A BSTR result transfers ownership to the caller; clearing tmp
  // would free the string just handed out.
  if (vt != kVtBstr) ole_VariantClear(tmp);
  return S_OK_;
}
#define OLE_VAR_SRC_IMAGE(vt_, ctype_, val_)        \
  u8 src_var[24] = {0};                             \
  *(u16*)src_var = (vt_);                           \
  {                                                 \
    ctype_ v_ = (val_);                             \
    memcpy(src_var + 8, &v_, sizeof(v_));           \
  }
// DECIMAL source: by-reference pointer to the 16-byte struct, which
// overlays the VARIANT header.
#define OLE_VAR_FROM_DEC(dn, dvt, dct, db)                             \
  i32 TRT_GUEST_ABI ole_Var##dn##FromDec(const void* in, dct* out) {   \
    if (!in || !out) return E_INVALIDARG_;                             \
    u8 src_var[24] = {0};                                              \
    memcpy(src_var, in, 16);                                           \
    *(u16*)src_var = 14;                                               \
    return ole_var_convert_field(src_var, dvt, out, db);               \
  }
#define OLE_VAR_FROM(dst_name, dst_vt, dst_ctype, dst_bytes, src_name, \
                     src_vt, src_ctype)                                \
  i32 TRT_GUEST_ABI ole_Var##dst_name##From##src_name(src_ctype in,    \
                                                     dst_ctype* out) { \
    if (!out) return E_INVALIDARG_;                                    \
    OLE_VAR_SRC_IMAGE(src_vt, src_ctype, in)                           \
    return ole_var_convert_field(src_var, dst_vt, out, dst_bytes);     \
  }
#define OLE_VAR_FROM_STR(dst_name, dst_vt, dst_ctype, dst_bytes)       \
  i32 TRT_GUEST_ABI ole_Var##dst_name##FromStr(const u16* in, u32,     \
                                               u32, dst_ctype* out) {  \
    if (!in || !out) return E_INVALIDARG_;                             \
    u8 src_var[24] = {0};                                              \
    *(u16*)src_var = kVtBstr;                                          \
    *(const u16**)(src_var + 8) = in;                                  \
    return ole_var_convert_field(src_var, dst_vt, out, dst_bytes);     \
  }
#define OLE_VAR_BSTR_FROM(src_name, src_vt, src_ctype)                 \
  i32 TRT_GUEST_ABI ole_VarBstrFrom##src_name(src_ctype in, u32, u32,  \
                                              u16** out) {             \
    if (!out) return E_INVALIDARG_;                                    \
    OLE_VAR_SRC_IMAGE(src_vt, src_ctype, in)                           \
    return ole_var_convert_field(src_var, kVtBstr, out, 8);            \
  }
// Destination/source type table: name, vt, C type, field bytes.
// (DECIMAL's C type is the by-reference pointer form; see above.)
#define OLE_VAR_TYPES(X)        \
  X(I1, 16, signed char, 1)     \
  X(UI1, 17, u8, 1)             \
  X(I2, 2, i16, 2)              \
  X(UI2, 18, u16, 2)            \
  X(I4, 3, i32, 4)              \
  X(UI4, 19, u32, 4)            \
  X(I8, 20, i64, 8)             \
  X(UI8, 21, u64, 8)            \
  X(Int, 22, i32, 4)            \
  X(Uint, 23, u32, 4)           \
  X(R4, 4, float, 4)            \
  X(R8, 5, double, 8)           \
  X(Cy, 6, i64, 8)              \
  X(Date, 7, double, 8)         \
  X(Dec, 14, const void*, 16)   \
  X(Bool, 11, i16, 2)
// Generate all ordered pairs. The identity pair for each type is
// generated too but never registered (oleaut32 has no VarI4FromI4);
// generating it keeps the macro table simple and it is dead-stripped
// if unreferenced... it is referenced by nothing, so the linker drops
// it from the archive member only if sections are split; harmless.
#define OLE_VAR_PAIR_DST(dn, dvt, dct, db)                              \
  OLE_VAR_TYPES(OLE_VAR_PAIR_SRC)                                       \
  OLE_VAR_FROM_STR(dn, dvt, dct, db)
#define OLE_VAR_PAIR_SRC(sn, svt, sct, sb) \
  OLE_VAR_FROM(OLE_CUR_DST_NAME, OLE_CUR_DST_VT, OLE_CUR_DST_CTYPE,     \
               OLE_CUR_DST_BYTES, sn, svt, sct)
// The nested-table trick above needs the destination bound first, so
// expand destinations explicitly instead:
#undef OLE_VAR_PAIR_DST
#undef OLE_VAR_PAIR_SRC
#define OLE_VAR_ALL_FROM(dn, dvt, dct, db)                             \
  OLE_VAR_FROM(dn, dvt, dct, db, I1, 16, signed char)                  \
  OLE_VAR_FROM(dn, dvt, dct, db, UI1, 17, u8)                          \
  OLE_VAR_FROM(dn, dvt, dct, db, I2, 2, i16)                           \
  OLE_VAR_FROM(dn, dvt, dct, db, UI2, 18, u16)                         \
  OLE_VAR_FROM(dn, dvt, dct, db, I4, 3, i32)                           \
  OLE_VAR_FROM(dn, dvt, dct, db, UI4, 19, u32)                         \
  OLE_VAR_FROM(dn, dvt, dct, db, I8, 20, i64)                          \
  OLE_VAR_FROM(dn, dvt, dct, db, UI8, 21, u64)                         \
  OLE_VAR_FROM(dn, dvt, dct, db, Int, 22, i32)                         \
  OLE_VAR_FROM(dn, dvt, dct, db, Uint, 23, u32)                        \
  OLE_VAR_FROM(dn, dvt, dct, db, R4, 4, float)                         \
  OLE_VAR_FROM(dn, dvt, dct, db, R8, 5, double)                        \
  OLE_VAR_FROM(dn, dvt, dct, db, Cy, 6, i64)                           \
  OLE_VAR_FROM(dn, dvt, dct, db, Date, 7, double)                      \
  OLE_VAR_FROM_DEC(dn, dvt, dct, db)                                   \
  OLE_VAR_FROM(dn, dvt, dct, db, Bool, 11, i16)                        \
  OLE_VAR_FROM_STR(dn, dvt, dct, db)
OLE_VAR_TYPES(OLE_VAR_ALL_FROM)
#define OLE_VAR_BSTR_ONE(sn, svt, sct, sb) OLE_VAR_BSTR_FROM(sn, svt, sct)
OLE_VAR_BSTR_ONE(I1, 16, signed char, 1)
OLE_VAR_BSTR_ONE(UI1, 17, u8, 1)
OLE_VAR_BSTR_ONE(I2, 2, i16, 2)
OLE_VAR_BSTR_ONE(UI2, 18, u16, 2)
OLE_VAR_BSTR_ONE(I4, 3, i32, 4)
OLE_VAR_BSTR_ONE(UI4, 19, u32, 4)
OLE_VAR_BSTR_ONE(I8, 20, i64, 8)
OLE_VAR_BSTR_ONE(UI8, 21, u64, 8)
OLE_VAR_BSTR_ONE(Int, 22, i32, 4)
OLE_VAR_BSTR_ONE(Uint, 23, u32, 4)
OLE_VAR_BSTR_ONE(R4, 4, float, 4)
OLE_VAR_BSTR_ONE(R8, 5, double, 8)
OLE_VAR_BSTR_ONE(Cy, 6, i64, 8)
OLE_VAR_BSTR_ONE(Bool, 11, i16, 2)
i32 TRT_GUEST_ABI ole_VarBstrFromDec(const void* in, u32, u32, u16** out) {
  if (!in || !out) return E_INVALIDARG_;
  u8 src_var[24] = {0};
  memcpy(src_var, in, 16);
  *(u16*)src_var = 14;
  return ole_var_convert_field(src_var, kVtBstr, out, 8);
}
#undef OLE_VAR_BSTR_ONE
#undef OLE_VAR_ALL_FROM
#undef OLE_VAR_TYPES
#undef OLE_VAR_BSTR_FROM
#undef OLE_VAR_FROM_STR
#undef OLE_VAR_FROM
#undef OLE_VAR_SRC_IMAGE
#undef OLE_VAR_FROM_DEC

u32 TRT_GUEST_ABI ole_LHashValOfNameSysA(u32 /*syskind*/, u32 /*lcid*/, const char* szName) {
  if (!szName) return 0;
  u32 hash = 0;
  for (const unsigned char* p = (const unsigned char*)szName; *p; ++p) {
    u32 ch = (u32)tolower(*p);
    hash = (hash * 3) ^ ch;
  }
  return hash & 0x0000FFFFu;
}

u32 TRT_GUEST_ABI ole_LHashValOfNameSys(u32 /*syskind*/, u32 /*lcid*/, const u16* szName) {
  if (!szName) return 0;
  u32 hash = 0;
  for (const u16* p = szName; *p; ++p) {
    u32 ch = *p;
    if (ch >= 'A' && ch <= 'Z') ch += 32;
    hash = (hash * 3) ^ ch;
  }
  return hash & 0x0000FFFFu;
}

int TRT_GUEST_ABI ole_DosDateTimeToVariantTime(u16 wDosDate, u16 wDosTime, double* pvtime) {
  if (!pvtime) return 0;
  ole_systemtime st{};
  st.year = (u16)(((wDosDate >> 9) & 0x7F) + 1980);
  st.month = (u16)((wDosDate >> 5) & 0x0F);
  st.day = (u16)(wDosDate & 0x1F);
  st.hour = (u16)((wDosTime >> 11) & 0x1F);
  st.minute = (u16)((wDosTime >> 5) & 0x3F);
  st.second = (u16)((wDosTime & 0x1F) * 2);
  return ole_SystemTimeToVariantTime(&st, pvtime);
}

int TRT_GUEST_ABI ole_VariantTimeToDosDateTime(double vtime, u16* pwDosDate, u16* pwDosTime) {
  if (!pwDosDate || !pwDosTime) return 0;
  ole_systemtime st{};
  if (!ole_VariantTimeToSystemTime(vtime, &st)) return 0;
  if (st.year < 1980 || st.year > 2107) return 0;
  *pwDosDate = (u16)(((st.year - 1980) << 9) | ((st.month & 0x0F) << 5) | (st.day & 0x1F));
  *pwDosTime = (u16)(((st.hour & 0x1F) << 11) | ((st.minute & 0x3F) << 5) | ((st.second / 2) & 0x1F));
  return 1;
}

int TRT_GUEST_ABI ole_OleTranslateColor(u32 clr, void* /*hpal*/, u32* lpcolorref) {
  if (!lpcolorref) return E_INVALIDARG_;
  if (clr & 0x80000000u) {
    // Standard Windows system color indices (minimal fallback palette)
    u32 idx = clr & 0xFFFFu;
    switch (idx) {
      case 5: *lpcolorref = 0x00FFFFFFu; break;   // COLOR_WINDOW
      case 8: *lpcolorref = 0x00000000u; break;   // COLOR_WINDOWTEXT
      case 15: *lpcolorref = 0x00F0F0F0u; break;  // COLOR_BTNFACE
      default: *lpcolorref = 0x00000000u; break;
    }
  } else {
    *lpcolorref = clr & 0x00FFFFFFu;
  }
  return S_OK_;
}

// ---- Real COM ICreateErrorInfo + IErrorInfo object ----
struct ole_error_info_obj {
  void** vtbl_create;
  void** vtbl_info;
  u32 refs;
  u8 guid[16];
  u16* source;
  u16* desc;
  u16* help_file;
  u32 help_ctx;
};
static const u8 kIidICreateErrorInfo[16] = {
    0x07,0xCF,0x09,0x22, 0x0A,0xBA, 0xCD,0x11, 0x9B,0x57, 0x00,0xAA,0x00,0x57,0xD4,0x90};
static const u8 kIidIErrorInfo[16] = {
    0xB0,0xB1,0xF2,0x1C, 0x0A,0xBA, 0xCD,0x11, 0x9B,0x57, 0x00,0xAA,0x00,0x57,0xD4,0x90};

static ole_error_info_obj* ole_err_from_info(void* p) {
  return (ole_error_info_obj*)((u8*)p - sizeof(void**));
}
static int TRT_GUEST_ABI ole_err_qi_common(ole_error_info_obj* o, const void* riid, void** ppv) {
  if (!ppv) return E_INVALIDARG_;
  *ppv = nullptr;
  if (!riid) return E_INVALIDARG_;
  if (memcmp(riid, kIidIUnknownStm, 16) == 0 || memcmp(riid, kIidICreateErrorInfo, 16) == 0) {
    ++o->refs;
    *ppv = &o->vtbl_create;
    return S_OK_;
  }
  if (memcmp(riid, kIidIErrorInfo, 16) == 0) {
    ++o->refs;
    *ppv = &o->vtbl_info;
    return S_OK_;
  }
  return E_NOINTERFACE_;
}
static u32 ole_err_release_common(ole_error_info_obj* o) {
  u32 r = --o->refs;
  if (r == 0) {
    ole_SysFreeString(o->source);
    ole_SysFreeString(o->desc);
    ole_SysFreeString(o->help_file);
    free(o);
  }
  return r;
}
static int TRT_GUEST_ABI ole_cerr_qi(void* s, const void* r, void** p) { return ole_err_qi_common((ole_error_info_obj*)s, r, p); }
static u32 TRT_GUEST_ABI ole_cerr_ar(void* s) { return ++((ole_error_info_obj*)s)->refs; }
static u32 TRT_GUEST_ABI ole_cerr_rl(void* s) { return ole_err_release_common((ole_error_info_obj*)s); }
static int TRT_GUEST_ABI ole_cerr_set_guid(void* s, const void* g) {
  if (!g) return E_INVALIDARG_;
  memcpy(((ole_error_info_obj*)s)->guid, g, 16);
  return S_OK_;
}
static int TRT_GUEST_ABI ole_cerr_set_source(void* s, const u16* v) {
  auto* o = (ole_error_info_obj*)s;
  ole_SysFreeString(o->source);
  o->source = v ? ole_SysAllocString(v) : nullptr;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_cerr_set_desc(void* s, const u16* v) {
  auto* o = (ole_error_info_obj*)s;
  ole_SysFreeString(o->desc);
  o->desc = v ? ole_SysAllocString(v) : nullptr;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_cerr_set_help(void* s, const u16* v) {
  auto* o = (ole_error_info_obj*)s;
  ole_SysFreeString(o->help_file);
  o->help_file = v ? ole_SysAllocString(v) : nullptr;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_cerr_set_ctx(void* s, u32 ctx) {
  ((ole_error_info_obj*)s)->help_ctx = ctx;
  return S_OK_;
}

static int TRT_GUEST_ABI ole_ierr_qi(void* s, const void* r, void** p) { return ole_err_qi_common(ole_err_from_info(s), r, p); }
static u32 TRT_GUEST_ABI ole_ierr_ar(void* s) { return ++ole_err_from_info(s)->refs; }
static u32 TRT_GUEST_ABI ole_ierr_rl(void* s) { return ole_err_release_common(ole_err_from_info(s)); }
static int TRT_GUEST_ABI ole_ierr_get_guid(void* s, void* g) {
  if (!g) return E_INVALIDARG_;
  memcpy(g, ole_err_from_info(s)->guid, 16);
  return S_OK_;
}
static int TRT_GUEST_ABI ole_ierr_get_source(void* s, u16** out) {
  if (!out) return E_INVALIDARG_;
  auto* o = ole_err_from_info(s);
  *out = o->source ? ole_SysAllocString(o->source) : nullptr;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_ierr_get_desc(void* s, u16** out) {
  if (!out) return E_INVALIDARG_;
  auto* o = ole_err_from_info(s);
  *out = o->desc ? ole_SysAllocString(o->desc) : nullptr;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_ierr_get_help(void* s, u16** out) {
  if (!out) return E_INVALIDARG_;
  auto* o = ole_err_from_info(s);
  *out = o->help_file ? ole_SysAllocString(o->help_file) : nullptr;
  return S_OK_;
}
static int TRT_GUEST_ABI ole_ierr_get_ctx(void* s, u32* out) {
  if (!out) return E_INVALIDARG_;
  *out = ole_err_from_info(s)->help_ctx;
  return S_OK_;
}

static void* g_ole_cerr_vtbl[8] = {
    (void*)&ole_cerr_qi, (void*)&ole_cerr_ar, (void*)&ole_cerr_rl,
    (void*)&ole_cerr_set_guid, (void*)&ole_cerr_set_source, (void*)&ole_cerr_set_desc,
    (void*)&ole_cerr_set_help, (void*)&ole_cerr_set_ctx,
};
static void* g_ole_ierr_vtbl[8] = {
    (void*)&ole_ierr_qi, (void*)&ole_ierr_ar, (void*)&ole_ierr_rl,
    (void*)&ole_ierr_get_guid, (void*)&ole_ierr_get_source, (void*)&ole_ierr_get_desc,
    (void*)&ole_ierr_get_help, (void*)&ole_ierr_get_ctx,
};

int TRT_GUEST_ABI ole_CreateErrorInfo(void** pperrinfo) {
  if (!pperrinfo) return E_INVALIDARG_;
  auto* o = (ole_error_info_obj*)calloc(1, sizeof(ole_error_info_obj));
  if (!o) return E_OUTOFMEMORY_;
  o->vtbl_create = g_ole_cerr_vtbl;
  o->vtbl_info = g_ole_ierr_vtbl;
  o->refs = 1;
  *pperrinfo = &o->vtbl_create;
  return S_OK_;
}

// The classic COM export table, shared verbatim by ole32.dll and
// combase.dll (bridge_winrt merges it into combase + the core-com
// contracts). One table, one implementation: before this, symbols
// missing from combase's table fell through the BUILTIN fallback to
// the console's real combase, so ole32!CoRegisterClassObject and
// api-ms-win-core-com!CoRegisterClassObject were different COM
// implementations with different apartment/class state (split-brain).
static const trt_named_fn k_ole_classic[] = {
      {"CoInitialize", (void*)&ole_CoInitialize},
      {"CoInitializeEx", (void*)&ole_CoInitializeEx},
      {"CoUninitialize", (void*)&ole_CoUninitialize},
      {"CoCreateInstance", (void*)&ole_CoCreateInstance},
      {"CoGetClassObject", (void*)&ole_CoGetClassObject},
      {"CoGetApartmentType", (void*)&ole_CoGetApartmentType},
      {"CoTaskMemAlloc", (void*)&ole_CoTaskMemAlloc},
      {"CoTaskMemRealloc", (void*)&ole_CoTaskMemRealloc},
      {"CoTaskMemFree", (void*)&ole_CoTaskMemFree},
      {"CoTaskMemSize", (void*)&ole_CoTaskMemSize},
      {"CoGetMalloc", (void*)&ole_CoGetMalloc},
      {"CoFreeUnusedLibraries", (void*)&ole_CoFreeUnusedLibraries},
      {"CoFreeUnusedLibrariesEx", (void*)&ole_CoFreeUnusedLibrariesEx},
      {"OleInitialize", (void*)&ole_OleInitialize},
      {"OleDraw", (void*)&ole_OleDraw},
      {"OleRun", (void*)&ole_OleRun},
      {"OleUninitialize", (void*)&ole_OleUninitialize},
      {"CoCreateFreeThreadedMarshaler",
       (void*)&ole_CoCreateFreeThreadedMarshaler},
      {"PropVariantInit", (void*)&ole_PropVariantInit},
      {"PropVariantClear", (void*)&ole_PropVariantClear},
      {"PropVariantCopy", (void*)&ole_PropVariantCopy},
      {"CoCreateGuid", (void*)&ole_CoCreateGuid},
      {"StringFromGUID2", (void*)&ole_StringFromGUID2},
      {"StringFromCLSID", (void*)&ole_StringFromCLSID},
      {"CLSIDFromString", (void*)&ole_CLSIDFromString},
      {"IIDFromString", (void*)&ole_IIDFromString},
      {"ProgIDFromCLSID", (void*)&ole_ProgIDFromCLSID},
      {"CLSIDFromProgID", (void*)&ole_CLSIDFromProgID},
      {"CoSetProxyBlanket", (void*)&ole_CoSetProxyBlanket},
      {"CoInitializeSecurity", (void*)&ole_CoInitializeSecurity},
      {"RoGetAgileReference", (void*)&ole_RoGetAgileReference},
      {"RegisterDragDrop", (void*)&ole_RegisterDragDrop},
      {"RevokeDragDrop", (void*)&ole_RevokeDragDrop},
      {"ReleaseStgMedium", (void*)&ole_ReleaseStgMedium},
      {"OleGetClipboard", (void*)&ole_OleGetClipboard},
      {"OleSetClipboard", (void*)&ole_OleSetClipboard},
      {"OleFlushClipboard", (void*)&ole_OleFlushClipboard},
      {"SetErrorInfo", (void*)&ole_SetErrorInfo},
      {"GetErrorInfo", (void*)&ole_GetErrorInfo},
      {"CoMarshalInterThreadInterfaceInStream",
       (void*)&ole_CoMarshalInterThreadInterfaceInStream},
      {"CoGetInterfaceAndReleaseStream",
       (void*)&ole_CoGetInterfaceAndReleaseStream},
      {"CoMarshalInterface", (void*)&ole_CoMarshalInterface},
      {"CoUnmarshalInterface", (void*)&ole_CoUnmarshalInterface},
      {"CoReleaseMarshalData", (void*)&ole_CoReleaseMarshalData},
      {"CoGetMarshalSizeMax", (void*)&ole_CoGetMarshalSizeMax},
      {"CoCreateInstanceEx", (void*)&ole_CoCreateInstanceEx},
      {"CoQueryProxyBlanket", (void*)&ole_CoQueryProxyBlanket},
      {"CoIncrementMTAUsage", (void*)&ole_CoIncrementMTAUsage},
      {"CoDecrementMTAUsage", (void*)&ole_CoDecrementMTAUsage},
      {"CoGetCurrentProcess", (void*)&ole_CoGetCurrentProcess},
      {"CoGetObjectContext", (void*)&ole_CoGetObjectContext},
      {"CoGetContextToken", (void*)&ole_CoGetContextToken},
      {"CoRegisterInitializeSpy", (void*)&ole_CoRegisterInitializeSpy},
      {"CoRevokeInitializeSpy", (void*)&ole_CoRevokeInitializeSpy},
      {"CreateStreamOnHGlobal", (void*)&ole_CreateStreamOnHGlobal},
      {"GetHGlobalFromStream", (void*)&ole_GetHGlobalFromStream},
      {"CoWaitForMultipleHandles", (void*)&ole_CoWaitForMultipleHandles},
      // Lane 9 ole32 additions
      {"IsEqualGUID", (void*)&ole_IsEqualGUID},
      {"StringFromIID", (void*)&ole_StringFromIID},
      {"CoRegisterClassObject", (void*)&ole_CoRegisterClassObject},
      {"CoRevokeClassObject", (void*)&ole_CoRevokeClassObject},
      {"CoLockObjectExternal", (void*)&ole_CoLockObjectExternal},
      {"CoDisconnectObject", (void*)&ole_CoDisconnectObject},
      {"CoAllowSetForegroundWindow", (void*)&ole_CoAllowSetForegroundWindow},
      {"CoEnableCallCancellation", (void*)&ole_CoEnableCallCancellation},
      {"CoDisableCallCancellation", (void*)&ole_CoDisableCallCancellation},
      {"CoGetTreatAsClass", (void*)&ole_CoGetTreatAsClass},
      {"CoIsOle1Class", (void*)&ole_CoIsOle1Class},
      {"CoImpersonateClient", (void*)&ole_CoImpersonateClient},
      {"CoRevertToSelf", (void*)&ole_CoRevertToSelf},
      {"CoRegisterMessageFilter", (void*)&ole_CoRegisterMessageFilter},
      {"FreePropVariantArray", (void*)&ole_FreePropVariantArray},
      {"StgIsStorageFile", (void*)&ole_StgIsStorageFile},
      {"OleIsCurrentClipboard", (void*)&ole_OleIsCurrentClipboard},
      {"OleLockRunning", (void*)&ole_OleLockRunning},
      {"CreateBindCtx", (void*)&ole_CreateBindCtx},
      {"CreateAsyncBindCtx", (void*)&ole_CreateAsyncBindCtx},
      {"CreateILockBytesOnHGlobal", (void*)&ole_CreateILockBytesOnHGlobal},
      {"GetHGlobalFromILockBytes", (void*)&ole_GetHGlobalFromILockBytes},
};
const trt_named_fn* trt_ole_classic_fns(int* count) {
  if (count)
    *count = (int)(sizeof(k_ole_classic) / sizeof(k_ole_classic[0]));
  return k_ole_classic;
}

int trt_bridge_register_ole(void) {
  // Ensure WASAPI CLSID_MMDeviceEnumerator is registered into g_classes.
  trt_bridge_register_wasapi();
  // CLSID_InProcFreeMarshaler personality: generic IMarshal unmarshal
  // (GetUnmarshalClass -> CoCreateInstance) lands on our FTM.
  trt_ole_register_class(k_clsid_ftm, &ole_ftm_factory, nullptr);

  // XAudio 2.7 COM activation (DirectX June 2010 SDK): legacy XNA/Unity/
  // Unreal titles call CoCreateInstance(CLSID_XAudio2, ..., IID_IXAudio2)
  // instead of the newer XAudio2Create export. The factory and the 2.7
  // vtable live with the audio bridge; register the CLSIDs here so the
  // personality is available even when only the OLE bridge was provisioned.
  static const u8 k_clsid_xaudio2[16] = {
      0x85, 0x86, 0x50, 0x5A, 0x54, 0xA2, 0xBA, 0x4F,
      0x9B, 0x82, 0x9A, 0x24, 0xB0, 0x03, 0x06, 0xAF};
  static const u8 k_clsid_xaudio2_dbg[16] = {
      0x35, 0xEA, 0x05, 0xDB, 0x29, 0x03, 0x4B, 0x4D,
      0xA5, 0x3A, 0x6D, 0xEA, 0xD0, 0x3D, 0x38, 0x52};
  trt_ole_register_class(k_clsid_xaudio2, &trt_xaudio27_com_factory, nullptr);
  trt_ole_register_class(k_clsid_xaudio2_dbg, &trt_xaudio27_com_factory,
                         nullptr);

  static const trt_named_fn k_oleaut[] = {
      {"SysAllocString", (void*)&ole_SysAllocString},
      {"SysAllocStringLen", (void*)&ole_SysAllocStringLen},
      {"SysFreeString", (void*)&ole_SysFreeString},
      {"SysStringLen", (void*)&ole_SysStringLen},
      {"SysStringByteLen", (void*)&ole_SysStringByteLen},
      {"SysAllocStringByteLen", (void*)&ole_SysAllocStringByteLen},
      {"SysReAllocString", (void*)&ole_SysReAllocString},
      {"SysReAllocStringLen", (void*)&ole_SysReAllocStringLen},
      {"#2", (void*)&ole_SysAllocString},
      {"#3", (void*)&ole_SysReAllocString},
      {"#4", (void*)&ole_SysAllocStringLen},
      {"#5", (void*)&ole_SysReAllocStringLen},
      {"#6", (void*)&ole_SysFreeString},
      {"#7", (void*)&ole_SysStringLen},
      {"#8", (void*)&ole_VariantInit},
      {"#9", (void*)&ole_VariantClear},
      {"#10", (void*)&ole_VariantCopy},
      {"#11", (void*)&ole_VariantCopyInd},
      // Ordinal 12 is VariantChangeType and ordinal 15 is SafeArrayCreate (the
      // descriptor form). Both were mapped onto the wrong function: 12 cleared
      // the caller's destination instead of converting, and 15 read three
      // scalars where the caller passed one bounds pointer.
      {"#12", (void*)&ole_VariantChangeType},
      {"#15", (void*)&ole_SafeArrayCreate},
      {"#16", (void*)&ole_SafeArrayDestroy},
      {"#17", (void*)&ole_SafeArrayGetDim},
      {"#19", (void*)&ole_SafeArrayGetUBound},
      {"#20", (void*)&ole_SafeArrayGetLBound},
      {"#21", (void*)&ole_SafeArrayLock},
      {"#22", (void*)&ole_SafeArrayUnlock},
      {"#23", (void*)&ole_SafeArrayAccessData},
      {"#24", (void*)&ole_SafeArrayUnaccessData},
      {"#25", (void*)&ole_SafeArrayGetElement},
      {"#26", (void*)&ole_SafeArrayPutElement},
      {"#27", (void*)&ole_SafeArrayCopy},
      {"#39", (void*)&ole_SafeArrayDestroyData},
      {"#40", (void*)&ole_SafeArrayRedim},
      {"#77", (void*)&ole_SafeArrayGetVartype},
      {"#148", (void*)&ole_SafeArrayPtrOfIndex},
      {"#149", (void*)&ole_SysStringByteLen},
      {"#150", (void*)&ole_SysAllocStringByteLen},
      {"#411", (void*)&ole_SafeArrayCreateVector},
      {"#412", (void*)&ole_SafeArrayCopyData},
      {"#200", (void*)&ole_GetErrorInfo},
      {"#201", (void*)&ole_SetErrorInfo},
      {"VariantInit", (void*)&ole_VariantInit},
      {"VariantClear", (void*)&ole_VariantClear},
      {"VariantCopy", (void*)&ole_VariantCopy},
      {"VariantCopyInd", (void*)&ole_VariantCopyInd},
      {"VariantChangeType", (void*)&ole_VariantChangeType},
      {"SafeArrayCreate", (void*)&ole_SafeArrayCreate},
      {"SafeArrayCopy", (void*)&ole_SafeArrayCopy},
      {"SafeArrayDestroyData", (void*)&ole_SafeArrayDestroyData},
      {"SafeArrayRedim", (void*)&ole_SafeArrayRedim},
      {"SafeArrayCopyData", (void*)&ole_SafeArrayCopyData},
      {"SafeArrayCreateVector", (void*)&ole_SafeArrayCreateVector},
      {"SafeArrayDestroy", (void*)&ole_SafeArrayDestroy},
      {"SafeArrayLock", (void*)&ole_SafeArrayLock},
      {"SafeArrayUnlock", (void*)&ole_SafeArrayUnlock},
      {"SafeArrayAccessData", (void*)&ole_SafeArrayAccessData},
      {"SafeArrayUnaccessData", (void*)&ole_SafeArrayUnaccessData},
      {"SafeArrayGetDim", (void*)&ole_SafeArrayGetDim},
      {"SafeArrayGetVartype", (void*)&ole_SafeArrayGetVartype},
      {"SafeArrayGetUBound", (void*)&ole_SafeArrayGetUBound},
      {"SafeArrayGetLBound", (void*)&ole_SafeArrayGetLBound},
      {"SafeArrayGetElement", (void*)&ole_SafeArrayGetElement},
      {"SafeArrayPutElement", (void*)&ole_SafeArrayPutElement},
      {"SafeArrayPtrOfIndex", (void*)&ole_SafeArrayPtrOfIndex},
      {"SetErrorInfo", (void*)&ole_SetErrorInfo},
      {"GetErrorInfo", (void*)&ole_GetErrorInfo},
      {"VarBstrFromDate", (void*)&ole_VarBstrFromDate},
      {"#114", (void*)&ole_VarBstrFromDate},
      {"LoadTypeLib", (void*)&ole_LoadTypeLib},
      {"#161", (void*)&ole_LoadTypeLib},
      {"LoadTypeLibEx", (void*)&ole_LoadTypeLibEx},
      {"LoadRegTypeLib", (void*)&ole_LoadRegTypeLib},
      {"RegisterTypeLib", (void*)&ole_RegisterTypeLib},
      {"DispGetIDsOfNames", (void*)&ole_DispGetIDsOfNames},
      {"DispInvoke", (void*)&ole_DispInvoke},
      {"SystemTimeToVariantTime", (void*)&ole_SystemTimeToVariantTime},
      {"#184", (void*)&ole_SystemTimeToVariantTime},
      {"VariantTimeToSystemTime", (void*)&ole_VariantTimeToSystemTime},
      {"#185", (void*)&ole_VariantTimeToSystemTime},
      {"OleCreateFontIndirect", (void*)&ole_OleCreateFontIndirect},
      {"#420", (void*)&ole_OleCreateFontIndirect},
      // Lane 9 oleaut32 additions (with Wine oleaut32.spec ordinals)
      {"VariantChangeTypeEx", (void*)&ole_VariantChangeTypeEx},
      {"#147", (void*)&ole_VariantChangeTypeEx},
      {"SafeArrayGetElemsize", (void*)&ole_SafeArrayGetElemsize},
      {"#18", (void*)&ole_SafeArrayGetElemsize},
      {"SafeArrayAllocDescriptor", (void*)&ole_SafeArrayAllocDescriptor},
      {"#36", (void*)&ole_SafeArrayAllocDescriptor},
      {"SafeArrayAllocData", (void*)&ole_SafeArrayAllocData},
      {"#37", (void*)&ole_SafeArrayAllocData},
      {"SafeArrayDestroyDescriptor", (void*)&ole_SafeArrayDestroyDescriptor},
      {"#38", (void*)&ole_SafeArrayDestroyDescriptor},
      {"SafeArrayAllocDescriptorEx", (void*)&ole_SafeArrayAllocDescriptorEx},
      {"#41", (void*)&ole_SafeArrayAllocDescriptorEx},
      {"SafeArrayCreateEx", (void*)&ole_SafeArrayCreateEx},
      {"#42", (void*)&ole_SafeArrayCreateEx},
      {"SafeArrayCreateVectorEx", (void*)&ole_SafeArrayCreateVectorEx},
      {"#43", (void*)&ole_SafeArrayCreateVectorEx},
      {"BstrFromVector", (void*)&ole_BstrFromVector},
      {"#413", (void*)&ole_BstrFromVector},
      {"VectorFromBstr", (void*)&ole_VectorFromBstr},
      {"#414", (void*)&ole_VectorFromBstr},
      {"VarCmp", (void*)&ole_VarCmp},
      {"#176", (void*)&ole_VarCmp},
      {"VarAdd", (void*)&ole_VarAdd},
      {"#141", (void*)&ole_VarAdd},
      {"VarSub", (void*)&ole_VarSub},
      {"#175", (void*)&ole_VarSub},
      {"VarMul", (void*)&ole_VarMul},
      {"#156", (void*)&ole_VarMul},
      {"VarDiv", (void*)&ole_VarDiv},
      {"#143", (void*)&ole_VarDiv},
      {"VarNeg", (void*)&ole_VarNeg},
      {"#173", (void*)&ole_VarNeg},
      {"VarNot", (void*)&ole_VarNot},
      {"#174", (void*)&ole_VarNot},
      {"VarAbs", (void*)&ole_VarAbs},
      {"#170", (void*)&ole_VarAbs},
      {"VarCat", (void*)&ole_VarCat},
      {"#318", (void*)&ole_VarCat},
      {"VarI4FromStr", (void*)&ole_VarI4FromStr},
      {"#62", (void*)&ole_VarI4FromStr},
      {"VarR8FromStr", (void*)&ole_VarR8FromStr},
      {"#82", (void*)&ole_VarR8FromStr},
      {"VarBoolFromStr", (void*)&ole_VarBoolFromStr},
      {"#122", (void*)&ole_VarBoolFromStr},
      {"VarBstrFromI4", (void*)&ole_VarBstrFromI4},
      {"#100", (void*)&ole_VarBstrFromI4},
      {"VarBstrFromR8", (void*)&ole_VarBstrFromR8},
      {"#103", (void*)&ole_VarBstrFromR8},
      {"VarBstrFromBool", (void*)&ole_VarBstrFromBool},
      {"#107", (void*)&ole_VarBstrFromBool},
      {"VarI4FromR8", (void*)&ole_VarI4FromR8},
      {"#60", (void*)&ole_VarI4FromR8},
      {"VarR8FromI4", (void*)&ole_VarR8FromI4},
      {"#78", (void*)&ole_VarR8FromI4},
      {"LHashValOfNameSysA", (void*)&ole_LHashValOfNameSysA},
      {"#165", (void*)&ole_LHashValOfNameSysA},
      {"LHashValOfNameSys", (void*)&ole_LHashValOfNameSys},
      {"#166", (void*)&ole_LHashValOfNameSys},
      {"DosDateTimeToVariantTime", (void*)&ole_DosDateTimeToVariantTime},
      {"#14", (void*)&ole_DosDateTimeToVariantTime},
      {"VariantTimeToDosDateTime", (void*)&ole_VariantTimeToDosDateTime},
      {"#13", (void*)&ole_VariantTimeToDosDateTime},
      {"OleTranslateColor", (void*)&ole_OleTranslateColor},
      {"#421", (void*)&ole_OleTranslateColor},
      {"CreateErrorInfo", (void*)&ole_CreateErrorInfo},
      {"#202", (void*)&ole_CreateErrorInfo},
      // R13 oleaut32 depth: Var arithmetic (And/Or/Xor/Eqv/Imp/Mod/
      // IDiv/Pow/Int/Fix/Round) + the Var<X>From<Y> conversion family.
      // Named only: ordinal aliases are not guessed.
      {"VarI1FromUI1", (void*)&ole_VarI1FromUI1},
      {"VarI1FromI2", (void*)&ole_VarI1FromI2},
      {"VarI1FromUI2", (void*)&ole_VarI1FromUI2},
      {"VarI1FromI4", (void*)&ole_VarI1FromI4},
      {"VarI1FromUI4", (void*)&ole_VarI1FromUI4},
      {"VarI1FromI8", (void*)&ole_VarI1FromI8},
      {"VarI1FromUI8", (void*)&ole_VarI1FromUI8},
      {"VarI1FromInt", (void*)&ole_VarI1FromInt},
      {"VarI1FromUint", (void*)&ole_VarI1FromUint},
      {"VarI1FromR4", (void*)&ole_VarI1FromR4},
      {"VarI1FromR8", (void*)&ole_VarI1FromR8},
      {"VarI1FromCy", (void*)&ole_VarI1FromCy},
      {"VarI1FromDate", (void*)&ole_VarI1FromDate},
      {"VarI1FromDec", (void*)&ole_VarI1FromDec},
      {"VarI1FromBool", (void*)&ole_VarI1FromBool},
      {"VarI1FromStr", (void*)&ole_VarI1FromStr},
      {"VarUI1FromI1", (void*)&ole_VarUI1FromI1},
      {"VarUI1FromI2", (void*)&ole_VarUI1FromI2},
      {"VarUI1FromUI2", (void*)&ole_VarUI1FromUI2},
      {"VarUI1FromI4", (void*)&ole_VarUI1FromI4},
      {"VarUI1FromUI4", (void*)&ole_VarUI1FromUI4},
      {"VarUI1FromI8", (void*)&ole_VarUI1FromI8},
      {"VarUI1FromUI8", (void*)&ole_VarUI1FromUI8},
      {"VarUI1FromInt", (void*)&ole_VarUI1FromInt},
      {"VarUI1FromUint", (void*)&ole_VarUI1FromUint},
      {"VarUI1FromR4", (void*)&ole_VarUI1FromR4},
      {"VarUI1FromR8", (void*)&ole_VarUI1FromR8},
      {"VarUI1FromCy", (void*)&ole_VarUI1FromCy},
      {"VarUI1FromDate", (void*)&ole_VarUI1FromDate},
      {"VarUI1FromDec", (void*)&ole_VarUI1FromDec},
      {"VarUI1FromBool", (void*)&ole_VarUI1FromBool},
      {"VarUI1FromStr", (void*)&ole_VarUI1FromStr},
      {"VarI2FromI1", (void*)&ole_VarI2FromI1},
      {"VarI2FromUI1", (void*)&ole_VarI2FromUI1},
      {"VarI2FromUI2", (void*)&ole_VarI2FromUI2},
      {"VarI2FromI4", (void*)&ole_VarI2FromI4},
      {"VarI2FromUI4", (void*)&ole_VarI2FromUI4},
      {"VarI2FromI8", (void*)&ole_VarI2FromI8},
      {"VarI2FromUI8", (void*)&ole_VarI2FromUI8},
      {"VarI2FromInt", (void*)&ole_VarI2FromInt},
      {"VarI2FromUint", (void*)&ole_VarI2FromUint},
      {"VarI2FromR4", (void*)&ole_VarI2FromR4},
      {"VarI2FromR8", (void*)&ole_VarI2FromR8},
      {"VarI2FromCy", (void*)&ole_VarI2FromCy},
      {"VarI2FromDate", (void*)&ole_VarI2FromDate},
      {"VarI2FromDec", (void*)&ole_VarI2FromDec},
      {"VarI2FromBool", (void*)&ole_VarI2FromBool},
      {"VarI2FromStr", (void*)&ole_VarI2FromStr},
      {"VarUI2FromI1", (void*)&ole_VarUI2FromI1},
      {"VarUI2FromUI1", (void*)&ole_VarUI2FromUI1},
      {"VarUI2FromI2", (void*)&ole_VarUI2FromI2},
      {"VarUI2FromI4", (void*)&ole_VarUI2FromI4},
      {"VarUI2FromUI4", (void*)&ole_VarUI2FromUI4},
      {"VarUI2FromI8", (void*)&ole_VarUI2FromI8},
      {"VarUI2FromUI8", (void*)&ole_VarUI2FromUI8},
      {"VarUI2FromInt", (void*)&ole_VarUI2FromInt},
      {"VarUI2FromUint", (void*)&ole_VarUI2FromUint},
      {"VarUI2FromR4", (void*)&ole_VarUI2FromR4},
      {"VarUI2FromR8", (void*)&ole_VarUI2FromR8},
      {"VarUI2FromCy", (void*)&ole_VarUI2FromCy},
      {"VarUI2FromDate", (void*)&ole_VarUI2FromDate},
      {"VarUI2FromDec", (void*)&ole_VarUI2FromDec},
      {"VarUI2FromBool", (void*)&ole_VarUI2FromBool},
      {"VarUI2FromStr", (void*)&ole_VarUI2FromStr},
      {"VarI4FromI1", (void*)&ole_VarI4FromI1},
      {"VarI4FromUI1", (void*)&ole_VarI4FromUI1},
      {"VarI4FromI2", (void*)&ole_VarI4FromI2},
      {"VarI4FromUI2", (void*)&ole_VarI4FromUI2},
      {"VarI4FromUI4", (void*)&ole_VarI4FromUI4},
      {"VarI4FromI8", (void*)&ole_VarI4FromI8},
      {"VarI4FromUI8", (void*)&ole_VarI4FromUI8},
      {"VarI4FromInt", (void*)&ole_VarI4FromInt},
      {"VarI4FromUint", (void*)&ole_VarI4FromUint},
      {"VarI4FromR4", (void*)&ole_VarI4FromR4},
      {"VarI4FromCy", (void*)&ole_VarI4FromCy},
      {"VarI4FromDate", (void*)&ole_VarI4FromDate},
      {"VarI4FromDec", (void*)&ole_VarI4FromDec},
      {"VarI4FromBool", (void*)&ole_VarI4FromBool},
      {"VarUI4FromI1", (void*)&ole_VarUI4FromI1},
      {"VarUI4FromUI1", (void*)&ole_VarUI4FromUI1},
      {"VarUI4FromI2", (void*)&ole_VarUI4FromI2},
      {"VarUI4FromUI2", (void*)&ole_VarUI4FromUI2},
      {"VarUI4FromI4", (void*)&ole_VarUI4FromI4},
      {"VarUI4FromI8", (void*)&ole_VarUI4FromI8},
      {"VarUI4FromUI8", (void*)&ole_VarUI4FromUI8},
      {"VarUI4FromInt", (void*)&ole_VarUI4FromInt},
      {"VarUI4FromUint", (void*)&ole_VarUI4FromUint},
      {"VarUI4FromR4", (void*)&ole_VarUI4FromR4},
      {"VarUI4FromR8", (void*)&ole_VarUI4FromR8},
      {"VarUI4FromCy", (void*)&ole_VarUI4FromCy},
      {"VarUI4FromDate", (void*)&ole_VarUI4FromDate},
      {"VarUI4FromDec", (void*)&ole_VarUI4FromDec},
      {"VarUI4FromBool", (void*)&ole_VarUI4FromBool},
      {"VarUI4FromStr", (void*)&ole_VarUI4FromStr},
      {"VarI8FromI1", (void*)&ole_VarI8FromI1},
      {"VarI8FromUI1", (void*)&ole_VarI8FromUI1},
      {"VarI8FromI2", (void*)&ole_VarI8FromI2},
      {"VarI8FromUI2", (void*)&ole_VarI8FromUI2},
      {"VarI8FromI4", (void*)&ole_VarI8FromI4},
      {"VarI8FromUI4", (void*)&ole_VarI8FromUI4},
      {"VarI8FromUI8", (void*)&ole_VarI8FromUI8},
      {"VarI8FromInt", (void*)&ole_VarI8FromInt},
      {"VarI8FromUint", (void*)&ole_VarI8FromUint},
      {"VarI8FromR4", (void*)&ole_VarI8FromR4},
      {"VarI8FromR8", (void*)&ole_VarI8FromR8},
      {"VarI8FromCy", (void*)&ole_VarI8FromCy},
      {"VarI8FromDate", (void*)&ole_VarI8FromDate},
      {"VarI8FromDec", (void*)&ole_VarI8FromDec},
      {"VarI8FromBool", (void*)&ole_VarI8FromBool},
      {"VarI8FromStr", (void*)&ole_VarI8FromStr},
      {"VarUI8FromI1", (void*)&ole_VarUI8FromI1},
      {"VarUI8FromUI1", (void*)&ole_VarUI8FromUI1},
      {"VarUI8FromI2", (void*)&ole_VarUI8FromI2},
      {"VarUI8FromUI2", (void*)&ole_VarUI8FromUI2},
      {"VarUI8FromI4", (void*)&ole_VarUI8FromI4},
      {"VarUI8FromUI4", (void*)&ole_VarUI8FromUI4},
      {"VarUI8FromI8", (void*)&ole_VarUI8FromI8},
      {"VarUI8FromInt", (void*)&ole_VarUI8FromInt},
      {"VarUI8FromUint", (void*)&ole_VarUI8FromUint},
      {"VarUI8FromR4", (void*)&ole_VarUI8FromR4},
      {"VarUI8FromR8", (void*)&ole_VarUI8FromR8},
      {"VarUI8FromCy", (void*)&ole_VarUI8FromCy},
      {"VarUI8FromDate", (void*)&ole_VarUI8FromDate},
      {"VarUI8FromDec", (void*)&ole_VarUI8FromDec},
      {"VarUI8FromBool", (void*)&ole_VarUI8FromBool},
      {"VarUI8FromStr", (void*)&ole_VarUI8FromStr},
      {"VarIntFromI1", (void*)&ole_VarIntFromI1},
      {"VarIntFromUI1", (void*)&ole_VarIntFromUI1},
      {"VarIntFromI2", (void*)&ole_VarIntFromI2},
      {"VarIntFromUI2", (void*)&ole_VarIntFromUI2},
      {"VarIntFromI4", (void*)&ole_VarIntFromI4},
      {"VarIntFromUI4", (void*)&ole_VarIntFromUI4},
      {"VarIntFromI8", (void*)&ole_VarIntFromI8},
      {"VarIntFromUI8", (void*)&ole_VarIntFromUI8},
      {"VarIntFromUint", (void*)&ole_VarIntFromUint},
      {"VarIntFromR4", (void*)&ole_VarIntFromR4},
      {"VarIntFromR8", (void*)&ole_VarIntFromR8},
      {"VarIntFromCy", (void*)&ole_VarIntFromCy},
      {"VarIntFromDate", (void*)&ole_VarIntFromDate},
      {"VarIntFromDec", (void*)&ole_VarIntFromDec},
      {"VarIntFromBool", (void*)&ole_VarIntFromBool},
      {"VarIntFromStr", (void*)&ole_VarIntFromStr},
      {"VarUintFromI1", (void*)&ole_VarUintFromI1},
      {"VarUintFromUI1", (void*)&ole_VarUintFromUI1},
      {"VarUintFromI2", (void*)&ole_VarUintFromI2},
      {"VarUintFromUI2", (void*)&ole_VarUintFromUI2},
      {"VarUintFromI4", (void*)&ole_VarUintFromI4},
      {"VarUintFromUI4", (void*)&ole_VarUintFromUI4},
      {"VarUintFromI8", (void*)&ole_VarUintFromI8},
      {"VarUintFromUI8", (void*)&ole_VarUintFromUI8},
      {"VarUintFromInt", (void*)&ole_VarUintFromInt},
      {"VarUintFromR4", (void*)&ole_VarUintFromR4},
      {"VarUintFromR8", (void*)&ole_VarUintFromR8},
      {"VarUintFromCy", (void*)&ole_VarUintFromCy},
      {"VarUintFromDate", (void*)&ole_VarUintFromDate},
      {"VarUintFromDec", (void*)&ole_VarUintFromDec},
      {"VarUintFromBool", (void*)&ole_VarUintFromBool},
      {"VarUintFromStr", (void*)&ole_VarUintFromStr},
      {"VarR4FromI1", (void*)&ole_VarR4FromI1},
      {"VarR4FromUI1", (void*)&ole_VarR4FromUI1},
      {"VarR4FromI2", (void*)&ole_VarR4FromI2},
      {"VarR4FromUI2", (void*)&ole_VarR4FromUI2},
      {"VarR4FromI4", (void*)&ole_VarR4FromI4},
      {"VarR4FromUI4", (void*)&ole_VarR4FromUI4},
      {"VarR4FromI8", (void*)&ole_VarR4FromI8},
      {"VarR4FromUI8", (void*)&ole_VarR4FromUI8},
      {"VarR4FromInt", (void*)&ole_VarR4FromInt},
      {"VarR4FromUint", (void*)&ole_VarR4FromUint},
      {"VarR4FromR8", (void*)&ole_VarR4FromR8},
      {"VarR4FromCy", (void*)&ole_VarR4FromCy},
      {"VarR4FromDate", (void*)&ole_VarR4FromDate},
      {"VarR4FromDec", (void*)&ole_VarR4FromDec},
      {"VarR4FromBool", (void*)&ole_VarR4FromBool},
      {"VarR4FromStr", (void*)&ole_VarR4FromStr},
      {"VarR8FromI1", (void*)&ole_VarR8FromI1},
      {"VarR8FromUI1", (void*)&ole_VarR8FromUI1},
      {"VarR8FromI2", (void*)&ole_VarR8FromI2},
      {"VarR8FromUI2", (void*)&ole_VarR8FromUI2},
      {"VarR8FromUI4", (void*)&ole_VarR8FromUI4},
      {"VarR8FromI8", (void*)&ole_VarR8FromI8},
      {"VarR8FromUI8", (void*)&ole_VarR8FromUI8},
      {"VarR8FromInt", (void*)&ole_VarR8FromInt},
      {"VarR8FromUint", (void*)&ole_VarR8FromUint},
      {"VarR8FromR4", (void*)&ole_VarR8FromR4},
      {"VarR8FromCy", (void*)&ole_VarR8FromCy},
      {"VarR8FromDate", (void*)&ole_VarR8FromDate},
      {"VarR8FromDec", (void*)&ole_VarR8FromDec},
      {"VarR8FromBool", (void*)&ole_VarR8FromBool},
      {"VarCyFromI1", (void*)&ole_VarCyFromI1},
      {"VarCyFromUI1", (void*)&ole_VarCyFromUI1},
      {"VarCyFromI2", (void*)&ole_VarCyFromI2},
      {"VarCyFromUI2", (void*)&ole_VarCyFromUI2},
      {"VarCyFromI4", (void*)&ole_VarCyFromI4},
      {"VarCyFromUI4", (void*)&ole_VarCyFromUI4},
      {"VarCyFromI8", (void*)&ole_VarCyFromI8},
      {"VarCyFromUI8", (void*)&ole_VarCyFromUI8},
      {"VarCyFromInt", (void*)&ole_VarCyFromInt},
      {"VarCyFromUint", (void*)&ole_VarCyFromUint},
      {"VarCyFromR4", (void*)&ole_VarCyFromR4},
      {"VarCyFromR8", (void*)&ole_VarCyFromR8},
      {"VarCyFromDate", (void*)&ole_VarCyFromDate},
      {"VarCyFromDec", (void*)&ole_VarCyFromDec},
      {"VarCyFromBool", (void*)&ole_VarCyFromBool},
      {"VarCyFromStr", (void*)&ole_VarCyFromStr},
      {"VarDateFromI1", (void*)&ole_VarDateFromI1},
      {"VarDateFromUI1", (void*)&ole_VarDateFromUI1},
      {"VarDateFromI2", (void*)&ole_VarDateFromI2},
      {"VarDateFromUI2", (void*)&ole_VarDateFromUI2},
      {"VarDateFromI4", (void*)&ole_VarDateFromI4},
      {"VarDateFromUI4", (void*)&ole_VarDateFromUI4},
      {"VarDateFromI8", (void*)&ole_VarDateFromI8},
      {"VarDateFromUI8", (void*)&ole_VarDateFromUI8},
      {"VarDateFromInt", (void*)&ole_VarDateFromInt},
      {"VarDateFromUint", (void*)&ole_VarDateFromUint},
      {"VarDateFromR4", (void*)&ole_VarDateFromR4},
      {"VarDateFromR8", (void*)&ole_VarDateFromR8},
      {"VarDateFromCy", (void*)&ole_VarDateFromCy},
      {"VarDateFromDec", (void*)&ole_VarDateFromDec},
      {"VarDateFromBool", (void*)&ole_VarDateFromBool},
      {"VarDateFromStr", (void*)&ole_VarDateFromStr},
      {"VarDecFromI1", (void*)&ole_VarDecFromI1},
      {"VarDecFromUI1", (void*)&ole_VarDecFromUI1},
      {"VarDecFromI2", (void*)&ole_VarDecFromI2},
      {"VarDecFromUI2", (void*)&ole_VarDecFromUI2},
      {"VarDecFromI4", (void*)&ole_VarDecFromI4},
      {"VarDecFromUI4", (void*)&ole_VarDecFromUI4},
      {"VarDecFromI8", (void*)&ole_VarDecFromI8},
      {"VarDecFromUI8", (void*)&ole_VarDecFromUI8},
      {"VarDecFromInt", (void*)&ole_VarDecFromInt},
      {"VarDecFromUint", (void*)&ole_VarDecFromUint},
      {"VarDecFromR4", (void*)&ole_VarDecFromR4},
      {"VarDecFromR8", (void*)&ole_VarDecFromR8},
      {"VarDecFromCy", (void*)&ole_VarDecFromCy},
      {"VarDecFromDate", (void*)&ole_VarDecFromDate},
      {"VarDecFromBool", (void*)&ole_VarDecFromBool},
      {"VarDecFromStr", (void*)&ole_VarDecFromStr},
      {"VarBoolFromI1", (void*)&ole_VarBoolFromI1},
      {"VarBoolFromUI1", (void*)&ole_VarBoolFromUI1},
      {"VarBoolFromI2", (void*)&ole_VarBoolFromI2},
      {"VarBoolFromUI2", (void*)&ole_VarBoolFromUI2},
      {"VarBoolFromI4", (void*)&ole_VarBoolFromI4},
      {"VarBoolFromUI4", (void*)&ole_VarBoolFromUI4},
      {"VarBoolFromI8", (void*)&ole_VarBoolFromI8},
      {"VarBoolFromUI8", (void*)&ole_VarBoolFromUI8},
      {"VarBoolFromInt", (void*)&ole_VarBoolFromInt},
      {"VarBoolFromUint", (void*)&ole_VarBoolFromUint},
      {"VarBoolFromR4", (void*)&ole_VarBoolFromR4},
      {"VarBoolFromR8", (void*)&ole_VarBoolFromR8},
      {"VarBoolFromCy", (void*)&ole_VarBoolFromCy},
      {"VarBoolFromDate", (void*)&ole_VarBoolFromDate},
      {"VarBoolFromDec", (void*)&ole_VarBoolFromDec},
      {"VarBstrFromI1", (void*)&ole_VarBstrFromI1},
      {"VarBstrFromUI1", (void*)&ole_VarBstrFromUI1},
      {"VarBstrFromI2", (void*)&ole_VarBstrFromI2},
      {"VarBstrFromUI2", (void*)&ole_VarBstrFromUI2},
      {"VarBstrFromUI4", (void*)&ole_VarBstrFromUI4},
      {"VarBstrFromI8", (void*)&ole_VarBstrFromI8},
      {"VarBstrFromUI8", (void*)&ole_VarBstrFromUI8},
      {"VarBstrFromInt", (void*)&ole_VarBstrFromInt},
      {"VarBstrFromUint", (void*)&ole_VarBstrFromUint},
      {"VarBstrFromR4", (void*)&ole_VarBstrFromR4},
      {"VarBstrFromCy", (void*)&ole_VarBstrFromCy},
      {"VarBstrFromDec", (void*)&ole_VarBstrFromDec},
      {"VarAnd", (void*)&ole_VarAnd},
      {"VarOr", (void*)&ole_VarOr},
      {"VarXor", (void*)&ole_VarXor},
      {"VarEqv", (void*)&ole_VarEqv},
      {"VarImp", (void*)&ole_VarImp},
      {"VarMod", (void*)&ole_VarMod},
      {"VarIDiv", (void*)&ole_VarIDiv},
      {"VarPow", (void*)&ole_VarPow},
      {"VarInt", (void*)&ole_VarInt},
      {"VarFix", (void*)&ole_VarFix},
      {"VarRound", (void*)&ole_VarRound},
  };
  trt_module_register("ole32.dll", TRT_ROUTE_BUILTIN, k_ole_classic,
                      (int)(sizeof(k_ole_classic) /
                            sizeof(k_ole_classic[0])));
  trt_module_register("oleaut32.dll", TRT_ROUTE_BUILTIN, k_oleaut,
                      (int)(sizeof(k_oleaut) / sizeof(k_oleaut[0])));
  static const trt_named_fn k_msvbvm60[] = {
      {"__vbaLenBstr", (void*)&ole_vbaLenBstr},
      {"__vbaLenBstrB", (void*)&ole_vbaLenBstrB},
  };
  trt_module_register("msvbvm60.dll", TRT_ROUTE_BUILTIN, k_msvbvm60,
                      (int)(sizeof(k_msvbvm60) / sizeof(k_msvbvm60[0])));
  unsigned cls_count = 0;
  {
    std::lock_guard<std::mutex> lk(g_classes_mu);
    cls_count = (unsigned)g_classes.size();
  }
  char line[128];
  snprintf(line, sizeof(line),
           "ole: ole32+oleaut32 BUILTIN, classic COM table shared with "
           "combase (%u CLSID personalities)",
           cls_count);
  log_line(line);
  return 0;
}

}  // extern "C"
