// tiramisu/tests/test_com.cpp
// Offline checks for the Wine COM/OLE port (bridge_ole.cpp,
// bridge_sys_extras.cpp rpcrt4/propsys, bridge_winrt.cpp combase):
// VARIANT deep copy/clear (D-11/M-54), SafeArray element sizes + deep
// copy/destroy/redim, PropVariant deep copy + PropVariantTo* converters,
// CoInitializeEx apartment rules (M-53), CoTaskMemSize (M-51),
// CoGetClassObject returning a real IClassFactory (M-52), real v4 GUIDs,
// the rpcrt4 UUID family, and msvbvm60 BSTR length helpers.
// Functions are resolved through the module tables (trt_resolve_export),
// which also proves registration. Fake IUnknown/IRecordInfo vtables are
// declared ms_abi so trt_call_guest delivers args correctly on Linux.
#include "../src/trt/bridge_ole.h"
#include "../src/trt/bridge_sys_extras.h"
#include "../src/trt/bridge_winrt.h"
#include "../src/trt/trt.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int failures = 0;
static int checks = 0;

#define CHECK(cond, what)                                             \
  do {                                                                \
    ++checks;                                                         \
    if (cond) {                                                       \
      printf("PASS %s\n", what);                                      \
    } else {                                                          \
      printf("FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);          \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

constexpr i32 kS_OK = 0;
constexpr i32 kS_FALSE = 1;
constexpr i32 kEInvalidArg = (i32)0x80070057u;
constexpr i32 kENoInterface = (i32)0x80004002u;
constexpr i32 kRegdbEClassNotReg = (i32)0x80040154u;
constexpr i32 kDispEBadVartype = (i32)0x80020008u;
constexpr i32 kDispETypeMismatch = (i32)0x80020005u;
constexpr i32 kRpcEChangedMode = (i32)0x80010106u;
constexpr u16 kVtI4 = 3;
constexpr u16 kVtBstr = 8;
constexpr u16 kVtBool = 11;
constexpr u16 kVtVariant = 12;
constexpr u16 kVtRecord = 36;
constexpr u16 kVtVector = 0x1000;
constexpr u16 kVtArray = 0x2000;
constexpr u16 kVtByref = 0x4000;

// --- resolve helpers -------------------------------------------------------
template <typename Fn>
static Fn resolve(const char* module, const char* symbol) {
  return (Fn)trt_resolve_export(module, symbol, 0);
}

// --- fake IUnknown (counts AddRef/Release, answers QI for IUnknown) --------
static const u8 kIidIUnknown[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                    0xC0, 0, 0, 0, 0, 0, 0, 0x46};
static const u8 kIidIClassFactory[16] = {1, 0, 0, 0, 0, 0, 0, 0,
                                         0xC0, 0, 0, 0, 0, 0, 0, 0x46};
static int g_addref_calls = 0;
static int g_release_calls = 0;
static i32 TRT_GUEST_ABI fake_qi(void* self, const void* iid, void** out) {
  if (!self || !iid || !out) return kEInvalidArg;
  *out = nullptr;
  if (memcmp(iid, kIidIUnknown, 16) == 0) {
    *out = self;
    return kS_OK;
  }
  return kENoInterface;
}
static u32 TRT_GUEST_ABI fake_addref(void* self) {
  (void)self;
  return (u32)++g_addref_calls;
}
static u32 TRT_GUEST_ABI fake_release(void* self) {
  (void)self;
  return (u32)++g_release_calls;
}
static void* g_fake_vtbl[3] = {(void*)&fake_qi, (void*)&fake_addref,
                               (void*)&fake_release};
struct fake_unk {
  void** vtbl;
  u32 ref;
};

// --- fake IRecordInfo (Wine recinfo.c vtable order) ------------------------
static u32 g_rec_size = 8;
static int g_rec_clear_calls = 0;
static int g_rec_copy_calls = 0;
static int g_rec_addref_calls = 0;
static int g_rec_release_calls = 0;
static i32 TRT_GUEST_ABI rec_qi(void* self, const void* iid, void** out) {
  return fake_qi(self, iid, out);
}
static u32 TRT_GUEST_ABI rec_addref(void* self) {
  (void)self;
  return (u32)++g_rec_addref_calls;
}
static u32 TRT_GUEST_ABI rec_release(void* self) {
  (void)self;
  return (u32)++g_rec_release_calls;
}
static i32 TRT_GUEST_ABI rec_init(void* self, void* rec) {
  (void)self;
  if (rec) memset(rec, 0, g_rec_size);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_clear(void* self, void* rec) {
  (void)self;
  ++g_rec_clear_calls;
  if (rec) memset(rec, 0, g_rec_size);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_copy(void* self, const void* src, void* dst) {
  (void)self;
  ++g_rec_copy_calls;
  if (src && dst) memcpy(dst, src, g_rec_size);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_getguid(void* self, void* guid) {
  (void)self;
  if (guid) memset(guid, 0, 16);
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_getname(void* self, u16** name) {
  (void)self;
  if (name) *name = nullptr;
  return kS_OK;
}
static i32 TRT_GUEST_ABI rec_getsize(void* self, u32* size) {
  (void)self;
  if (size) *size = g_rec_size;
  return kS_OK;
}
static void* g_rec_vtbl[9] = {(void*)&rec_qi,     (void*)&rec_addref,
                              (void*)&rec_release, (void*)&rec_init,
                              (void*)&rec_clear,  (void*)&rec_copy,
                              (void*)&rec_getguid, (void*)&rec_getname,
                              (void*)&rec_getsize};
struct fake_recinfo {
  void** vtbl;
  u32 ref;
};

// --- CLSID personality factory for the CoGetClassObject test ---------------
static fake_unk g_test_obj = {g_fake_vtbl, 1};
static int test_factory(const void* iid, void** out, void* user) {
  (void)user;
  if (!iid || !out) return kEInvalidArg;
  *out = nullptr;
  if (memcmp(iid, kIidIUnknown, 16) == 0) {
    fake_addref(&g_test_obj);
    *out = &g_test_obj;
    return kS_OK;
  }
  return kENoInterface;
}
static const u8 kTestClsid[16] = {0x78, 0x56, 0x34, 0x12, 0x34, 0x12, 0x34,
                                  0x12, 0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc,
                                  0xde, 0xf0};

// --- helpers ---------------------------------------------------------------
static void wide_from_ascii(const char* s, u16* out, u32 cap) {
  u32 i = 0;
  for (; s[i] && i + 1 < cap; ++i) out[i] = (u16)(u8)s[i];
  out[i] = 0;
}
static bool wide_eq_ascii(const u16* w, const char* s) {
  if (!w) return !s || !*s;
  u32 i = 0;
  for (;; ++i) {
    if (w[i] != (u16)(u8)s[i]) return false;
    if (!s[i]) return true;
  }
}
static u16 vt_of(const void* v) { return *(const u16*)v; }
static void* data_of(void* v) { return *(void**)((u8*)v + 8); }
static const void* cdata_of(const void* v) {
  return *(const void* const*)((const u8*)v + 8);
}

int main() {
  CHECK(trt_bridge_register_ole() == 0, "register ole32+oleaut32");
  CHECK(trt_bridge_register_sys_extras() == 0, "register sys_extras");
  CHECK(trt_bridge_register_winrt() == 0, "register winrt/combase");

  // Resolve everything through the tables (proves registration).
  using VariantInitFn = void (TRT_GUEST_ABI*)(void*);
  using VariantClearFn = i32 (TRT_GUEST_ABI*)(void*);
  using VariantCopyFn = i32 (TRT_GUEST_ABI*)(void*, const void*);
  using VariantCopyIndFn = i32 (TRT_GUEST_ABI*)(void*, const void*);
  using VariantChangeTypeFn =
      i32 (TRT_GUEST_ABI*)(void*, const void*, u16, u16);
  using SysAllocStringLenFn = u16* (TRT_GUEST_ABI*)(const u16*, u32);
  using SysFreeStringFn = void (TRT_GUEST_ABI*)(u16*);
  using SysStringLenFn = u32 (TRT_GUEST_ABI*)(const u16*);
  using SysStringByteLenFn = u32 (TRT_GUEST_ABI*)(const u16*);
  using SysAllocStringByteLenFn = u16* (TRT_GUEST_ABI*)(const char*, u32);
  using SACreateVectorFn = u16* (TRT_GUEST_ABI*)(u32, u32, u32);
  using SACreateFn = u16* (TRT_GUEST_ABI*)(u32, u32, const void*);
  using SADestroyFn = i32 (TRT_GUEST_ABI*)(u16*);
  using SADestroyDataFn = i32 (TRT_GUEST_ABI*)(u16*);
  using SARedimFn = i32 (TRT_GUEST_ABI*)(u16*, const void*);
  using SACopyFn = i32 (TRT_GUEST_ABI*)(u16*, u16**);
  using SACopyDataFn = i32 (TRT_GUEST_ABI*)(u16*, u16*);
  using SAGetVartypeFn = i32 (TRT_GUEST_ABI*)(u16*, u16*);
  using SAGetElementFn = i32 (TRT_GUEST_ABI*)(u16*, const i32*, void*);
  using SAPutElementFn = i32 (TRT_GUEST_ABI*)(u16*, const i32*, const void*);
  using SAGetUBoundFn = i32 (TRT_GUEST_ABI*)(u16*, u32, i32*);
  using CoTaskMemAllocFn = void* (TRT_GUEST_ABI*)(u32);
  using CoTaskMemReallocFn = void* (TRT_GUEST_ABI*)(void*, u32);
  using CoTaskMemFreeFn = void (TRT_GUEST_ABI*)(void*);
  using CoTaskMemSizeFn = u32 (TRT_GUEST_ABI*)(void*);
  using CoInitExFn = i32 (TRT_GUEST_ABI*)(void*, u32);
  using CoInitFn = i32 (TRT_GUEST_ABI*)(void*);
  using CoUninitFn = void (TRT_GUEST_ABI*)();
  using CoGetClassObjectFn = i32 (TRT_GUEST_ABI*)(const void*, u32, void*,
                                                  const void*, void**);
  using CoCreateGuidFn = i32 (TRT_GUEST_ABI*)(void*);
  using PVInitFn = void (TRT_GUEST_ABI*)(void*);
  using PVClearFn = i32 (TRT_GUEST_ABI*)(void*);
  using PVCopyFn = i32 (TRT_GUEST_ABI*)(void*, const void*);
  using PVToU32Fn = i32 (TRT_GUEST_ABI*)(const void*, u32*);
  using PVToI32Fn = i32 (TRT_GUEST_ABI*)(const void*, i32*);
  using PVToDoubleFn = i32 (TRT_GUEST_ABI*)(const void*, double*);
  using PVToBoolFn = i32 (TRT_GUEST_ABI*)(const void*, i32*);
  using PVToStringFn = i32 (TRT_GUEST_ABI*)(const void*, u16*, u32);
  using PVToBSTRFn = i32 (TRT_GUEST_ABI*)(const void*, u16**);

  auto VariantInit = resolve<VariantInitFn>("oleaut32.dll", "VariantInit");
  auto VariantClear = resolve<VariantClearFn>("oleaut32.dll", "VariantClear");
  auto VariantCopy = resolve<VariantCopyFn>("oleaut32.dll", "VariantCopy");
  auto VariantCopyInd =
      resolve<VariantCopyIndFn>("oleaut32.dll", "VariantCopyInd");
  auto VariantChangeType = resolve<VariantChangeTypeFn>(
      "oleaut32.dll", "VariantChangeType");
  auto SysAllocStringLen =
      resolve<SysAllocStringLenFn>("oleaut32.dll", "SysAllocStringLen");
  auto SysFreeString = resolve<SysFreeStringFn>("oleaut32.dll", "SysFreeString");
  auto SysStringLen = resolve<SysStringLenFn>("oleaut32.dll", "SysStringLen");
  auto SysStringByteLen =
      resolve<SysStringByteLenFn>("oleaut32.dll", "SysStringByteLen");
  auto SysAllocStringByteLen = resolve<SysAllocStringByteLenFn>(
      "oleaut32.dll", "SysAllocStringByteLen");
  auto SACreateVector =
      resolve<SACreateVectorFn>("oleaut32.dll", "SafeArrayCreateVector");
  auto SACreate = resolve<SACreateFn>("oleaut32.dll", "SafeArrayCreate");
  auto SADestroy = resolve<SADestroyFn>("oleaut32.dll", "SafeArrayDestroy");
  auto SADestroyData =
      resolve<SADestroyDataFn>("oleaut32.dll", "SafeArrayDestroyData");
  auto SARedim = resolve<SARedimFn>("oleaut32.dll", "SafeArrayRedim");
  auto SACopy = resolve<SACopyFn>("oleaut32.dll", "SafeArrayCopy");
  auto SACopyData = resolve<SACopyDataFn>("oleaut32.dll", "SafeArrayCopyData");
  auto SAGetVartype =
      resolve<SAGetVartypeFn>("oleaut32.dll", "SafeArrayGetVartype");
  auto SAGetElement =
      resolve<SAGetElementFn>("oleaut32.dll", "SafeArrayGetElement");
  auto SAPutElement =
      resolve<SAPutElementFn>("oleaut32.dll", "SafeArrayPutElement");
  auto SAGetUBound = resolve<SAGetUBoundFn>("oleaut32.dll", "SafeArrayGetUBound");
  auto CoTaskMemAlloc = resolve<CoTaskMemAllocFn>("ole32.dll", "CoTaskMemAlloc");
  auto CoTaskMemRealloc =
      resolve<CoTaskMemReallocFn>("ole32.dll", "CoTaskMemRealloc");
  auto CoTaskMemFree = resolve<CoTaskMemFreeFn>("ole32.dll", "CoTaskMemFree");
  auto CoTaskMemSize = resolve<CoTaskMemSizeFn>("ole32.dll", "CoTaskMemSize");
  auto CoInitializeEx = resolve<CoInitExFn>("ole32.dll", "CoInitializeEx");
  auto CoInitialize = resolve<CoInitFn>("combase.dll", "CoInitialize");
  auto CoUninitialize = resolve<CoUninitFn>("ole32.dll", "CoUninitialize");
  auto CoGetClassObject =
      resolve<CoGetClassObjectFn>("ole32.dll", "CoGetClassObject");
  auto CoCreateGuid = resolve<CoCreateGuidFn>("ole32.dll", "CoCreateGuid");
  auto PVInit = resolve<PVInitFn>("ole32.dll", "PropVariantInit");
  auto PVClear = resolve<PVClearFn>("propsys.dll", "PropVariantClear");
  auto PVCopy = resolve<PVCopyFn>("ole32.dll", "PropVariantCopy");
  auto PVToU32 = resolve<PVToU32Fn>("propsys.dll", "PropVariantToUInt32");
  auto PVToI32 = resolve<PVToI32Fn>("propsys.dll", "PropVariantToInt32");
  auto PVToDouble = resolve<PVToDoubleFn>("propsys.dll", "PropVariantToDouble");
  auto PVToBool = resolve<PVToBoolFn>("propsys.dll", "PropVariantToBoolean");
  auto PVToString = resolve<PVToStringFn>("propsys.dll", "PropVariantToString");
  auto PVToBSTR = resolve<PVToBSTRFn>("propsys.dll", "PropVariantToBSTR");

  CHECK(VariantInit && VariantClear && VariantCopy && VariantCopyInd &&
            VariantChangeType && SysAllocStringLen && SysFreeString &&
            SysStringLen && SysStringByteLen && SysAllocStringByteLen,
        "resolve oleaut32 fns");
  CHECK(SACreateVector && SACreate && SADestroy && SADestroyData && SARedim &&
            SACopy && SACopyData && SAGetVartype && SAGetElement &&
            SAPutElement && SAGetUBound,
        "resolve safearray fns");
  CHECK(CoTaskMemAlloc && CoTaskMemRealloc && CoTaskMemFree && CoTaskMemSize &&
            CoInitializeEx && CoInitialize && CoUninitialize &&
            CoGetClassObject && CoCreateGuid,
        "resolve ole32/combase fns");
  CHECK(PVInit && PVClear && PVCopy && PVToU32 && PVToI32 && PVToDouble &&
            PVToBool && PVToString && PVToBSTR,
        "resolve propvariant fns");
  // Ordinal resolution (VariantCopyInd #11, SafeArrayCopy #27, ...).
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 11) != nullptr,
        "resolve oleaut32 ordinal 11 (VariantCopyInd)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 27) != nullptr,
        "resolve oleaut32 ordinal 27 (SafeArrayCopy)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 39) != nullptr,
        "resolve oleaut32 ordinal 39 (SafeArrayDestroyData)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 40) != nullptr,
        "resolve oleaut32 ordinal 40 (SafeArrayRedim)");
  CHECK(trt_resolve_export("oleaut32.dll", nullptr, 412) != nullptr,
        "resolve oleaut32 ordinal 412 (SafeArrayCopyData)");

  // --- VARIANT: Init zeroes all 24 bytes (old code zeroed 16) ------------
  {
    u8 buf[24];
    memset(buf, 0xFF, sizeof(buf));
    VariantInit(buf);
    bool all_zero = true;
    for (int i = 0; i < 24; ++i)
      if (buf[i]) all_zero = false;
    CHECK(all_zero, "VariantInit zeroes 24 bytes incl pRecInfo");
  }

  // --- VARIANT: BSTR deep copy (D-11 regression) --------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    u16 hi[3];
    wide_from_ascii("hi", hi, 3);
    u16* b = SysAllocStringLen(hi, 2);
    *(u16*)src = kVtBstr;
    *(void**)(src + 8) = b;
    CHECK(VariantCopy(dst, src) == kS_OK, "VariantCopy BSTR ok");
    CHECK(vt_of(dst) == kVtBstr, "VariantCopy BSTR vt");
    CHECK(data_of(dst) != data_of(src), "VariantCopy BSTR is a new alloc");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hi"),
          "VariantCopy BSTR content");
    // Clearing the source must not invalidate the copy (old code shared
    // the pointer, so this freed the copy's BSTR too).
    CHECK(VariantClear(src) == kS_OK, "VariantClear src BSTR ok");
    CHECK(vt_of(src) == 0, "VariantClear src vt empty");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hi"),
          "VariantCopy BSTR survives source clear");
    CHECK(SysStringLen((u16*)data_of(dst)) == 2, "copy BSTR len 2");
    CHECK(VariantClear(dst) == kS_OK, "VariantClear dst BSTR ok");
    CHECK(vt_of(dst) == 0, "VariantClear dst vt empty");
  }

  // --- VARIANT: interface AddRef on copy, Release on clear ---------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    fake_unk obj = {g_fake_vtbl, 1};
    *(u16*)src = 13;  // VT_UNKNOWN
    *(void**)(src + 8) = &obj;
    int before_addref = g_addref_calls;
    CHECK(VariantCopy(dst, src) == kS_OK, "VariantCopy IUnknown ok");
    CHECK(g_addref_calls == before_addref + 1, "VariantCopy AddRefs iface");
    int before_release = g_release_calls;
    CHECK(VariantClear(dst) == kS_OK, "VariantClear IUnknown ok");
    CHECK(g_release_calls == before_release + 1,
          "VariantClear Releases iface");
    CHECK(VariantClear(src) == kS_OK, "VariantClear src IUnknown ok");
    CHECK(g_release_calls == before_release + 2,
          "VariantClear src Releases iface");
  }

  // --- VARIANT: byref dereference (VariantCopyInd) ------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    i32 val = 42;
    *(u16*)src = (u16)(kVtByref | kVtI4);
    *(void**)(src + 8) = &val;
    CHECK(VariantCopyInd(dst, src) == kS_OK, "VariantCopyInd byref I4 ok");
    CHECK(vt_of(dst) == kVtI4, "VariantCopyInd byref I4 vt");
    CHECK(*(i32*)((u8*)dst + 8) == 42, "VariantCopyInd byref I4 value");
    // Byref to a whole VARIANT recurses.
    u8 inner[24] = {};
    u8 outer[24] = {};
    u8 dst2[24] = {};
    *(u16*)inner = kVtI4;
    *(i32*)((u8*)inner + 8) = 7;
    *(u16*)outer = (u16)(kVtByref | kVtVariant);
    *(void**)(outer + 8) = inner;
    CHECK(VariantCopyInd(dst2, outer) == kS_OK,
          "VariantCopyInd byref VARIANT ok");
    CHECK(vt_of(dst2) == kVtI4 && *(i32*)((u8*)dst2 + 8) == 7,
          "VariantCopyInd byref VARIANT value");
  }

  // --- VARIANT: invalid types are rejected, self-copy is a no-op ----------
  {
    u8 bad[24] = {};
    u8 dst[24] = {};
    *(u16*)bad = 0x00FF;  // unknown base type
    CHECK(VariantCopy(dst, bad) == kDispEBadVartype,
          "VariantCopy rejects unknown vt");
    *(u16*)bad = 0x48;  // VT_CLSID
    CHECK(VariantCopy(dst, bad) == kDispEBadVartype,
          "VariantCopy rejects VT_CLSID");
    u8 v[24] = {};
    *(u16*)v = kVtI4;
    *(i32*)((u8*)v + 8) = 5;
    CHECK(VariantCopy(v, v) == kS_OK, "VariantCopy self ok");
    CHECK(*(i32*)((u8*)v + 8) == 5, "VariantCopy self keeps value");
    CHECK(VariantClear(nullptr) == kS_OK, "VariantClear null ok");
    CHECK(VariantCopy(nullptr, v) == kEInvalidArg,
          "VariantCopy null dst invalid");
  }

  // --- VARIANT: VT_RECORD via IRecordInfo ---------------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    fake_recinfo info = {g_rec_vtbl, 1};
    void* rec = CoTaskMemAlloc(8);
    memset(rec, 0xAB, 8);
    *(u16*)src = kVtRecord;
    *(void**)(src + 8) = rec;
    *(void**)(src + 16) = &info;
    int before_copy = g_rec_copy_calls;
    int before_addref = g_rec_addref_calls;
    CHECK(VariantCopy(dst, src) == kS_OK, "VariantCopy RECORD ok");
    CHECK(g_rec_copy_calls == before_copy + 1, "VariantCopy RECORD copies");
    CHECK(g_rec_addref_calls == before_addref + 1,
          "VariantCopy RECORD AddRefs info");
    CHECK(data_of(dst) != data_of(src), "VariantCopy RECORD new alloc");
    CHECK(memcmp(data_of(dst), data_of(src), 8) == 0,
          "VariantCopy RECORD content");
    int before_clear = g_rec_clear_calls;
    int before_rel = g_rec_release_calls;
    CHECK(VariantClear(dst) == kS_OK, "VariantClear RECORD ok");
    CHECK(g_rec_clear_calls == before_clear + 1,
          "VariantClear RECORD calls RecordClear");
    CHECK(g_rec_release_calls == before_rel + 1,
          "VariantClear RECORD Releases info");
    CHECK(VariantClear(src) == kS_OK, "VariantClear src RECORD ok");
    CoTaskMemFree(rec);
    CoTaskMemFree(data_of(dst));
  }

  // --- VariantChangeType same-type path ------------------------------------
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    *(u16*)src = kVtI4;
    *(i32*)((u8*)src + 8) = 42;
    CHECK(VariantChangeType(dst, src, 0, kVtI4) == kS_OK,
          "VariantChangeType same-type ok");
    CHECK(vt_of(dst) == kVtI4 && *(i32*)((u8*)dst + 8) == 42,
          "VariantChangeType same-type value");
  }

  // --- SafeArray: element sizes, vartype, get/put --------------------------
  {
    u16* sa = SACreateVector(3 /* VT_I4 */, 0, 3);
    CHECK(sa != nullptr, "SafeArrayCreateVector I4 ok");
    u16 vt = 0;
    CHECK(SAGetVartype(sa, &vt) == kS_OK && vt == 3,
          "SafeArrayGetVartype answers I4 (not always VARIANT)");
    i32 ub = -1;
    CHECK(SAGetUBound(sa, 1, &ub) == kS_OK && ub == 2,
          "SafeArrayGetUBound 2");
    for (i32 i = 0; i < 3; ++i) {
      i32 val = (i + 1) * 10;
      CHECK(SAPutElement(sa, &i, &val) == kS_OK, "SafeArrayPutElement I4");
    }
    for (i32 i = 0; i < 3; ++i) {
      i32 got = 0;
      CHECK(SAGetElement(sa, &i, &got) == kS_OK &&
                got == (i + 1) * 10,
            "SafeArrayGetElement I4");
    }
    CHECK(SADestroy(sa) == kS_OK, "SafeArrayDestroy I4 ok");

    // VT_VARIANT elements are 24 bytes (old table used 4, corrupting).
    u16* sav = SACreateVector(kVtVariant, 0, 2);
    CHECK(sav != nullptr, "SafeArrayCreateVector VARIANT ok");
    u8 el0[24] = {};
    u8 el1[24] = {};
    *(u16*)el0 = kVtI4;
    *(i32*)(el0 + 8) = 111;
    *(u16*)el1 = kVtI4;
    *(i32*)(el1 + 8) = 222;
    i32 idx0 = 0, idx1 = 1;
    CHECK(SAPutElement(sav, &idx0, el0) == kS_OK, "SafeArrayPut VARIANT 0");
    CHECK(SAPutElement(sav, &idx1, el1) == kS_OK, "SafeArrayPut VARIANT 1");
    u8 got0[24] = {};
    u8 got1[24] = {};
    CHECK(SAGetElement(sav, &idx0, got0) == kS_OK &&
              vt_of(got0) == kVtI4 && *(i32*)(got0 + 8) == 111,
          "SafeArrayGet VARIANT 0");
    CHECK(SAGetElement(sav, &idx1, got1) == kS_OK &&
              vt_of(got1) == kVtI4 && *(i32*)(got1 + 8) == 222,
          "SafeArrayGet VARIANT 1 (24-byte stride)");
    CHECK(SADestroy(sav) == kS_OK, "SafeArrayDestroy VARIANT ok");

    // Invalid element type -> NULL (old code built a 4-byte-stride array).
    CHECK(SACreateVector(0 /* VT_EMPTY */, 0, 3) == nullptr,
          "SafeArrayCreateVector VT_EMPTY null");
    CHECK(SACreateVector(kVtRecord, 0, 3) == nullptr,
          "SafeArrayCreateVector VT_RECORD null");

    // Descriptor form.
    struct {
      u32 cElements;
      i32 lLbound;
    } bound = {4, 1};
    u16* sad = SACreate(3, 1, &bound);
    CHECK(sad != nullptr, "SafeArrayCreate descriptor ok");
    i32 ub2 = -1;
    CHECK(SAGetUBound(sad, 1, &ub2) == kS_OK && ub2 == 4,
          "SafeArrayCreate lower bound 1 ubound 4");
    CHECK(SADestroy(sad) == kS_OK, "SafeArrayDestroy descriptor ok");
  }

  // --- SafeArray: BSTR deep copy on get/put --------------------------------
  {
    u16* sa = SACreateVector(kVtBstr, 0, 2);
    CHECK(sa != nullptr, "SafeArrayCreateVector BSTR ok");
    u16 w0[4], w1[4];
    wide_from_ascii("one", w0, 4);
    wide_from_ascii("two", w1, 4);
    u16* b0 = SysAllocStringLen(w0, 3);
    u16* b1 = SysAllocStringLen(w1, 3);
    i32 idx0 = 0, idx1 = 1;
    CHECK(SAPutElement(sa, &idx0, &b0) == kS_OK, "SafeArrayPut BSTR 0");
    CHECK(SAPutElement(sa, &idx1, &b1) == kS_OK, "SafeArrayPut BSTR 1");
    // Put copies: freeing the caller's BSTR must not break the array.
    SysFreeString(b0);
    SysFreeString(b1);
    u16* got0 = nullptr;
    u16* got1 = nullptr;
    CHECK(SAGetElement(sa, &idx0, &got0) == kS_OK &&
              wide_eq_ascii(got0, "one"),
          "SafeArrayGet BSTR 0 deep");
    CHECK(SAGetElement(sa, &idx1, &got1) == kS_OK &&
              wide_eq_ascii(got1, "two"),
          "SafeArrayGet BSTR 1 deep");
    CHECK(got0 != nullptr && got1 != nullptr, "SafeArrayGet BSTR non-null");
    SysFreeString(got0);
    SysFreeString(got1);
    CHECK(SADestroy(sa) == kS_OK, "SafeArrayDestroy BSTR ok");
  }

  // --- SafeArray: Copy / CopyData / Redim / DestroyData --------------------
  {
    u16* sa = SACreateVector(3, 0, 3);
    for (i32 i = 0; i < 3; ++i) {
      i32 val = i + 1;
      SAPutElement(sa, &i, &val);
    }
    u16* copy = nullptr;
    CHECK(SACopy(sa, &copy) == kS_OK && copy != nullptr,
          "SafeArrayCopy ok");
    CHECK(copy != sa, "SafeArrayCopy new descriptor");
    for (i32 i = 0; i < 3; ++i) {
      i32 got = 0;
      CHECK(SAGetElement(copy, &i, &got) == kS_OK && got == i + 1,
            "SafeArrayCopy values");
    }
    // Mutating the original must not touch the copy.
    i32 idx0 = 0, v99 = 99;
    SAPutElement(sa, &idx0, &v99);
    i32 got = 0;
    SAGetElement(copy, &idx0, &got);
    CHECK(got == 1, "SafeArrayCopy independent");
    // CopyData into a fresh array of the same shape.
    u16* dst = SACreateVector(3, 0, 3);
    CHECK(SACopyData(sa, dst) == kS_OK, "SafeArrayCopyData ok");
    SAGetElement(dst, &idx0, &got);
    CHECK(got == 99, "SafeArrayCopyData values");
    // Redim up then down.
    struct {
      u32 cElements;
      i32 lLbound;
    } b5 = {5, 0};
    CHECK(SARedim(sa, &b5) == kS_OK, "SafeArrayRedim up ok");
    i32 ub = -1;
    SAGetUBound(sa, 1, &ub);
    CHECK(ub == 4, "SafeArrayRedim up ubound 4");
    i32 idx4 = 4, got4 = -1;
    CHECK(SAGetElement(sa, &idx4, &got4) == kS_OK && got4 == 0,
          "SafeArrayRedim new elements zero");
    struct {
      u32 cElements;
      i32 lLbound;
    } b1 = {1, 0};
    CHECK(SARedim(sa, &b1) == kS_OK, "SafeArrayRedim down ok");
    SAGetUBound(sa, 1, &ub);
    CHECK(ub == 0, "SafeArrayRedim down ubound 0");
    // DestroyData keeps the descriptor, empties the data.
    CHECK(SADestroyData(dst) == kS_OK, "SafeArrayDestroyData ok");
    SAGetUBound(dst, 1, &ub);
    CHECK(ub == -1, "SafeArrayDestroyData empties");
    CHECK(SADestroy(sa) == kS_OK && SADestroy(copy) == kS_OK &&
              SADestroy(dst) == kS_OK,
          "SafeArrayDestroy trio ok");
  }

  // --- CoTaskMemSize (M-51) -------------------------------------------------
  {
    CHECK(CoTaskMemAlloc(0) == nullptr, "CoTaskMemAlloc 0 null");
    void* p = CoTaskMemAlloc(13);
    CHECK(p != nullptr, "CoTaskMemAlloc 13 ok");
    CHECK(CoTaskMemSize(p) == 13, "CoTaskMemSize answers 13 (not 0)");
    void* q = CoTaskMemRealloc(p, 40);
    CHECK(q != nullptr && CoTaskMemSize(q) == 40,
          "CoTaskMemRealloc keeps size 40");
    CoTaskMemFree(q);
    CHECK(CoTaskMemSize(nullptr) == 0, "CoTaskMemSize null 0");
  }

  // --- CoInitializeEx apartment rules (M-53) --------------------------------
  {
    // 0x2 = COINIT_APARTMENTTHREADED (STA), 0 = MTA.
    CHECK(CoInitializeEx(nullptr, 2) == kS_OK, "CoInitializeEx STA ok");
    // Real COM: same-model re-init on a thread returns S_FALSE.
    CHECK(CoInitializeEx(nullptr, 2) == kS_FALSE,
          "CoInitializeEx STA again S_FALSE");
    CHECK(CoInitializeEx(nullptr, 0) == kRpcEChangedMode,
          "CoInitializeEx STA->MTA is RPC_E_CHANGED_MODE");
    CoUninitialize();
    CoUninitialize();
    CHECK(CoInitializeEx(nullptr, 0) == kS_OK,
          "CoInitializeEx MTA ok after uninit");
    CHECK(CoInitializeEx(nullptr, 2) == kRpcEChangedMode,
          "CoInitializeEx MTA->STA is RPC_E_CHANGED_MODE");
    CoUninitialize();
    CHECK(CoInitialize(nullptr) == kS_OK, "CoInitialize (combase) ok");
    CoUninitialize();
  }

  // --- CoGetClassObject returns a real factory (M-52) -----------------------
  {
    const u8 unknown_clsid[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                  0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee,
                                  0xff, 0x00};
    void* out = (void*)0x1234;
    CHECK(CoGetClassObject(unknown_clsid, 1, nullptr, kIidIClassFactory,
                           &out) == kRegdbEClassNotReg,
          "CoGetClassObject unknown CLSID REGDB_E_CLASSNOTREG");
    CHECK(out == nullptr, "CoGetClassObject unknown out null");
    trt_ole_register_class(kTestClsid, test_factory, nullptr);
    void* factory = nullptr;
    CHECK(CoGetClassObject(kTestClsid, 1, nullptr, kIidIClassFactory,
                           &factory) == kS_OK,
          "CoGetClassObject known CLSID ok");
    CHECK(factory != nullptr, "CoGetClassObject factory non-null");
    // The factory is an IClassFactory: QI for IUnknown, then CreateInstance.
    using QIFn = i32 (TRT_GUEST_ABI*)(void*, const void*, void**);
    using CreateFn = i32 (TRT_GUEST_ABI*)(void*, void*, const void*, void**);
    using ReleaseFn = u32 (TRT_GUEST_ABI*)(void*);
    void** vtbl = *(void***)factory;
    auto qi = (QIFn)vtbl[0];
    auto create = (CreateFn)vtbl[3];
    auto release = (ReleaseFn)vtbl[2];
    void* unk = nullptr;
    CHECK(qi(factory, kIidIUnknown, &unk) == kS_OK && unk == factory,
          "factory QI IUnknown ok");
    release(factory);  // drop the QI ref
    void* obj = nullptr;
    CHECK(create(factory, nullptr, kIidIUnknown, &obj) == kS_OK &&
              obj == &g_test_obj,
          "factory CreateInstance returns personality object");
    CHECK(create(factory, (void*)0x1, kIidIUnknown, &obj) ==
              (i32)0x80040110,
          "factory CreateInstance rejects aggregation");
    CHECK(release(factory) == 0, "factory Release frees it");
  }

  // --- CoCreateGuid: real v4 UUIDs ------------------------------------------
  {
    u8 g1[16] = {};
    u8 g2[16] = {};
    CHECK(CoCreateGuid(g1) == kS_OK, "CoCreateGuid ok");
    CHECK(CoCreateGuid(g2) == kS_OK, "CoCreateGuid ok 2");
    CHECK((g1[7] & 0xF0) == 0x40, "CoCreateGuid version 4");
    CHECK((g1[8] & 0xC0) == 0x80, "CoCreateGuid variant 10xx");
    CHECK(memcmp(g1, g2, 16) != 0, "CoCreateGuid unique per call");
    CHECK(memcmp(g1, "TIRA", 4) != 0, "CoCreateGuid not the TIRA stub");
    CHECK(CoCreateGuid(nullptr) == kEInvalidArg, "CoCreateGuid null invalid");
  }

  // --- PropVariant: Init, BSTR/LPSTR deep copy, vectors ---------------------
  {
    u8 pv[24];
    memset(pv, 0xFF, sizeof(pv));
    PVInit(pv);
    bool all_zero = true;
    for (int i = 0; i < 24; ++i)
      if (pv[i]) all_zero = false;
    CHECK(all_zero, "PropVariantInit zeroes 24 bytes (old: 8)");
  }
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    u16 w[6];
    wide_from_ascii("hello", w, 6);
    u16* b = SysAllocStringLen(w, 5);
    *(u16*)src = kVtBstr;
    *(void**)(src + 8) = b;
    CHECK(PVCopy(dst, src) == kS_OK, "PropVariantCopy BSTR ok");
    CHECK(data_of(dst) != data_of(src), "PropVariantCopy BSTR new alloc");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hello"),
          "PropVariantCopy BSTR content");
    CHECK(PVClear(src) == kS_OK, "PropVariantClear src ok");
    CHECK(wide_eq_ascii((u16*)data_of(dst), "hello"),
          "PropVariantCopy BSTR survives source clear");
    CHECK(PVClear(dst) == kS_OK && vt_of(dst) == 0,
          "PropVariantClear dst empties");
  }
  {
    u8 src[24] = {};
    u8 dst[24] = {};
    char* s = (char*)CoTaskMemAlloc(6);
    memcpy(s, "hello", 6);
    *(u16*)src = 30;  // VT_LPSTR
    *(void**)(src + 8) = s;
    CHECK(PVCopy(dst, src) == kS_OK, "PropVariantCopy LPSTR ok");
    CHECK(data_of(dst) != data_of(src), "PropVariantCopy LPSTR new alloc");
    CHECK(strcmp((const char*)data_of(dst), "hello") == 0,
          "PropVariantCopy LPSTR content");
    CHECK(PVClear(src) == kS_OK, "PropVariantClear LPSTR src ok");
    CHECK(strcmp((const char*)data_of(dst), "hello") == 0,
          "PropVariantCopy LPSTR survives source clear");
    CHECK(PVClear(dst) == kS_OK, "PropVariantClear LPSTR dst ok");
  }
  {
    // Vector of BSTRs: VT_VECTOR|VT_BSTR, cElems @8, pElems @16.
    u8 src[24] = {};
    u8 dst[24] = {};
    u16 w0[4], w1[4];
    wide_from_ascii("aa", w0, 4);
    wide_from_ascii("bb", w1, 4);
    u16** arr = (u16**)CoTaskMemAlloc(2 * sizeof(void*));
    arr[0] = SysAllocStringLen(w0, 2);
    arr[1] = SysAllocStringLen(w1, 2);
    *(u16*)src = (u16)(kVtVector | kVtBstr);
    *(u32*)(src + 8) = 2;
    *(void**)(src + 16) = arr;
    CHECK(PVCopy(dst, src) == kS_OK, "PropVariantCopy BSTR vector ok");
    CHECK(*(u32*)(dst + 8) == 2, "PropVariantCopy vector count");
    u16** darr = *(u16***)(dst + 16);
    CHECK(darr != nullptr && darr != arr, "PropVariantCopy vector new array");
    CHECK(darr && wide_eq_ascii(darr[0], "aa") &&
              wide_eq_ascii(darr[1], "bb"),
          "PropVariantCopy vector content");
    CHECK(darr && darr[0] != arr[0] && darr[1] != arr[1],
          "PropVariantCopy vector BSTRs are new allocs");
    CHECK(PVClear(src) == kS_OK, "PropVariantClear vector src ok");
    CHECK(darr && wide_eq_ascii(darr[0], "aa"),
          "PropVariantCopy vector survives source clear");
    CHECK(PVClear(dst) == kS_OK && vt_of(dst) == 0,
          "PropVariantClear vector dst ok");
  }

  // --- PropVariantTo* converters ---------------------------------------------
  {
    u8 pv[24] = {};
    u32 u32v = 0;
    i32 i32v = 0;
    double dv = 0;
    i32 bv = -1;
    u16 text[64];
    *(u16*)pv = kVtI4;
    *(i32*)(pv + 8) = 42;
    CHECK(PVToU32(pv, &u32v) == kS_OK && u32v == 42, "PVToUInt32 I4 42");
    CHECK(PVToI32(pv, &i32v) == kS_OK && i32v == 42, "PVToInt32 I4 42");
    CHECK(PVToDouble(pv, &dv) == kS_OK && dv == 42.0, "PVToDouble I4 42");
    CHECK(PVToBool(pv, &bv) == kS_OK && bv == 1, "PVToBoolean I4 42 true");
    CHECK(PVToString(pv, text, 64) == kS_OK && wide_eq_ascii(text, "42"),
          "PVToString I4 42");
    u16* bstr = nullptr;
    CHECK(PVToBSTR(pv, &bstr) == kS_OK && bstr != nullptr &&
              SysStringLen(bstr) == 2 && wide_eq_ascii(bstr, "42"),
          "PVToBSTR I4 42");
    SysFreeString(bstr);
    *(i32*)(pv + 8) = -5;
    CHECK(PVToU32(pv, &u32v) == kDispETypeMismatch,
          "PVToUInt32 rejects negative I4");
    CHECK(PVToI32(pv, &i32v) == kS_OK && i32v == -5,
          "PVToInt32 I4 -5");
    // BSTR source: parsed as a number / boolean / text.
    u8 pvb[24] = {};
    u16 w[8];
    wide_from_ascii("123", w, 8);
    u16* nb = SysAllocStringLen(w, 3);
    *(u16*)pvb = kVtBstr;
    *(void**)(pvb + 8) = nb;
    CHECK(PVToU32(pvb, &u32v) == kS_OK && u32v == 123,
          "PVToUInt32 BSTR 123");
    CHECK(PVToDouble(pvb, &dv) == kS_OK && dv == 123.0,
          "PVToDouble BSTR 123");
    CHECK(PVToString(pvb, text, 64) == kS_OK &&
              wide_eq_ascii(text, "123"),
          "PVToString BSTR 123");
    CHECK(PVClear(pvb) == kS_OK, "PVTo* BSTR cleanup");
    u8 pvt[24] = {};
    wide_from_ascii("true", w, 8);
    u16* tb = SysAllocStringLen(w, 4);
    *(u16*)pvt = kVtBstr;
    *(void**)(pvt + 8) = tb;
    CHECK(PVToBool(pvt, &bv) == kS_OK && bv == 1,
          "PVToBoolean BSTR true");
    CHECK(PVClear(pvt) == kS_OK, "PVToBoolean BSTR cleanup");
    // VT_BOOL source.
    u8 pvbool[24] = {};
    *(u16*)pvbool = kVtBool;
    *(i16*)(pvbool + 8) = -1;
    CHECK(PVToBool(pvbool, &bv) == kS_OK && bv == 1,
          "PVToBoolean VT_BOOL -1 true");
    CHECK(PVToString(pvbool, text, 64) == kS_OK &&
              wide_eq_ascii(text, "true"),
          "PVToString VT_BOOL true");
  }

  // --- rpcrt4: UUID family ---------------------------------------------------
  {
    using UuidCreateFn = i32 (TRT_STDCALL*)(void*);
    using UuidCreateSeqFn = i32 (TRT_STDCALL*)(void*);
    using UuidToStringWFn = i32 (TRT_STDCALL*)(const void*, u16**);
    using UuidToStringAFn = i32 (TRT_STDCALL*)(const void*, u8**);
    using UuidFromStringWFn = i32 (TRT_STDCALL*)(const u16*, void*);
    using UuidFromStringAFn = i32 (TRT_STDCALL*)(const u8*, void*);
    using UuidEqualFn = i32 (TRT_STDCALL*)(const void*, const void*, i32*);
    using UuidIsNilFn = i32 (TRT_STDCALL*)(const void*, i32*);
    using UuidHashFn = u16 (TRT_STDCALL*)(const void*, i32*);
    using UuidCompareFn = i32 (TRT_STDCALL*)(const void*, const void*, i32*);
    using RpcStringFreeWFn = i32 (TRT_STDCALL*)(u16**);
    using RpcStringFreeAFn = i32 (TRT_STDCALL*)(u8**);
    using NdrServerCallFn = i32 (TRT_STDCALL*)(void*);
    auto UuidCreate = resolve<UuidCreateFn>("rpcrt4.dll", "UuidCreate");
    auto UuidCreateSequential =
        resolve<UuidCreateSeqFn>("rpcrt4.dll", "UuidCreateSequential");
    auto UuidToStringW =
        resolve<UuidToStringWFn>("rpcrt4.dll", "UuidToStringW");
    auto UuidToStringA =
        resolve<UuidToStringAFn>("rpcrt4.dll", "UuidToStringA");
    auto UuidFromStringW =
        resolve<UuidFromStringWFn>("rpcrt4.dll", "UuidFromStringW");
    auto UuidFromStringA =
        resolve<UuidFromStringAFn>("rpcrt4.dll", "UuidFromStringA");
    auto UuidEqual = resolve<UuidEqualFn>("rpcrt4.dll", "UuidEqual");
    auto UuidIsNil = resolve<UuidIsNilFn>("rpcrt4.dll", "UuidIsNil");
    auto UuidHash = resolve<UuidHashFn>("rpcrt4.dll", "UuidHash");
    auto UuidCompare = resolve<UuidCompareFn>("rpcrt4.dll", "UuidCompare");
    auto RpcStringFreeW =
        resolve<RpcStringFreeWFn>("rpcrt4.dll", "RpcStringFreeW");
    auto RpcStringFreeA =
        resolve<RpcStringFreeAFn>("rpcrt4.dll", "RpcStringFreeA");
    auto NdrServerCall = resolve<NdrServerCallFn>("rpcrt4.dll", "NdrServerCall");
    CHECK(UuidCreate && UuidCreateSequential && UuidToStringW &&
              UuidToStringA && UuidFromStringW && UuidFromStringA &&
              UuidEqual && UuidIsNil && UuidHash && UuidCompare &&
              RpcStringFreeW && RpcStringFreeA && NdrServerCall,
          "resolve rpcrt4 fns");

    u8 g1[16] = {};
    u8 g2[16] = {};
    CHECK(UuidCreate(g1) == 0, "UuidCreate ok");
    CHECK(UuidCreate(g2) == 0, "UuidCreate ok 2");
    CHECK((g1[7] & 0xF0) == 0x40, "UuidCreate version 4 (byte 7)");
    CHECK((g1[8] & 0xC0) == 0x80, "UuidCreate variant 10xx");
    CHECK(memcmp(g1, g2, 16) != 0, "UuidCreate unique");
    u8 s1[16] = {};
    u8 s2[16] = {};
    CHECK(UuidCreateSequential(s1) == 0, "UuidCreateSequential ok");
    CHECK(UuidCreateSequential(s2) == 0, "UuidCreateSequential ok 2");
    CHECK((s1[7] & 0xF0) == 0x10, "UuidCreateSequential version 1");
    CHECK(memcmp(s1, s2, 16) != 0, "UuidCreateSequential unique");
    // ToStringW round-trips through FromStringW (struct order).
    u16* wstr = nullptr;
    CHECK(UuidToStringW(g1, &wstr) == 0 && wstr != nullptr,
          "UuidToStringW ok");
    // UuidToStringW returns a plain RPC wide string, not a BSTR.
    size_t uuid_wlen = 0;
    if (wstr) while (wstr[uuid_wlen]) ++uuid_wlen;
    CHECK(uuid_wlen == 36, "UuidToStringW len 36");
    CHECK(wstr[8] == '-' && wstr[13] == '-' && wstr[18] == '-' &&
              wstr[23] == '-',
          "UuidToStringW dash positions");
    CHECK(wstr[14] == '4', "UuidToStringW version digit 4");
    u8 parsed[16] = {};
    CHECK(UuidFromStringW(wstr, parsed) == 0, "UuidFromStringW ok");
    i32 st = -1;
    CHECK(UuidEqual(g1, parsed, &st) == 1 && st == 0,
          "UuidFromStringW round-trips");
    CHECK(RpcStringFreeW(&wstr) == 0 && wstr == nullptr,
          "RpcStringFreeW frees + nulls");
    // ToStringA / FromStringA.
    u8* astr = nullptr;
    CHECK(UuidToStringA(g1, &astr) == 0 && astr != nullptr,
          "UuidToStringA ok");
    CHECK(strlen((const char*)astr) == 36, "UuidToStringA len 36");
    u8 parsed2[16] = {};
    CHECK(UuidFromStringA(astr, parsed2) == 0, "UuidFromStringA ok");
    CHECK(UuidEqual(g1, parsed2, &st) == 1, "UuidFromStringA round-trips");
    CHECK(RpcStringFreeA(&astr) == 0 && astr == nullptr,
          "RpcStringFreeA frees + nulls");
    CHECK(UuidFromStringA((const u8*)"garbage", parsed2) == 1705,
          "UuidFromStringA rejects garbage (1705)");
    CHECK(UuidFromStringW(nullptr, parsed2) == 1705,
          "UuidFromStringW null rejects (1705)");
    // Equal / IsNil / Hash / Compare.
    CHECK(UuidEqual(g1, g1, &st) == 1, "UuidEqual self 1");
    CHECK(UuidEqual(g1, g2, &st) == 0, "UuidEqual different 0");
    u8 nil[16] = {};
    CHECK(UuidIsNil(nil, &st) == 1, "UuidIsNil zero 1");
    CHECK(UuidIsNil(g1, &st) == 0, "UuidIsNil nonzero 0");
    CHECK(UuidHash(g1, &st) == UuidHash(g1, &st), "UuidHash deterministic");
    CHECK(UuidCompare(g1, g1, &st) == 0, "UuidCompare self 0");
    int cmp = UuidCompare(g1, g2, &st);
    CHECK(cmp == -UuidCompare(g2, g1, &st) && (cmp == -1 || cmp == 1),
          "UuidCompare antisymmetric");
    CHECK(NdrServerCall(nullptr) == 1722,
          "NdrServerCall honest RPC_S_SERVER_UNAVAILABLE");
  }

  // --- msvbvm60: __vbaLenBstr* ------------------------------------------------
  {
    using VbaLenFn = u32 (TRT_GUEST_ABI*)(const u16*);
    auto vbaLen = resolve<VbaLenFn>("msvbvm60.dll", "__vbaLenBstr");
    auto vbaLenB = resolve<VbaLenFn>("msvbvm60.dll", "__vbaLenBstrB");
    CHECK(vbaLen && vbaLenB, "resolve msvbvm60 fns");
    u16 w[6];
    wide_from_ascii("hello", w, 6);
    u16* b = SysAllocStringLen(w, 5);
    CHECK(vbaLen(b) == 5, "__vbaLenBstr 5 chars");
    CHECK(vbaLenB(b) == 10, "__vbaLenBstrB 10 bytes");
    CHECK(vbaLen(nullptr) == 0, "__vbaLenBstr null 0");
    CHECK(vbaLenB(nullptr) == 0, "__vbaLenBstrB null 0");
    SysFreeString(b);
  }

  // --- combase CoTaskMemSize mirrors ole32 -----------------------------------
  {
    using CoTaskMemSizeFn = u32 (TRT_GUEST_ABI*)(void*);
    auto SizeCB = resolve<CoTaskMemSizeFn>("combase.dll", "CoTaskMemSize");
    CHECK(SizeCB != nullptr, "resolve combase CoTaskMemSize");
    void* p = CoTaskMemAlloc(9);
    CHECK(SizeCB(p) == 9, "combase CoTaskMemSize 9");
    CoTaskMemFree(p);
  }

  printf("test_com: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
