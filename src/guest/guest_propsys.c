// tiramisu/src/guest/guest_propsys.c
// Proves the propsys bridge: the in-memory IPropertyStore plus the
// PropVariantTo* conversion family games use for file metadata.
// Returns a bitmask:
//   0x001 PSCreateMemoryPropertyStore -> S_OK, non-null store
//   0x002 IPropertyStore SetValue/GetValue round-trip (VT_I4 42), GetCount 1
//   0x004 PropVariantToInt32(VT_I4 42) -> 42
//   0x008 PropVariantToInt64(VT_I8) -> value
//   0x010 PropVariantToString(VT_LPWSTR "hello") -> "hello"
//   0x020 PropVariantToBSTR(VT_LPWSTR "hi") -> BSTR "hi"
//   0x040 PropVariantToBoolean(VT_BOOL -1) -> 1
//   0x080 PropVariantToDouble(VT_R8 2.5) -> 2.5 (bit-exact)
//   0x100 PropVariantToFileTime(VT_FILETIME) -> value
//   0x200 PropVariantToUInt32(VT_UI4 3000000000) -> value
//   0x400 PropVariantToStringAlloc(VT_I4 123) -> "123"
//   0x800 PropVariantToGUID(VT_CLSID) -> 16 bytes copied
typedef unsigned short u16;
typedef unsigned char u8;
typedef unsigned int u32;
typedef int i32;
typedef unsigned long long u64;
typedef long long i64;

#ifdef _WIN32
#define GSTD __stdcall
#else
#define GSTD
#endif

int _fltused = 1;

__attribute__((dllimport)) i32 GSTD PSCreateMemoryPropertyStore(const void* riid,
                                                                void** out);
__attribute__((dllimport)) i32 GSTD PropVariantToInt32(const void* pv, i32* out);
__attribute__((dllimport)) i32 GSTD PropVariantToInt64(const void* pv, i64* out);
__attribute__((dllimport)) i32 GSTD PropVariantToString(const void* pv, u16* out,
                                                        u32 cap);
__attribute__((dllimport)) i32 GSTD PropVariantToBSTR(const void* pv, u16** out);
__attribute__((dllimport)) i32 GSTD PropVariantToBoolean(const void* pv, i32* out);
__attribute__((dllimport)) i32 GSTD PropVariantToDouble(const void* pv, double* out);
__attribute__((dllimport)) i32 GSTD PropVariantToFileTime(const void* pv, u32 flags,
                                                          u64* out);
__attribute__((dllimport)) i32 GSTD PropVariantToUInt32(const void* pv, u32* out);
__attribute__((dllimport)) i32 GSTD PropVariantToStringAlloc(const void* pv,
                                                             u16** out);
__attribute__((dllimport)) i32 GSTD PropVariantToGUID(const void* pv, void* out);

// PROPVARIANT (x64): vt u16@0, reserved@2/4/6, value union at offset 8
// (24 bytes). The value is carried as a u64 slot and reinterpreted.
struct propvar { u16 vt; u16 r1; u16 r2; u16 r3; u64 val; u64 tail; };

static u32 weq(const u16* a, const char* b) {
  u32 i = 0;
  while (b[i] && a[i] == (u16)(u8)b[i]) ++i;
  return b[i] == 0 && a[i] == 0;
}

