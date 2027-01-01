// tiramisu/src/guest/guest_cxxeh.cpp
// Classic x64 MSVC C++ EH fixture for tests/test_guest_cxxeh.cpp. Compiled by
// clang targeting x86_64-pc-windows-msvc with real exception metadata: the
// .pdata functions name __CxxFrameHandler3, which the loader binds to the
// host personality through vcruntime140.dll.
typedef unsigned int u32;
typedef unsigned long long u64;

extern "C" __declspec(dllimport) void __stdcall RaiseException(u32 code,
                                                              u32 flags,
                                                              u32 count,
                                                              const u64* args);
extern "C" char __ImageBase;

struct Error {
  int code;
};
struct Derived : Error {
  int extra;
};
struct Guard {
  int* count;
  ~Guard() {
    if (count) *count += 1;
  }
};
struct ThrowA {
  int v;
};
struct ThrowB {
  int v;
};

// The compiler emits a call to _CxxThrowException; the real vcruntime140
// implementation packs the four MSVC C++ exception parameters and raises
// 0xE06D7363. A class with no std::exception base still uses the same wire
// contract.
extern "C" void __stdcall _CxxThrowException(void* obj, const void* info) {
  const u64 args[4] = {0x19930520ull, (u64)(unsigned long long)obj,
                       (u64)(unsigned long long)info,
                       (u64)(unsigned long long)&__ImageBase};
  RaiseException(0xE06D7363u, 1u, 4, args);
  for (;;) {
  }
}

// Throw Derived, catch Error& (base class, reference catch), with a local
// object in the try block whose destructor must run during the unwind.
extern "C" __declspec(dllexport) u64 guest_cxxeh_catch_base() {
  int dtor = 0;
  try {
    Guard g{&dtor};
    Derived d;
    d.code = 0x1234;
    d.extra = 7;
    throw d;
  } catch (Error& e) {
    return ((u64)(u32)e.code) | ((u64)(u32)dtor << 32);
  } catch (...) {
    return 0xbad;
  }
}

// Two catch clauses exercise the x64 20-byte HandlerType stride and the
// by-value catch-object copy path.
extern "C" __declspec(dllexport) u64 guest_cxxeh_multicatch(int which) {
  try {
    if (which == 0) {
      ThrowA a{11};
      throw a;
    }
    ThrowB b{22};
    throw b;
  } catch (ThrowA a) {
    return 0x100ull | (u64)(u32)a.v;
  } catch (ThrowB b) {
    return 0x200ull | (u64)(u32)b.v;
  }
  return 0;
}