u32 GSTD guest_propsys_main(u64 a, u64 b, u64 c) {
  (void)a; (void)b; (void)c;
  u32 bits = 0;

  // ---- 1. the store itself ----
  void* store = 0;
  if (PSCreateMemoryPropertyStore(0, &store) == 0 && store) bits |= 0x01u;

  if (store) {
    // IPropertyStore vtable: 0 QueryInterface, 1 AddRef, 2 Release,
    // 3 GetCount, 4 GetAt, 5 GetValue, 6 SetValue, 7 Commit.
    void** vt = *(void***)store;
    typedef i32 (*getcount_fn)(void*, u32*);
    typedef i32 (*getvalue_fn)(void*, const void*, void*);
    typedef i32 (*setvalue_fn)(void*, const void*, const void*);
    const getcount_fn getcount = (getcount_fn)vt[3];
    const getvalue_fn getvalue = (getvalue_fn)vt[5];
    const setvalue_fn setvalue = (setvalue_fn)vt[6];
    // PROPERTYKEY (20 bytes): GUID 16 + pid u32.
    static u8 key[20];
    for (u32 i = 0; i < 20; ++i) key[i] = 0;
    key[16] = 2;  // pid
    struct propvar pv;
    pv.vt = 3; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0; pv.val = 42; pv.tail = 0;
    struct propvar back;
    back.vt = 0; back.r1 = 0; back.r2 = 0; back.r3 = 0; back.val = 0; back.tail = 0;
    u32 count = 0;
    if (setvalue(store, key, &pv) == 0 &&
        getvalue(store, key, &back) == 0 &&
        back.vt == 3 && back.val == 42 &&
        getcount(store, &count) == 0 && count == 1)
      bits |= 0x02u;
  }

  // ---- 2. PropVariantToInt32 ----
  {
    struct propvar pv;
    pv.vt = 3; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0; pv.val = 42;
    i32 out = 0;
    if (PropVariantToInt32(&pv, &out) == 0 && out == 42) bits |= 0x04u;
  }

  // ---- 3. PropVariantToInt64 ----
  {
    struct propvar pv;
    pv.vt = 20; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0;
    pv.val = 0x1122334455667788ull;
    i64 out = 0;
    if (PropVariantToInt64(&pv, &out) == 0 &&
        out == (i64)0x1122334455667788ull)
      bits |= 0x08u;
  }

  // ---- 4. PropVariantToString (VT_LPWSTR) ----
  {
    static const u16 hello[6] = {'h', 'e', 'l', 'l', 'o', 0};
    struct propvar pv;
    pv.vt = 31; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0;
    pv.val = (u64)hello;
    u16 out[32];
    if (PropVariantToString(&pv, out, 32) == 0 && weq(out, "hello"))
      bits |= 0x10u;
  }

  // ---- 5. PropVariantToBSTR ----
  {
    static const u16 hi[3] = {'h', 'i', 0};
    struct propvar pv;
    pv.vt = 31; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0;
    pv.val = (u64)hi;
    u16* b = 0;
    if (PropVariantToBSTR(&pv, &b) == 0 && b && b[0] == 'h' && b[1] == 'i' &&
        b[2] == 0)
      bits |= 0x20u;
  }

  // ---- 6. PropVariantToBoolean (VT_BOOL -1 -> TRUE) ----
  {
    struct propvar pv;
    pv.vt = 11; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0; pv.val = 0xFFFFu;
    i32 out = 0;
    if (PropVariantToBoolean(&pv, &out) == 0 && out == 1) bits |= 0x40u;
  }

  // ---- 7. PropVariantToDouble (VT_R8 2.5, bit-exact) ----
  {
    struct propvar pv;
    pv.vt = 5; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0;
    pv.val = 0x4004000000000000ull;  // 2.5
    double out = 0;
    if (PropVariantToDouble(&pv, &out) == 0 &&
        *(u64*)&out == 0x4004000000000000ull)
      bits |= 0x80u;
  }

  // ---- 8. PropVariantToFileTime ----
  {
    struct propvar pv;
    pv.vt = 64; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0;
    pv.val = 0x01D0000000000000ull;
    u64 out = 0;
    if (PropVariantToFileTime(&pv, 0, &out) == 0 &&
        out == 0x01D0000000000000ull)
      bits |= 0x100u;
  }

  // ---- 9. PropVariantToUInt32 ----
  {
    struct propvar pv;
    pv.vt = 19; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0; pv.val = 3000000000ull;
    u32 out = 0;
    if (PropVariantToUInt32(&pv, &out) == 0 && out == 3000000000u)
      bits |= 0x200u;
  }

  // ---- 10. PropVariantToStringAlloc (VT_I4 123 -> "123") ----
  {
    struct propvar pv;
    pv.vt = 3; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0; pv.val = 123;
    u16* out = 0;
    if (PropVariantToStringAlloc(&pv, &out) == 0 && out && weq(out, "123"))
      bits |= 0x400u;
  }

  // ---- 11. PropVariantToGUID ----
  {
    static const u8 guid[16] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD,
                                0xEF, 0x10, 0x32, 0x54, 0x76, 0x98, 0xBA,
                                0xDC, 0xFE};
    struct propvar pv;
    pv.vt = 72; pv.r1 = 0; pv.r2 = 0; pv.r3 = 0;
    pv.val = (u64)guid;
    u8 out[16];
    for (u32 i = 0; i < 16; ++i) out[i] = 0;
    if (PropVariantToGUID(&pv, out) == 0) {
      u32 ok = 1;
      for (u32 i = 0; i < 16; ++i)
        if (out[i] != guid[i]) ok = 0;
      if (ok) bits |= 0x800u;
    }
  }

  return bits;
}
